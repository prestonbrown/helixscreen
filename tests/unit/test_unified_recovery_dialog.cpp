// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_emergency_stop.h"
#include "ui_modal.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_wake_request.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// A suppressed shutdown is latched, not swallowed (#1345): both producers of the
// recovery dialog are edge-driven, so a host that goes down and stays down is
// reported exactly once.
TEST_CASE_METHOD(LVGLTestFixture,
                 "A shutdown that lands inside a suppression window surfaces when it expires",
                 "[recovery][suppress][1345]") {
    auto& estop = EmergencyStopOverlay::instance();
    EmergencyStopOverlayTestAccess::reset_recovery_reason(estop);
    EmergencyStopOverlayTestAccess::reset_suppression(estop);

    // A window with no shutdown behind it expires silently.
    estop.suppress_recovery_dialog(50);
    // process_lvgl(), not lv_tick_inc() + lv_timer_handler(): the raw handler
    // does not terminate under the test harness.
    process_lvgl(100);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(EmergencyStopOverlayTestAccess::recovery_reason(estop) == RecoveryReason::NONE);

    estop.suppress_recovery_dialog(50);
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(EmergencyStopOverlayTestAccess::recovery_reason(estop) == RecoveryReason::NONE);

    process_lvgl(100);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(estop.is_recovery_suppressed());
    REQUIRE(EmergencyStopOverlayTestAccess::recovery_reason(estop) == RecoveryReason::SHUTDOWN);

    EmergencyStopOverlayTestAccess::reset_recovery_reason(estop);
    EmergencyStopOverlayTestAccess::reset_suppression(estop);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "A re-check a guard declines keeps the shutdown latched instead of eating it",
                 "[recovery][suppress][1345]") {
    // The other half of the latch's contract. Surfacing the reason when the
    // window expires is only non-lossy if the reason survives a re-check that
    // show_recovery_for_main() refuses: the latch is the ONLY copy by then, so
    // consuming it ahead of the guards loses the shutdown.
    auto& estop = EmergencyStopOverlay::instance();
    EmergencyStopOverlayTestAccess::reset_recovery_reason(estop);
    EmergencyStopOverlayTestAccess::reset_suppression(estop);
    EmergencyStopOverlayTestAccess::reset_pending_recovery_reason(estop);

    // The recovery dialog's Restart button sets this, and only a klippy READY
    // clears it. An MCU that comes back up in a hard shutdown never delivers one
    // - a Klipper RESTART cannot clear an MCU shutdown - so the guard is still
    // true when the window ends, and stays true.
    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, true);

    estop.suppress_recovery_dialog(50);
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(EmergencyStopOverlayTestAccess::pending_recovery_reason(estop) ==
            RecoveryReason::SHUTDOWN);

    // Window expires, the re-check fires, the restart guard declines it.
    process_lvgl(100);

    CHECK(EmergencyStopOverlayTestAccess::recovery_reason(estop) == RecoveryReason::NONE);
    REQUIRE(EmergencyStopOverlayTestAccess::pending_recovery_reason(estop) ==
            RecoveryReason::SHUTDOWN);

    // The restart resolves - or the user stops waiting on it - and the retry
    // that the decline armed has to surface what was held.
    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, false);
    process_lvgl(3000);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(EmergencyStopOverlayTestAccess::recovery_reason(estop) == RecoveryReason::SHUTDOWN);
    CHECK(EmergencyStopOverlayTestAccess::pending_recovery_reason(estop) == RecoveryReason::NONE);

    EmergencyStopOverlayTestAccess::reset_recovery_reason(estop);
    EmergencyStopOverlayTestAccess::reset_suppression(estop);
    EmergencyStopOverlayTestAccess::reset_pending_recovery_reason(estop);
}

// restart_klipper() and firmware_restart() arm a restart window and no suppression
// window. It has to end by itself: an MCU that comes back up in a hard shutdown
// never sends the klippy READY that would clear it.
TEST_CASE_METHOD(LVGLTestFixture,
                 "The restart guard suppresses a shutdown only until its window ends",
                 "[recovery][suppress]") {
    auto& estop = EmergencyStopOverlay::instance();
    EmergencyStopOverlayTestAccess::reset_recovery_reason(estop);
    EmergencyStopOverlayTestAccess::reset_suppression(estop);
    EmergencyStopOverlayTestAccess::reset_pending_recovery_reason(estop);
    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, true);
    REQUIRE(estop.is_expected_restart());

    // Well inside the window the restart is still in flight.
    lv_tick_inc(recovery_suppression::kRestartFlagTimeout / 2);
    CHECK(estop.is_expected_restart());
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    process_lvgl(50);
    REQUIRE(EmergencyStopOverlayTestAccess::recovery_reason(estop) == RecoveryReason::NONE);

    // No READY arrives, so only the backstop ends the window.
    lv_tick_inc(recovery_suppression::kRestartFlagTimeout / 2 + 1000);
    CHECK_FALSE(estop.is_expected_restart());
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    process_lvgl(50);
    REQUIRE(EmergencyStopOverlayTestAccess::recovery_reason(estop) == RecoveryReason::SHUTDOWN);

    EmergencyStopOverlayTestAccess::reset_recovery_reason(estop);
    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, false);
}

