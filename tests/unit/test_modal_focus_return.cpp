// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_info_qr_modal.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <spdlog/spdlog.h>

#include <cstdlib>
#include <functional>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

// A tap on a dialog's button focuses that button (a click focuses whatever it
// lands on in the input group). Closing the dialog takes its buttons out of the
// group; the focus has to go somewhere that leaves the screen behind as it was.

namespace {

constexpr int kRows = 20;

/// A scrolled list of focusable rows behind a dialog, as a settings overlay is,
/// with the default input group a hardware keyboard sets up.
class FocusReturnFx : public LVGLUITestFixture {
  public:
    FocusReturnFx() : previous_group_(lv_group_get_default()), group_(lv_group_create()) {
        DisplaySettingsManager::instance().set_animations_enabled(false);
        lv_group_set_default(group_);
        UITest::init(test_screen());
        list = lv_obj_create(test_screen());
        lv_obj_set_size(list, 400, 300);
        lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
        for (int i = 0; i < kRows; ++i) {
            rows[i] = lv_button_create(list);
            lv_obj_set_size(rows[i], 360, 60);
        }
        lv_obj_update_layout(list);
    }
    ~FocusReturnFx() override {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
        UITest::cleanup();
        lv_group_set_default(previous_group_);
        lv_group_delete(group_);
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }

