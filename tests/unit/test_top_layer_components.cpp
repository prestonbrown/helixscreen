// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The busy overlay, the loading pill and the lock screen are XML components
// created on lv_layer_top(). Their text takes the same font and color it had
// when C++ built them, and showing and hiding them leaves the layer as it was.

#include "ui_busy_overlay.h"
#include "ui_lock_screen.h"
#include "ui_nav_transitions.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/lock_manager_test_access.h"
#include "core/update_queue.h"
#include "remote_screen_settings_manager.h"
#include "theme_manager.h"
#include "utf8_validation.h"

#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
namespace text = helix::text_io;

namespace {

lv_obj_t* find_on_top_layer(const char* name) {
    return lv_obj_find_by_name(lv_layer_top(), name);
}

const char* label_text(const char* name) {
    lv_obj_t* label = find_on_top_layer(name);
    return label ? lv_label_get_text(label) : nullptr;
}

bool same_color(lv_color_t a, lv_color_t b) {
    return lv_color_to_u32(a) == lv_color_to_u32(b);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Busy overlay label shows the overlay's text",
                 "[ui_busy_overlay][top_layer]") {
    BusyOverlay::hide();
    process_lvgl(20);

    SECTION("shown at once") {
        BusyOverlay::show("Preparing...", 0);
        REQUIRE(label_text("busy_overlay_label") != nullptr);
        CHECK(std::strcmp(label_text("busy_overlay_label"), "Preparing...") == 0);

        BusyOverlay::set_progress("Downloading", 45.0f);
        CHECK(std::strcmp(label_text("busy_overlay_label"), "Downloading... 45%") == 0);

        BusyOverlay::show("Second", 0);
        CHECK(std::strcmp(label_text("busy_overlay_label"), "Second") == 0);
    }

    SECTION("progress set during the grace period appears with the overlay") {
        BusyOverlay::show("Preparing...", 30);
        BusyOverlay::set_progress("Uploading", 12.0f);
        CHECK(find_on_top_layer("busy_overlay_label") == nullptr);
        REQUIRE(advance_until([] { return BusyOverlay::is_visible(); }, 200));
        REQUIRE(label_text("busy_overlay_label") != nullptr);
        CHECK(std::strcmp(label_text("busy_overlay_label"), "Uploading... 12%") == 0);
    }

    BusyOverlay::hide();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Busy overlay text too long for it is cut between characters",
                 "[ui_busy_overlay][top_layer]") {
    BusyOverlay::hide();
    process_lvgl(20);

    // Two-byte characters only: every odd byte count lands inside one.
    std::string accented;
    for (int i = 0; i < 300; ++i) {
        accented += "\xC3\xA9";
    }

    SECTION("a message") {
        BusyOverlay::show(accented, 0);
        const char* shown = label_text("busy_overlay_label");
        REQUIRE(shown != nullptr);
        const std::string text(shown);
        CHECK(text::is_valid_utf8(text));
        CHECK(accented.compare(0, text.size(), text) == 0);
        CHECK(text.size() >= 200);
    }

    SECTION("a progress line keeps its percentage") {
        BusyOverlay::show("Preparing...", 0);
        BusyOverlay::set_progress(accented, 45.0f);
        const char* shown = label_text("busy_overlay_label");
        REQUIRE(shown != nullptr);
        const std::string text(shown);
        CHECK(text::is_valid_utf8(text));
        CHECK(text.size() >= 200);
        REQUIRE(text.size() > 7);
        CHECK(text.compare(text.size() - 7, 7, "... 45%") == 0);
    }

    BusyOverlay::hide();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Busy overlay keeps its spinner and small text font",
                 "[ui_busy_overlay][top_layer]") {
    BusyOverlay::hide();
    process_lvgl(20);
    BusyOverlay::show("Please wait...", 0);

    CHECK(find_on_top_layer("busy_overlay_spinner") != nullptr);
    lv_obj_t* label = find_on_top_layer("busy_overlay_label");
    REQUIRE(label != nullptr);
    CHECK(lv_obj_get_style_text_font(label, LV_PART_MAIN) == theme_manager_get_font("font_small"));
    CHECK(same_color(lv_obj_get_style_text_color(label, LV_PART_MAIN),
                     theme_manager_get_color("text")));

    BusyOverlay::hide();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Busy overlay show/hide cycles leave the top layer as it was",
                 "[ui_busy_overlay][top_layer]") {
    BusyOverlay::hide();
    process_lvgl(20);
    // The baseline counts only a top layer with no overlay on it, so an overlay
    // that is never deleted shows up as a changed count, not as the baseline.
    REQUIRE(find_on_top_layer("busy_overlay_label") == nullptr);
    const uint32_t before = lv_obj_get_child_count(lv_layer_top());

    for (int i = 0; i < 5; ++i) {
        BusyOverlay::show("Cycle", 0);
        REQUIRE(BusyOverlay::is_visible());
        CHECK(lv_obj_get_child_count(lv_layer_top()) > before);
        BusyOverlay::hide();
        process_lvgl(20);
        CHECK(lv_obj_get_child_count(lv_layer_top()) == before);
    }

    CHECK(lv_obj_get_child_count(lv_layer_top()) == before);
    CHECK(find_on_top_layer("busy_overlay_label") == nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Loading pill is a white label in the top layer's base font",
                 "[navigation][loading_pill][top_layer]") {
    const uint32_t before = lv_obj_get_child_count(lv_layer_top());

    lv_obj_t* pill = helix::nav::make_loading_scrim();
    REQUIRE(pill != nullptr);
    CHECK(lv_obj_get_parent(pill) == lv_layer_top());
    CHECK_FALSE(lv_obj_is_scrollable(pill));
    CHECK(lv_obj_get_style_border_width(pill, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_bg_opa(pill, LV_PART_MAIN) == LV_OPA_80);

    lv_obj_t* label = lv_obj_find_by_name(pill, "loading_scrim_label");
    REQUIRE(label != nullptr);
    CHECK(std::strcmp(lv_label_get_text(label), lv_tr("Loading...")) == 0);
    CHECK(same_color(lv_obj_get_style_text_color(label, LV_PART_MAIN), lv_color_white()));
    CHECK(lv_obj_get_style_text_font(label, LV_PART_MAIN) ==
          lv_obj_get_style_text_font(lv_layer_top(), LV_PART_MAIN));

    helix::ui::safe_delete_deferred(pill);
    process_lvgl(20);
    CHECK(lv_obj_get_child_count(lv_layer_top()) == before);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Lock screen component is the full-screen top-layer root",
                 "[lock_screen][top_layer]") {
    auto& lock = helix::ui::LockScreenOverlay::instance();
    lock.hide();
    process_lvgl(20);
    const uint32_t before = lv_obj_get_child_count(lv_layer_top());

    lock.show();
    REQUIRE(lock.is_visible());
    REQUIRE(lv_obj_get_child_count(lv_layer_top()) == before + 1);
    lv_obj_t* root = lv_obj_get_child(lv_layer_top(), -1);
    lv_obj_update_layout(root);
    CHECK(lv_obj_is_clickable(root));
    CHECK(lv_obj_get_width(root) == lv_obj_get_width(lv_layer_top()));
    CHECK(lv_obj_get_height(root) == lv_obj_get_height(lv_layer_top()));
    CHECK(lv_obj_find_by_name(root, "lock_keypad") != nullptr);

    lock.hide();
    process_lvgl(20);
    for (int i = 0; i < 3; ++i) {
        lock.show();
        lock.hide();
        process_lvgl(20);
    }
    CHECK(lv_obj_get_child_count(lv_layer_top()) == before);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Lock screen counts down a wait and takes no PIN during it",
                 "[lock_screen][top_layer][lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));
    mgr.lock();
    for (int i = 0; i < 5; ++i) {
        mgr.attempt_pin("0000", helix::PinSource::Local);
    }
    REQUIRE(mgr.retry_wait_seconds(helix::PinSource::Local) == 30);

    auto& screen = helix::ui::LockScreenOverlay::instance();
    screen.hide();
    process_lvgl(20);
    screen.show();
    REQUIRE(screen.is_visible());
    const auto shows_wait = [](const char* left) {
        const char* text = label_text("lock_error_label");
        return text && std::string(text).find(left) != std::string::npos;
    };
    CHECK(shows_wait("0:30"));
    const auto keys_disabled = [] {
        bool all = true;
        for (const char* key : {"lock_digit_1", "lock_digit_0", "lock_backspace", "lock_confirm"}) {
            lv_obj_t* obj = find_on_top_layer(key);
            all = all && obj && lv_obj_has_state(obj, LV_STATE_DISABLED);
        }
        return all;
    };
    CHECK(keys_disabled());

    clock.at += std::chrono::seconds(5);
    for (int d : {1, 2, 3, 4}) {
        screen.on_digit(d);
    }
    screen.on_confirm();
    CHECK(shows_wait("0:25")); // a key refreshes the wait and is not taken
    CHECK(mgr.is_locked());

    clock.at += std::chrono::seconds(25);
    screen.on_digit(1);
    CHECK_FALSE(lv_obj_has_state(find_on_top_layer("lock_digit_1"), LV_STATE_DISABLED));
    for (int d : {2, 3, 4}) {
        screen.on_digit(d);
    }
    screen.on_confirm();
    CHECK_FALSE(mgr.is_locked());
    process_lvgl(20);
    CHECK_FALSE(screen.is_visible());
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Lock screen takes a local PIN through a remote wait",
                 "[lock_screen][top_layer][lock]") {
    LockManagerFakeClock clock;
    auto& mgr = helix::LockManager::instance();
    REQUIRE(mgr.set_pin("1234"));
    mgr.lock();
    for (int i = 0; i < 5; ++i) {
        mgr.attempt_pin("0000", helix::PinSource::Remote);
    }
    REQUIRE(mgr.retry_wait_seconds(helix::PinSource::Remote) == 30);
    bool remote = true;
    struct RemoteCheck {
        explicit RemoteCheck(bool* r) {
            helix::RemoteScreenSettingsManager::instance().set_remote_input_check(
                [r] { return *r; });
        }
        ~RemoteCheck() {
            helix::RemoteScreenSettingsManager::instance().set_remote_input_check(nullptr);
        }
    } check(&remote);
    const auto tap = [](const char* key) {
        lv_obj_send_event(find_on_top_layer(key), LV_EVENT_CLICKED, nullptr);
    };
    const auto error_has = [](const char* part) {
        const char* text = label_text("lock_error_label");
        return text && std::string(text).find(part) != std::string::npos;
    };

    auto& screen = helix::ui::LockScreenOverlay::instance();
    screen.hide();
    process_lvgl(20);
    screen.show();
    REQUIRE(screen.is_visible());
    CHECK_FALSE(lv_obj_has_state(find_on_top_layer("lock_digit_1"), LV_STATE_DISABLED));

    tap("lock_digit_1"); // a browser's key: refused, with its wait
    CHECK(error_has("0:30"));

    remote = false;
    for (const char* key : {"lock_digit_1", "lock_digit_2", "lock_digit_3", "lock_digit_4"}) {
        tap(key);
    }
    tap("lock_confirm");
    CHECK_FALSE(mgr.is_locked());
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();
}
