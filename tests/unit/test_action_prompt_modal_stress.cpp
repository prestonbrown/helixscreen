// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// ActionPromptModal show/hide bursts, aimed at the async-delete list corruption
// an AD5X hits (#877, #906): many hides queued between two LVGL ticks, so one
// pass deletes several dialog trees at once.
//
// Run under AddressSanitizer for actionable reports:
//   make test SANITIZE=address
//   ./build/bin/helix-tests "[stress][action_prompt]"
//
// Tagged [.ui_integration] (hidden by default): needs the XML component tree on
// disk.

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "action_prompt_manager.h"
#include "action_prompt_modal.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

helix::PromptData make_prompt(const std::string& title, int n_buttons) {
    helix::PromptData data;
    data.title = title;
    data.text_lines.push_back("Stress prompt " + title);
    for (int i = 0; i < n_buttons; ++i) {
        helix::PromptButton btn;
        btn.label = "Btn" + std::to_string(i);
        btn.gcode = "ECHO_" + std::to_string(i);
        btn.color = (i % 2 == 0) ? "primary" : "secondary";
        data.buttons.push_back(std::move(btn));
    }
    return data;
}

uint32_t count_descendants(lv_obj_t* obj) {
    if (!obj)
        return 0;
    const uint32_t n = lv_obj_get_child_count(obj);
    uint32_t total = n;
    for (uint32_t i = 0; i < n; ++i) {
        total += count_descendants(lv_obj_get_child(obj, i));
    }
    return total;
}

// safe_delete_deferred_raw() hides a dialog, moves it to lv_layer_top() and only
// then deletes it async, so a dropped delete leaves it there rather than on the
// screen. The census counts the screen, the top layer and the sys layer.
struct TreeBaseline {
    uint32_t screen_children = 0; // direct children of the active screen
    uint32_t census = 0;          // recursive: screen + top layer + sys layer
};

TreeBaseline tree_baseline(lv_obj_t* screen) {
    TreeBaseline b;
    b.screen_children = lv_obj_get_child_count(screen);
    b.census = count_descendants(screen) + count_descendants(lv_layer_top()) +
               count_descendants(lv_layer_sys());
    return b;
}

// Everything the modal built is gone. Call only after a drain (process_lvgl).
void require_tree_settled(const helix::ui::ActionPromptModal& modal, lv_obj_t* screen,
                          const TreeBaseline& base) {
    CHECK_FALSE(modal.is_visible());
    CHECK(modal.dialog() == nullptr);

    const TreeBaseline now = tree_baseline(screen);
    INFO("screen children " << now.screen_children << " (baseline " << base.screen_children
                            << "), widget census " << now.census << " (baseline " << base.census
                            << ")");
    CHECK(now.screen_children == base.screen_children);
    REQUIRE(now.census == base.census);
}

class ActionPromptStressFixture : public LVGLUITestFixture {
  public:
    ActionPromptStressFixture() {
        // The AD5X preset: with animations off, hide() deletes without an exit
        // fade, which would otherwise serialize the deletes and hide the race.
        prev_animations_ = helix::DisplaySettingsManager::instance().get_animations_enabled();
        helix::DisplaySettingsManager::instance().set_animations_enabled(false);

        modal_.set_gcode_callback([](const std::string&) { /* no-op */ });

        // Drain what an earlier case left queued, so the census baseline is quiet.
        // A drained callback can queue more work, hence the loop.
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(20);
        }
    }

    ~ActionPromptStressFixture() override {
        helix::DisplaySettingsManager::instance().set_animations_enabled(prev_animations_);
    }

    helix::ui::ActionPromptModal modal_;
    bool prev_animations_ = true;
};

} // namespace