    /// Tap @p obj through the input device, as a finger would. Its screen box, scroll
    /// included: UITest::click() adds up unscrolled positions.
    void tap(lv_obj_t* obj) {
        REQUIRE(obj != nullptr);
        lv_area_t a;
        lv_obj_get_coords(obj, &a);
        REQUIRE(UITest::click_at((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2));
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Taps a row near the top of the list, which focuses it. The rows after it run on
    /// past the list's bottom edge, as a settings overlay's do.
    lv_obj_t* tap_a_high_row() {
        lv_obj_t* row = rows[2];
        tap(row);
        REQUIRE(lv_group_get_focused(group_) == row);
        REQUIRE(lv_obj_get_scroll_bottom(list) > 0);
        return row;
    }

    /// Taps a focusable control put in @p dialog, as a color picker's cell or button is,
    /// which moves the focus into the dialog.
    lv_obj_t* focus_inside(lv_obj_t* dialog) {
        REQUIRE(dialog != nullptr);
        lv_obj_t* control = lv_button_create(dialog);
        lv_obj_set_size(control, 80, 40);
        process_lvgl(50);
        REQUIRE(lv_obj_get_group(control) == group_);
        tap(control);
        REQUIRE(lv_group_get_focused(group_) == control);
        return control;
    }

    /// Opens an alert over the list, moves the focus into it, then closes it.
    void open_and_close_alert(const std::function<void()>& while_open = nullptr) {
        lv_obj_t* dialog = helix::ui::modal_alert("Title", "Message");
        focus_inside(dialog);
        if (while_open)
            while_open();
        Modal::hide(dialog);
        process_lvgl(400);
        REQUIRE(ModalStack::instance().top_dialog() == nullptr);
    }

    lv_obj_t* list = nullptr;
    lv_obj_t* rows[kRows] = {};

  private:
    lv_group_t* previous_group_;
    lv_group_t* group_;
};

} // namespace

TEST_CASE_METHOD(FocusReturnFx,
                 "focus goes back without scrolling to a row the screen has scrolled away from",
                 "[modal][focus]") {
    // A dialog the app raises on its own (an error) can open after the user scrolled on
    // past the row that holds the focus.
    lv_obj_t* row = tap_a_high_row();
    lv_obj_scroll_to_y(list, lv_obj_get_scroll_bottom(list), LV_ANIM_OFF);
    lv_obj_update_layout(list);
    const int32_t scrolled = lv_obj_get_scroll_y(list);
    REQUIRE(scrolled > 0);

    open_and_close_alert();

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

TEST_CASE_METHOD(FocusReturnFx,
                 "a dialog whose opener went away leaves no focus and the scroll as it was",
                 "[modal][focus]") {
    lv_obj_t* opener = lv_button_create(test_screen());
    lv_obj_set_size(opener, 100, 40);
    lv_obj_align(opener, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_update_layout(opener);
    tap(opener);
    REQUIRE(lv_group_get_focused(lv_group_get_default()) == opener);
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    open_and_close_alert([opener] { lv_obj_delete(opener); });

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == nullptr);
}

namespace {
helix::ui::InfoQrModal::Config qr_config();
} // namespace

TEST_CASE_METHOD(FocusReturnFx,
                 "a dialog destroyed while it shows leaves the screen behind it scrolled as it was",
                 "[modal][focus]") {
    lv_obj_t* row = tap_a_high_row();
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    auto picker = std::make_unique<helix::ui::InfoQrModal>(qr_config());
    REQUIRE(picker->show_modal(lv_screen_active()));
    lv_obj_t* control = lv_button_create(picker->dialog());
    lv_obj_set_size(control, 80, 40);
    process_lvgl(50);
    tap(control);
    REQUIRE(lv_group_get_focused(lv_group_get_default()) == control);
    picker.reset();
    process_lvgl(100);

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

TEST_CASE_METHOD(FocusReturnFx, "a dialog from the static factory gives the focus back too",
                 "[modal][focus]") {
    lv_obj_t* row = tap_a_high_row();
    const int32_t scrolled = lv_obj_get_scroll_y(list);

    lv_obj_t* bare = Modal::show("print_cancel_confirm_modal");
    focus_inside(bare);
    Modal::hide(bare);
    process_lvgl(400);

    CHECK(lv_obj_get_scroll_y(list) == scrolled);
    CHECK(lv_group_get_focused(lv_group_get_default()) == row);
}

// InfoQrModal open/close stress with the SW render thread live and a
// synchronous refresh between each cycle - the shape of the #1673 K1 crash,
// where the swdraw thread blended a transitional layer source the modal
// teardown had already freed. Host test builds run the same single render
// thread as the device (LV_USE_OS=PTHREAD, LV_DRAW_SW_DRAW_UNIT_CNT=1), so an
// unbalanced free surfaces here as an ASAN use-after-free instead of only on
// slow dual-core hardware.
//
// Run under ASAN on the test host:
//   scripts/test-host-run.sh asan '[info_qr_modal]'
// Soak locally:
//   INFO_QR_STRESS_ITERATIONS=500 ./build/bin/helix-tests '[info_qr_modal]'
//
// Tagged [.ui_integration] (hidden by default) - needs the XML component
// tree on disk. Mirrors test_action_prompt_modal_stress.cpp's tagging.

namespace {

int env_iterations(int default_count) {
    if (const char* v = std::getenv("INFO_QR_STRESS_ITERATIONS")) {
        try {
            int n = std::stoi(v);
            if (n > 0)
                return n;
        } catch (...) {
        }
    }
    return default_count;
}

helix::ui::InfoQrModal::Config qr_config() {
    helix::ui::InfoQrModal::Config cfg;
    cfg.icon = "mdi-help-circle";
    cfg.title = "QR stress";
    cfg.message = "render-thread race stress";
    cfg.url = "https://helixscreen.org/help";
    cfg.url_text = "helixscreen.org/help";
    return cfg;
}

// Counts every widget on the screen and both layers. Modal teardown reparents
// a dying dialog to lv_layer_top() before its async delete, so a census of the
// screen alone stays green through a dropped delete; walking all three roots
// catches both the stranded-on-screen and stranded-on-layer shapes.
size_t widget_census(lv_obj_t* obj) {
    size_t n = 1;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i)
        n += widget_census(lv_obj_get_child(obj, i));
    return n;
}

size_t ui_census() {
    return widget_census(lv_screen_active()) + widget_census(lv_layer_top()) +
           widget_census(lv_layer_sys());
}

lv_obj_t* show_one() {
    if (!helix::ui::InfoQrModal::show_owned(qr_config())) {
        SKIP("info_qr_modal component not available in test fixture");
    }
    auto& stack = ModalStack::instance();
    lv_obj_t* dialog = stack.top_dialog();
    REQUIRE(dialog != nullptr);
    // The QR canvas is the qr slot's only child; asserting it keeps a
    // registration regression from turning the whole case into a no-op.
    lv_obj_t* frame = lv_xml_component_get_slot(dialog, "qr");
    REQUIRE(frame != nullptr);
    REQUIRE(lv_obj_get_child_count(frame) == 1);
    return dialog;
}

// One device-shaped cycle: build, force the synchronous refresh that hands
// draw tasks (including the QR frame's transitional layer) to the swdraw
// thread, then hide so the async delete races whatever the thread still holds.
void cycle_modal(LVGLUITestFixture& fx, lv_obj_t* dialog, int ticks) {
    lv_obj_update_layout(dialog);
    lv_refr_now(nullptr);
    Modal::hide(dialog);
    fx.process_lvgl(ticks);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "InfoQrModal stress: show-refresh-hide cycles",
                 "[info_qr_modal][stress][.ui_integration]") {
    const size_t baseline = ui_census();
    const int iterations = env_iterations(150);
    spdlog::info("[info_qr-stress/cycles] {} iterations", iterations);

    for (int i = 0; i < iterations; ++i) {
        lv_obj_t* dialog = show_one();
        cycle_modal(*this, dialog, 3 + (i % 8));
    }

    process_lvgl(120);
    REQUIRE(ModalStack::instance().stack_empty());
    REQUIRE(ui_census() == baseline);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "InfoQrModal stress: reshow while the previous delete is in flight",
                 "[info_qr_modal][stress][.ui_integration]") {
    const size_t baseline = ui_census();
    const int iterations = env_iterations(200);
    spdlog::info("[info_qr-stress/reshow] {} iterations", iterations);

    for (int i = 0; i < iterations; ++i) {
        lv_obj_t* previous = ModalStack::instance().top_dialog();
        if (previous != nullptr) {
            lv_obj_update_layout(previous);
            lv_refr_now(nullptr);
            Modal::hide(previous);
        }
        show_one(); // built while the old dialog's async delete is still queued
        process_lvgl(1);
    }

    Modal::hide(ModalStack::instance().top_dialog());
    process_lvgl(120);
    REQUIRE(ModalStack::instance().stack_empty());
    REQUIRE(ui_census() == baseline);
}

TEST_CASE_METHOD(LVGLUITestFixture, "InfoQrModal stress: burst queued before a single drain",
                 "[info_qr_modal][stress][.ui_integration]") {
    const size_t baseline = ui_census();
    const int bursts = env_iterations(40);
    const int pairs_per_burst = 8;
    spdlog::info("[info_qr-stress/burst] {} bursts x {} pairs", bursts, pairs_per_burst);

    for (int b = 0; b < bursts; ++b) {
        for (int p = 0; p < pairs_per_burst; ++p) {
            lv_obj_t* dialog = show_one();
            lv_obj_update_layout(dialog);
            lv_refr_now(nullptr);
            Modal::hide(dialog); // no ticks: deletes pile up on the
                                 // async list like they do on a
                                 // slow board's long tick
        }
        process_lvgl(1);
    }

    process_lvgl(120);
    REQUIRE(ModalStack::instance().stack_empty());
    REQUIRE(ui_census() == baseline);
}

// show_low_ram_resonance_warning clears the caller's handle on every close.
//
// The stored handle is the caller's re-entry guard: both call sites open the
// dialog only `if (!handle)`. A close path that leaves the handle set makes
// resonance calibration a silent no-op for the rest of the panel's life, so
// every path the user can take has to clear it.

namespace {

class LowRamWarningFixture : public LVGLUITestFixture {
  public:
    LowRamWarningFixture() {
        helix::ui::modal_init_subjects();
    }

    ~LowRamWarningFixture() override {
        if (lv_obj_t* top = Modal::get_top()) {
            Modal::hide(top);
        }
        settle();
    }

    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static void press(lv_obj_t* dialog, const char* name) {
        lv_obj_t* button = lv_obj_find_by_name(dialog, name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    }

    helix::ui::WidgetRef handle;
};

} // namespace

TEST_CASE_METHOD(LowRamWarningFixture, "Low-RAM warning clears its handle when confirmed",
                 "[modal][low_ram]") {
    helix::ui::ConfirmOptions opts;
    helix::ui::show_low_ram_resonance_warning(256, &handle, []() {}, opts);
    REQUIRE(handle.get() != nullptr);

    press(handle, "btn_primary");
    settle();

    CHECK(handle.get() == nullptr);
}

TEST_CASE_METHOD(LowRamWarningFixture,
                 "Low-RAM warning clears its handle when cancelled by a caller with on_cancel",
                 "[modal][low_ram]") {
    // A caller that supplies on_cancel latches the dialog's answered_ flag,
    // which suppresses the dismissal report. The handle still has to be cleared,
    // or the caller's `if (!handle)` guard blocks every later attempt.
    bool cancelled = false;
    helix::ui::ConfirmOptions opts;
    opts.on_cancel = [&cancelled]() { cancelled = true; };
    helix::ui::show_low_ram_resonance_warning(256, &handle, []() {}, opts);
    REQUIRE(handle.get() != nullptr);

    press(handle, "btn_secondary");
    settle();

    CHECK(cancelled);
    CHECK(handle.get() == nullptr);
}