// The LONG window stays short: a spurious dialog for a restart chained after
// SAVE_CONFIG costs less than hiding a real shutdown that lands a minute later.
TEST_CASE_METHOD(LVGLTestFixture,
                 "Recovery suppression - LONG window closes well before a late shutdown",
                 "[recovery][suppress]") {
    auto& estop = EmergencyStopOverlay::instance();

    estop.suppress_recovery_dialog(recovery_suppression::LONG);
    REQUIRE(estop.is_recovery_suppressed());

    // Still suppressed across the immediate SAVE_CONFIG restart it exists for.
    lv_tick_inc(recovery_suppression::LONG / 2);
    REQUIRE(estop.is_recovery_suppressed());

    // A genuine shutdown at ~57s (the observed real-world case) MUST reach the
    // user. This assertion fails if LONG is widened to cover chained restarts.
    lv_tick_inc(57000 - (recovery_suppression::LONG / 2));
    INFO("recovery_suppression::LONG = " << recovery_suppression::LONG);
    REQUIRE_FALSE(estop.is_recovery_suppressed());
    REQUIRE_FALSE(estop.is_expected_restart());
}

// LVGLUITestFixture recovery cases SIGSEGV on macOS and pass on Linux; cause unknown.
#ifndef __APPLE__

namespace {
int recovery_card_count() {
    int count = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(lv_screen_active()); i++) {
        lv_obj_t* backdrop = lv_obj_get_child(lv_screen_active(), i);
        if (backdrop && lv_obj_find_by_name(backdrop, "klipper_recovery_card")) {
            count++;
        }
    }
    return count;
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Unified recovery dialog - SHUTDOWN raises one card that DISCONNECTED retitles",
                 "[recovery][integration][buttons][2037]") {
    auto& estop = EmergencyStopOverlay::instance();
    int wakes = 0;
    helix::set_display_wake_handler([&wakes] { ++wakes; });

    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    process_lvgl(50);
    helix::set_display_wake_handler(nullptr);
    CHECK(wakes == 1);

    lv_obj_t* dialog = lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card");
    REQUIRE(dialog != nullptr);
    lv_obj_t* title = lv_obj_find_by_name(dialog, "recovery_title");
    REQUIRE(title != nullptr);
    CHECK(std::string(lv_label_get_text(title)).find("Shutdown") != std::string::npos);

    lv_obj_t* restart_row = lv_obj_find_by_name(dialog, "recovery_restart_actions");
    lv_obj_t* dismiss_btn = lv_obj_find_by_name(dialog, "recovery_dismiss_btn");
    REQUIRE(restart_row != nullptr);
    REQUIRE(dismiss_btn != nullptr);
    CHECK(lv_obj_find_by_name(dialog, "btn_primary") != nullptr);
    CHECK(lv_obj_find_by_name(dialog, "btn_secondary") != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(restart_row));
    CHECK_FALSE(lv_obj_is_hidden(dismiss_btn));

    // Klippy drops off altogether: the same card says so and keeps its restarts.
    estop.show_recovery_for(RecoveryReason::DISCONNECTED);
    process_lvgl(50);
    CHECK(recovery_card_count() == 1);
    CHECK(std::string(lv_label_get_text(title)).find("Disconnected") != std::string::npos);
    CHECK_FALSE(lv_obj_is_hidden(restart_row));

    lv_obj_send_event(dismiss_btn, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") == nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Recovery dialog - a restart tap refused while one is in flight keeps the dialog",
                 "[recovery][integration][restart_in_flight]") {
    auto& estop = EmergencyStopOverlay::instance();
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    process_lvgl(50);
    REQUIRE(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") != nullptr);

    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, true);
    SECTION("Firmware Restart") {
        EmergencyStopOverlayTestAccess::recovery_firmware_restart_clicked();
    }
    SECTION("Restart Klipper") {
        EmergencyStopOverlayTestAccess::recovery_restart_klipper_clicked();
    }
    process_lvgl(50);

    CHECK(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") != nullptr);

    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, false);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Unified recovery dialog - DISCONNECTED shows dialog without waking",
                 "[recovery][integration][2037]") {
    auto& estop = EmergencyStopOverlay::instance();
    int wakes = 0;
    helix::set_display_wake_handler([&wakes] { ++wakes; });

    estop.show_recovery_for(RecoveryReason::DISCONNECTED);
    process_lvgl(50);
    helix::set_display_wake_handler(nullptr);
    CHECK(wakes == 0);

    lv_obj_t* dialog = lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card");
    REQUIRE(dialog != nullptr);
    lv_obj_t* restart_row = lv_obj_find_by_name(dialog, "recovery_restart_actions");
    REQUIRE(restart_row != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(restart_row));
}

TEST_CASE_METHOD(LVGLUITestFixture, "Unified recovery dialog - returns after a backdrop dismiss",
                 "[recovery][integration]") {
    // Every modal wires Modal::backdrop_click_cb unconditionally, so
    // a tap outside the card dismisses the recovery dialog without ever reaching
    // dismiss_recovery_dialog(). EmergencyStopOverlay is then holding a pointer to
    // a modal that has left the ModalStack, and the NEXT shutdown must still
    // reach the user rather than being spent clearing that stale pointer.
    auto& estop = EmergencyStopOverlay::instance();

    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    process_lvgl(50);

    lv_obj_t* dialog = lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card");
    REQUIRE(dialog != nullptr);

    lv_obj_t* backdrop = ModalStack::instance().backdrop_for(dialog);
    REQUIRE(backdrop != nullptr);

    // Drive the real dismissal: the click handler lives on the backdrop and only
    // acts when the event target IS the backdrop, which is exactly what
    // lv_obj_send_event() on the backdrop produces.
    lv_obj_send_event(backdrop, LV_EVENT_CLICKED, nullptr);

    // The 150ms exit animation plus the deferred backdrop deletion that its
    // completion callback schedules.
    process_lvgl(400);

    REQUIRE(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") == nullptr);
    // Pointer comparison only — the stack entry is gone, so no dereference.
    REQUIRE(ModalStack::instance().backdrop_for(dialog) == nullptr);

    // Klipper shuts down again. A second dialog must appear on THIS event, not
    // on the one after it.
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    process_lvgl(50);

    REQUIRE(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") != nullptr);
}

// Klipper (notably K2 builds) emits shutdown reasons as a JSON envelope; the dialog
// shows its msg text and moves the code into its own header slot.
TEST_CASE_METHOD(LVGLUITestFixture, "Recovery dialog - state_message is decoded for the user",
                 "[recovery][state_message][json][firmware_error_envelope]") {
    struct Row {
        const char* name;
        RecoveryReason reason;
        const char* state_message;
        std::vector<const char*> shows;
        std::vector<const char*> hides;
        const char* code;  // "" = the code label is hidden
        bool worded_above; // Klipper's sentence sits below our own wording
    };
    const auto row = GENERATE(values<Row>({
        {"none", RecoveryReason::SHUTDOWN, "", {"shutdown"}, {}, "", false},
        {"plain prose",
         RecoveryReason::SHUTDOWN,
         "flashforge_loadcell: Max force exceeded. Last weight was: 912g",
         {"Max force exceeded"},
         {},
         "",
         false},
        {"pure envelope",
         RecoveryReason::SHUTDOWN,
         R"({"code":"key1", "msg":"Internal error during ready callback: No active exception to reraise"})",
         {"Internal error during ready callback"},
         {"{", "\"msg\"", "key1"},
         "key1",
         false},
        // key9001 is not in the CFS table, so the plain msg shows.
        {"embedded envelope",
         RecoveryReason::SHUTDOWN,
         R"(Internal error during connect: !{"code":"key9001","msg":"MCU 'mcu' shutdown"})",
         {"MCU 'mcu' shutdown"},
         {"{"},
         "key9001",
         false},
        {"U1 envelope with footer",
         RecoveryReason::SHUTDOWN,
         R"({"coded": "0003-0522-0002-0008", "oneshot": 0, "msg":"Lost communication with MCU 'e0'"})"
         "\nOnce the underlying issue is corrected, use the\n"
         "\"FIRMWARE_RESTART\" command to reset the firmware, reload the\n"
         "config, and restart the host software.\n"
         "Printer is shutdown\n",
         {"Lost communication with MCU 'e0'", "FIRMWARE_RESTART"},
         {"{", "coded"},
         "0003-0522-0002-0008",
         true},
        {"curated CFS code",
         RecoveryReason::SHUTDOWN,
         R"({"code":"key298","msg":"MCU 'mcu' shutdown"})",
         {"MCU bridge daemon is shut down", "Firmware Restart"},
         {"{"},
         "key298",
         false},
        {"truncated envelope",
         RecoveryReason::SHUTDOWN,
         R"({"code":"key1", "msg":"No active exception to reraise)",
         {"No active exception to reraise"},
         {},
         "",
         false},
        {"DISCONNECTED",
         RecoveryReason::DISCONNECTED,
         "some error",
         {"disconnected"},
         {"some error"},
         "",
         false},
    }));
    INFO(row.name);

    auto& estop = EmergencyStopOverlay::instance();
    auto& ps = get_printer_state();
    estop.init(ps, nullptr);
    ps.network_state().set_klippy_state_message(row.state_message);

    estop.show_recovery_for(row.reason);
    process_lvgl(100);

    lv_obj_t* dialog = lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card");
    REQUIRE(dialog != nullptr);
    lv_obj_t* message = lv_obj_find_by_name(dialog, "recovery_message");
    lv_obj_t* code = lv_obj_find_by_name(dialog, "recovery_code");
    REQUIRE(message != nullptr);
    REQUIRE(code != nullptr);

    const std::string displayed = lv_label_get_text(message);
    CAPTURE(displayed);
    for (const char* text : row.shows) {
        CHECK(displayed.find(text) != std::string::npos);
    }
    for (const char* text : row.hides) {
        CHECK(displayed.find(text) == std::string::npos);
    }
    if (row.worded_above) {
        CHECK(displayed.find(row.shows.front()) > 0);
    }
    CHECK(std::string(lv_obj_is_hidden(code) ? "" : lv_label_get_text(code)) == row.code);
}

namespace {
// Packs cannot be unregistered (LVGL has no remove API), so the probe locale
// below outlives this case - but nothing else ever selects it, and restoring
// the identity locale keeps the rest of the shard on English lookups.
class ScopedIdentityLanguage {
  public:
    ~ScopedIdentityLanguage() {
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }
};
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Recovery dialog translates its content exactly once",
                 "[recovery][integration][i18n]") {
    auto& estop = EmergencyStopOverlay::instance();
    ScopedIdentityLanguage restore_lang;

    // A probe locale whose DISCONNECTED-title translation is itself another
    // real tag. Wrapping the recovery strings in lv_tr() twice sends the
    // already-translated text into the second lookup, and when that text
    // happens to be a tag in its own right the dialog shows the WRONG string
    // instead of merely falling back to the right one (bundle CSLYH92R showed
    // the harmless half: every refresh logged "tag is not found" for strings
    // that were already French).
    lv_translation_pack_t* pack = lv_translation_add_dynamic();
    REQUIRE(lv_translation_add_language(pack, "zz-once") == LV_RESULT_OK);
    int32_t lang_idx = lv_translation_get_language_index(pack, "zz-once");
    REQUIRE(lang_idx >= 0);
    lv_translation_tag_dsc_t* title_tag =
        lv_translation_add_tag(pack, "Printer Firmware Disconnected");
    REQUIRE(title_tag != nullptr);
    REQUIRE(lv_translation_set_tag_translation(pack, title_tag, lang_idx, "Printer Shutdown") ==
            LV_RESULT_OK);
    lv_translation_tag_dsc_t* chained_tag = lv_translation_add_tag(pack, "Printer Shutdown");
    REQUIRE(chained_tag != nullptr);
    REQUIRE(lv_translation_set_tag_translation(pack, chained_tag, lang_idx, "SECOND PASS") ==
            LV_RESULT_OK);

    lv_translation_set_language("zz-once");

    estop.show_recovery_for(RecoveryReason::DISCONNECTED);
    process_lvgl(50);

    lv_obj_t* dialog = lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card");
    REQUIRE(dialog != nullptr);
    lv_obj_t* title = lv_obj_find_by_name(dialog, "recovery_title");
    REQUIRE(title != nullptr);
    // One translation lands on the title's own string; two land on "SECOND PASS".
    REQUIRE(std::string(lv_label_get_text(title)) == "Printer Shutdown");
}

#endif // __APPLE__