// Interleave queue_update() lambdas (the path websocket-driven prompts take
// in production: notify_gcode_response handler → ActionPromptManager →
// show callback → queue_update → modal->show_prompt) with direct hide()
// calls. The next tick's process_pending() then runs while the previous
// tick's async-deletes are still in flight inside obj_delete_core.
TEST_CASE_METHOD(ActionPromptStressFixture,
                 "ActionPromptModal stress: queue_update racer with direct hide",
                 "[action_prompt][stress][.ui_integration]") {
    const int bursts = 30;
    const int pairs_per_burst = 12;

    const TreeBaseline baseline = tree_baseline(test_screen());
    auto data = make_prompt("Race", 2);

    for (int b = 0; b < bursts; ++b) {
        for (int p = 0; p < pairs_per_burst; ++p) {
            // Queued show (mimics the websocket → queue_update path)
            helix::ui::queue_update("test::action_prompt_show",
                                    [this, data]() { modal_.show_prompt(test_screen(), data); });
            // Direct hide on the next loop iteration's tick boundary
            helix::ui::queue_update("test::action_prompt_hide", [this]() { modal_.hide(); });
        }
        // Drain UpdateQueue + LVGL async list together
        lv_tick_inc(30);
        lv_timer_handler_safe();
    }
    // Final flush
    process_lvgl(120);
    require_tree_settled(modal_, test_screen(), baseline);
    // Every queued show/hide must have run. A non-zero count here means the
    // drain stopped early — the exact shape a corrupted async-delete walk
    // produces when it aborts mid-batch.
    REQUIRE(helix::ui::UpdateQueue::instance().pending_count() == 0);
}

// #906: a modal hide and the Print Status overlay's activation delete async in
// the same tick, and one deletion walk processes both. The host below stands in
// for that overlay: an image whose source changes, plus children that churn.
TEST_CASE_METHOD(ActionPromptStressFixture,
                 "ActionPromptModal stress: print-status reactivation racer (#906 cluster)",
                 "[action_prompt][stress][pstat][.ui_integration]") {
    const int bursts = 40;
    const int pairs_per_burst = 8;
    const int transient_children = 6;

    // Baseline is taken BEFORE the host subtree exists, so the final check
    // covers the host's own async teardown as well as the modal's.
    const TreeBaseline baseline = tree_baseline(test_screen());

    lv_obj_t* host = lv_obj_create(test_screen());
    lv_obj_set_size(host, 400, 240);
    lv_obj_t* image = lv_image_create(host);
    lv_obj_set_size(image, 200, 200);

    // Symbol sources, so no asset registration is needed.
    const char* src_a = LV_SYMBOL_FILE;
    const char* src_b = LV_SYMBOL_IMAGE;

    auto rebuild_transients = [&]() {
        int n = lv_obj_get_child_count(host);
        for (int i = n - 1; i >= 1; --i) { // skip child 0 = image
            lv_obj_delete_async(lv_obj_get_child(host, i));
        }
        for (int i = 0; i < transient_children; ++i) {
            lv_obj_t* btn = lv_button_create(host);
            lv_obj_set_size(btn, 60, 30);
        }
    };

    auto data = make_prompt("Pstat", 3);
    for (int b = 0; b < bursts; ++b) {
        for (int p = 0; p < pairs_per_burst; ++p) {
            REQUIRE(modal_.show_prompt(test_screen(), data));
            modal_.hide();
            lv_image_set_src(image, (p & 1) ? src_b : src_a);
            rebuild_transients();
        }
        // One drain for the whole burst, as an AD5X's ~30 ms tick gives.
        lv_tick_inc(30);
        lv_timer_handler_safe();
    }
    process_lvgl(120);
    // Tear the host down through the same async path so the destructor walk
    // gets one more shot at landing on a corrupted list.
    lv_obj_delete_async(host);
    process_lvgl(120);
    // Both the modal dialogs and the whole host subtree must be gone: an
    // async-delete list that lost entries mid-walk leaves either one parented.
    require_tree_settled(modal_, test_screen(), baseline);
    REQUIRE(helix::ui::UpdateQueue::instance().pending_count() == 0);
}
