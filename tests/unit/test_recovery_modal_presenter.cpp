// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_cold_pull_overlay.h"
#include "ui_guided_device_flow.h"
#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_panel_calibration_pid.h"
#include "ui_panel_calibration_zoffset.h"
#include "ui_toast_manager.h"
#include "ui_touch_calibration_overlay.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/pid_calibration_panel_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "../test_helpers/zoffset_calibration_test_access.h"
#include "../ui_test_utils.h"
#include "action_prompt_manager.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_unit_link.h"
#include "app_constants.h"
#include "app_globals.h"
#include "cold_pull_runner.h"
#include "core/update_queue.h"
#include "display_wake_request.h"
#include "error_classify.h"
#include "gcode_response_routing.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "recovery_modal_presenter.h"
#include "safety_settings_manager.h"
#include "scope_exit.h"
#include "theme_manager.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

using TA = RecoveryModalPresenterTestAccess;

helix::ErrorEvent make_afc_jam() {
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::AFC;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Toolhead jam";
    e.detail = "tool_end jam detected";
    // Mirrors AmsBackendAfc::build_recovery_actions()'s toolhead-loaded branch:
    // Resume + Unload need a hot nozzle, AFC_RESET does not. Re-verified against
    // src/printer/ams_backend_afc.cpp:659 — verbatim match on all three actions.
    // TEST_MIRROR_OK: this is the presenter's INPUT, not its logic. The unit
    //                 under test is RecoveryModalPresenter; build_recovery_actions()
    //                 is private, needs mutex_ held plus tool_start_sensor_ /
    //                 current_lane_name_ state, and calling it would pull the
    //                 whole AFC backend into a modal test.
    e.recovery_actions = {
        {"Resume", "RESUME", "afc::resume", "primary", /*needs_hot_nozzle=*/true},
        {"Unload", "TOOL_UNLOAD", "afc::tool_unload", "", /*needs_hot_nozzle=*/true},
        {"Recover", "AFC_RESET", "afc::reset", "danger", /*needs_hot_nozzle=*/false},
    };
    return e;
}

/// Counts how many times @p needle appears across the recorded gcode scripts.
/// A substring match, because an action's gcode may be one line of a larger
/// script; the send layer itself adds nothing (test_gcode_file_modifier.cpp).
int gcode_count(const MoonrakerClientMock& c, const std::string& needle) {
    int n = 0;
    for (const auto& s : c.gcode_script_history()) {
        if (s.find(needle) != std::string::npos)
            ++n;
    }
    return n;
}

/// Presenter wired to a recording client so tests assert on the G-code that
/// actually reached the send chokepoint, not on internal flags.
class RecoveryPreheatFixture : public LVGLUITestFixture {
  public:
    RecoveryPreheatFixture()
        : mock_client_(MoonrakerClientMock::PrinterType::VORON_24),
          api_(mock_client_, get_printer_state()) {
        auto& st = get_printer_state();
        // execute_gcode() refuses everything while Klipper reads SHUTDOWN, which
        // is where the subjects initialize.
        st.set_klippy_state_sync(helix::KlippyState::READY);
        lv_subject_set_int(st.print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));

        SafetyLimits limits; // min_extrude_temp_celsius = 170 (Klipper default)
        api_.set_safety_limits(limits);

        // No AMS backend and no external spool: the preheat target resolves to
        // kDefaultLoadPreheatTemp, so the tests know what they are waiting for.
        helix::AmsState::instance().set_backend(nullptr);
        prev_cold_extrude_ = helix::SafetySettingsManager::instance().get_allow_cold_extrude();
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(false);

        set_nozzle_c(25);
        presenter_ = std::make_unique<helix::ui::RecoveryModalPresenter>(&api_);
    }

    ~RecoveryPreheatFixture() override {
        presenter_.reset();
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(prev_cold_extrude_);
    }

    void set_nozzle_c(int celsius) {
        lv_subject_set_int(
            get_printer_state().temperature_state().get_active_extruder_temp_subject(),
            celsius * 10);
    }

    helix::ui::RecoveryModalPresenter& presenter() {
        return *presenter_;
    }

    MoonrakerClientMock mock_client_;
    MoonrakerAPI api_;
    std::unique_ptr<helix::ui::RecoveryModalPresenter> presenter_;
    bool prev_cold_extrude_ = false;
};

} // namespace

// Cold-nozzle gate on filament-moving recovery actions
//
// A recovery tapped into a cold nozzle fails the same way the operation that
// raised the error did: three things can zero the heater between the fault and
// the tap (post-op cooldown, TURN_OFF_HEATERS on print ERROR, idle_timeout).

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "A nozzle one degree under a fractional extrusion minimum is still cold",
                 "[error-center][recovery-presenter][preheat]") {
    SafetyLimits limits;
    limits.min_extrude_temp_celsius = 180.5;
    api_.set_safety_limits(limits);
    presenter().present(make_afc_jam());
    process_lvgl(20);

    // Klipper refuses to extrude at 180 against a 180.5 minimum.
    set_nozzle_c(180);
    TA::tap(presenter(), "TOOL_UNLOAD");
    process_lvgl(20);

    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 0);
    CHECK(TA::preheating(presenter()));
}

TEST_CASE_METHOD(RecoveryPreheatFixture, "Reaching target dispatches the deferred recovery once",
                 "[error-center][recovery-presenter][preheat]") {
    presenter().present(make_afc_jam());
    process_lvgl(20);

    set_nozzle_c(25);
    TA::tap(presenter(), "TOOL_UNLOAD");
    process_lvgl(20);
    REQUIRE(gcode_count(mock_client_, "TOOL_UNLOAD") == 0);
    REQUIRE(TA::preheating(presenter()));

    // Comfortably past any target the resolver can pick (latch, material temp,
    // or kDefaultLoadPreheatTemp).
    set_nozzle_c(300);
    process_lvgl(600); // > one poll period

    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 1);
    CHECK_FALSE(TA::preheating(presenter()));

    // The poll timer must be gone, not merely idle: keep ticking and the count
    // must not climb.
    process_lvgl(1200);
    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 1);
}

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "A preheat that never reaches target gives up without dispatching",
                 "[error-center][recovery-presenter][preheat]") {
    presenter().present(make_afc_jam());
    process_lvgl(20);

    // The give-up must be visible to the user, not just to the log.
    std::vector<std::string> errors;
    helix::ui::set_test_notification_error_hook(
        [&errors](const std::string& m) { errors.push_back(m); });

    set_nozzle_c(25);
    TA::set_preheat_budget_ms(presenter(), 300);
    TA::tap(presenter(), "TOOL_UNLOAD");
    process_lvgl(20);
    REQUIRE(TA::preheating(presenter()));

    // Nozzle stays cold (no heater in a unit test) past the budget.
    process_lvgl(1500);

    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 0);
    CHECK_FALSE(TA::preheating(presenter())); // bounded, not an indefinite wait
    CHECK(errors.size() == 1);

    helix::ui::set_test_notification_error_hook(nullptr);
}

// Recovery actions that ask before sending

namespace {

helix::ErrorEvent make_seat_fault() {
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::GENERIC;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Tool half seated";
    e.detail = "A tool may be half seated";
    helix::RecoveryAction remove{"Remove tool", "MANUAL_TOOL_REMOVE", "t::remove", "danger"};
    remove.confirm_message = "Hold it";
    helix::RecoveryAction seat{"Tool is seated", "MANUAL_TOOL_SEAT TOOL=2", "t::seat", "primary"};
    e.recovery_actions = {seat, remove};
    return e;
}

} // namespace

namespace {

/// The background colour @p role paints, for telling which variant a button took.
lv_color_t style_bg(StyleRole role) {
    lv_style_value_t v{};
    REQUIRE(lv_style_get_prop(ThemeManager::instance().get_style(role), LV_STYLE_BG_COLOR, &v) ==
            LV_STYLE_RES_FOUND);
    return v.color;
}

/// Whether @p btn is filled with the theme colour @p token. A dialog's confirm
/// is filled with its accent under every button_style.
} // namespace

// The fault renders as the standard dialog with a modal_button_row

namespace {

lv_obj_t* fault_dialog() {
    auto& panel = helix::ui::get_recovery_fault_overlay();
    return panel.is_open() ? panel.get_root() : nullptr;
}

/// The button named @p name on the fault dialog, which must exist.
lv_obj_t* fault_button(const char* name) {
    lv_obj_t* dialog = fault_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* btn = lv_obj_find_by_name(dialog, name);
    REQUIRE(btn != nullptr);
    return btn;
}

bool shown(lv_obj_t* obj) {
    return !lv_obj_is_hidden(obj);
}

bool painted(lv_obj_t* btn, StyleRole role) {
    return lv_color_eq(lv_obj_get_style_bg_color(btn, LV_PART_MAIN), style_bg(role));
}

/// Tap @p name on the fault dialog the way a finger does.
void press(const char* name) {
    lv_obj_send_event(fault_button(name), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "A filament fault opens a panel, one styled button per action",
                 "[error-center][recovery-presenter][1838]") {
    presenter().present(make_afc_jam());
    process_lvgl(20);

    REQUIRE(fault_dialog() != nullptr);
    CHECK(ModalStack::instance().dialog_for_component("action_prompt_modal") == nullptr);

    CHECK_THAT(helix::test::subtree_text(lv_obj_find_by_name(fault_dialog(), "overlay_header")),
               Catch::Matchers::ContainsSubstring("TOOLHEAD JAM"));
    CHECK_THAT(helix::test::subtree_text(lv_obj_find_by_name(fault_dialog(), "dialog_message")),
               Catch::Matchers::ContainsSubstring("tool_end jam detected"));

    // First action at the right in the primary slot, the rest leftward.
    lv_obj_t* resume = fault_button("btn_primary");
    lv_obj_t* unload = fault_button("btn_secondary");
    lv_obj_t* recover = fault_button("btn_tertiary");
    CHECK(helix::test::subtree_text(resume).find("Resume") != std::string::npos);
    CHECK(helix::test::subtree_text(unload).find("Unload") != std::string::npos);
    CHECK(helix::test::subtree_text(recover).find("Recover") != std::string::npos);
    CHECK(shown(resume));
    CHECK(shown(unload));
    CHECK(shown(recover));
    CHECK_FALSE(shown(fault_button("btn_quaternary")));

    presenter().dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(RecoveryPreheatFixture, "A fault button sends its own gcode and closes",
                 "[error-center][recovery-presenter][1838]") {
    auto fault = make_afc_jam();
    presenter().present(fault);
    process_lvgl(20);

    press("btn_tertiary");
    process_lvgl(20);
    CHECK(gcode_count(mock_client_, "AFC_RESET") == 1);
    CHECK(gcode_count(mock_client_, "RESUME") == 0);
    CHECK_FALSE(presenter().is_visible());
    // Answered: the same fault re-notified stays down.
    presenter().present(fault);
    process_lvgl(20);
    CHECK_FALSE(presenter().is_visible());
}

TEST_CASE_METHOD(RecoveryPreheatFixture, "Closing a fault without an action sends nothing",
                 "[error-center][recovery-presenter][1838]") {
    // Back with an action that would send at once in the secondary slot, and the
    // OK button a fault with no actions offers.
    const bool back = GENERATE(true, false);
    CAPTURE(back);
    auto fault = make_afc_jam();
    if (back) {
        fault.recovery_actions = {fault.recovery_actions[0], fault.recovery_actions[2]};
    } else {
        fault.recovery_actions.clear();
    }
    presenter().present(fault);
    process_lvgl(20);
    REQUIRE(presenter().is_visible());

    if (back) {
        TA::user_dismiss(presenter());
    } else {
        lv_obj_t* ok = fault_button("btn_primary");
        CHECK(helix::test::subtree_text(ok).find(lv_tr("OK")) != std::string::npos);
        CHECK(shown(ok));
        CHECK_FALSE(shown(fault_button("btn_secondary")));
        press("btn_primary");
    }
    process_lvgl(20);

    CHECK(mock_client_.gcode_script_history().empty());
    CHECK_FALSE(TA::preheating(presenter()));
    CHECK_FALSE(presenter().is_visible());
    CHECK(TA::handled_detail(presenter()) == fault.detail);
}

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "A fault left with Back stays one tap away, and an answered one does not",
                 "[error-center][recovery-presenter][2448]") {
    // The toast the app was asked to show: its text, and that it never times out.
    std::vector<std::pair<std::string, uint32_t>> toasts;
    helix::ui::set_test_toast_hook([&toasts](ToastSeverity, const std::string& text, uint32_t ms) {
        toasts.emplace_back(text, ms);
    });
    ScopeExit unhook([] { helix::ui::set_test_toast_hook(nullptr); });

    const auto fault = make_afc_jam();
    presenter().present(fault);
    process_lvgl(20);
    REQUIRE(presenter().is_visible());

    SECTION("Back parks it behind a toast that opens it again") {
        TA::user_dismiss(presenter());
        process_lvgl(20);
        CHECK_FALSE(presenter().is_visible());
        CHECK(TA::parked(presenter()));
        REQUIRE(toasts.size() == 1);
        CHECK(toasts[0].first == "Toolhead jam");
        CHECK(toasts[0].second == 0);
        // The fault is still answered as far as a repeat notice goes: it stays down.
        presenter().present(fault);
        process_lvgl(20);
        CHECK_FALSE(presenter().is_visible());

        // The toast's button opens the fault with its buttons, and the toast is done.
        REQUIRE(helix::ui::fire_last_toast_action());
        process_lvgl(20);
        CHECK(presenter().is_visible());
        CHECK_FALSE(TA::parked(presenter()));
        CHECK(shown(fault_button("btn_primary")));
    }
    SECTION("closing the toast on purpose ends the parking") {
        TA::user_dismiss(presenter());
        process_lvgl(20);
        REQUIRE(TA::parked(presenter()));
        TA::close_toast(presenter());
        CHECK_FALSE(TA::parked(presenter()));
        CHECK(presenter().shown_fault() == nullptr);
    }
    SECTION("a button answers it: nothing is parked") {
        press("btn_tertiary");
        process_lvgl(20);
        CHECK_FALSE(presenter().is_visible());
        CHECK_FALSE(TA::parked(presenter()));
        CHECK(toasts.empty());
    }
    SECTION("the fault ending takes the toast down") {
        TA::user_dismiss(presenter());
        process_lvgl(20);
        REQUIRE(TA::parked(presenter()));
        presenter().dismiss();
        CHECK_FALSE(TA::parked(presenter()));
        CHECK(helix::ui::last_action_toast_dismissed());
    }
    SECTION("a different fault replaces the parked one") {
        TA::user_dismiss(presenter());
        process_lvgl(20);
        REQUIRE(TA::parked(presenter()));
        auto other = fault;
        other.detail = "lane2 failed to load";
        presenter().present(other);
        process_lvgl(20);
        CHECK(presenter().is_visible());
        CHECK_FALSE(TA::parked(presenter()));
        CHECK(helix::ui::last_action_toast_dismissed());
    }

    presenter().dismiss();
    process_lvgl(20);
}

namespace {

/// A different fault from make_afc_jam(), with a different command behind each slot.
helix::ErrorEvent make_hub_fault() {
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::AFC;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Hub jam";
    e.detail = "hub is jammed";
    e.recovery_actions = {
        {"Eject", "LANE_EJECT", "afc::eject", "primary", /*needs_hot_nozzle=*/false},
        {"Reset", "AFC_RESET", "afc::reset", "danger", /*needs_hot_nozzle=*/false},
    };
    return e;
}

} // namespace

TEST_CASE_METHOD(
    RecoveryPreheatFixture,
    "A fault that replaces another shows its own buttons, each sending its own command",
    "[error-center][recovery-presenter][2448]") {
    // The user's tap closed the panel, Klipper refused it at once with a new fault:
    // whatever stage the close has reached, the buttons on screen are the new fault's.
    const int stage = GENERATE(0, 1, 2);
    CAPTURE(stage);
    set_nozzle_c(300);
    presenter().present(make_afc_jam());
    process_lvgl(20);
    REQUIRE(presenter().is_visible());
    if (stage >= 1) {
        presenter().dismiss(); // queued close, not yet run
    }
    if (stage >= 2) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(1); // the panel is sliding out
    }
    presenter().forget_handled_fault();
    presenter().present(make_hub_fault());
    process_lvgl(400);

    REQUIRE(presenter().is_visible());
    CHECK_THAT(helix::test::subtree_text(lv_obj_find_by_name(fault_dialog(), "dialog_message")),
               Catch::Matchers::ContainsSubstring("hub is jammed"));
    CHECK(helix::test::subtree_text(fault_button("btn_primary")).find("Eject") !=
          std::string::npos);
    CHECK(helix::test::subtree_text(fault_button("btn_secondary")).find("Reset") !=
          std::string::npos);
    CHECK_FALSE(shown(fault_button("btn_tertiary")));

    press("btn_primary");
    process_lvgl(20);
    CHECK(gcode_count(mock_client_, "LANE_EJECT") == 1);
    CHECK(gcode_count(mock_client_, "RESUME") == 0);
    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 0);
}

TEST_CASE_METHOD(RecoveryPreheatFixture, "A new fault right after a dismiss is not closed with it",
                 "[error-center][recovery-presenter][2448]") {
    presenter().present(make_afc_jam());
    process_lvgl(20);
    REQUIRE(presenter().is_visible());

    // The bridge's pass: the old fault ends and a new one begins before the queue runs.
    presenter().dismiss();
    presenter().present(make_hub_fault());
    process_lvgl(400);

    CHECK(presenter().is_visible());
    REQUIRE(fault_dialog() != nullptr);
    CHECK(helix::test::subtree_text(fault_button("btn_primary")).find("Eject") !=
          std::string::npos);

    // The user's own Back on it is still an unanswered fault, not a silent close.
    TA::user_dismiss(presenter());
    process_lvgl(400);
    CHECK(TA::parked(presenter()));
    presenter().dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "A fault raised under a screen that covers the panel comes up",
                 "[error-center][recovery-presenter][2448]") {
    presenter().present(make_afc_jam());
    process_lvgl(20);
    REQUIRE(presenter().is_visible());
    lv_obj_t* panel_root = fault_dialog();

    // Print Status opens over it when a print starts.
    lv_obj_t* cover = lv_obj_create(lv_screen_active());
    NavigationManager::instance().register_overlay_instance(cover, nullptr);
    helix::nav::push_overlay(cover);
    process_lvgl(400);
    REQUIRE(helix::nav::is_in_stack(panel_root));
    REQUIRE_FALSE(helix::nav::is_on_top(panel_root));

    SECTION("a different fault") {
        presenter().present(make_hub_fault());
    }
    SECTION("the same fault again") {
        presenter().present(make_afc_jam());
    }
    process_lvgl(1500);

    REQUIRE(fault_dialog() != nullptr);
    CHECK(helix::nav::is_on_top(fault_dialog()));
    CHECK(presenter().is_visible());

    // The old tree's stack entry is gone with it: Back leaves the panel, then the
    // cover, then nothing of either.
    lv_obj_t* shown_root = fault_dialog();
    helix::nav::go_back();
    process_lvgl(400);
    CHECK_FALSE(helix::nav::is_in_stack(shown_root));
    CHECK(helix::nav::is_on_top(cover));
    helix::nav::go_back();
    process_lvgl(400);
    CHECK_FALSE(helix::nav::is_in_stack(cover));
    CHECK_FALSE(helix::nav::is_in_stack(panel_root));
    presenter().dismiss();
    process_lvgl(20);
}

// The fault opens by itself: the calibration under it goes on, and only the user
// leaving from the fault panel aborts it.
TEST_CASE_METHOD(RecoveryPreheatFixture, "A fault over a running calibration leaves it running",
                 "[error-center][recovery-presenter][zoffset][pid][2448]") {
    auto& nav = NavigationManager::instance();
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    panels[static_cast<int>(helix::PanelId::Home)] = lv_obj_create(lv_screen_active());
    nav.set_panels(panels.data());
    ZOffsetCalibrationPanel zoffset;
    PIDCalibrationPanel pid;
    const auto check = [&](auto& cal, auto running, const char* abort) {
        lv_obj_t* root = lv_obj_create(lv_screen_active());
        nav.register_overlay_instance(root, &cal);
        helix::nav::push_overlay(root);
        process_lvgl(400);
        running(cal);
        const auto step = cal.get_state();
        mock_client_.clear_gcode_script_history();

        presenter().present(make_afc_jam());
        process_lvgl(400);
        REQUIRE(helix::nav::is_on_top(fault_dialog()));
        CHECK(mock_client_.gcode_script_history().empty());
        helix::nav::go_back();
        process_lvgl(400);
        REQUIRE(helix::nav::is_on_top(root));
        CHECK(cal.get_state() == step);
        CHECK(mock_client_.gcode_script_history().empty());

        presenter().dismiss();
        presenter().present(make_afc_jam());
        process_lvgl(400);
        REQUIRE(helix::nav::is_on_top(fault_dialog()));
        nav.request_panel(helix::PanelId::Home, NavigationManager::SwitchDispatch::Inline);
        process_lvgl(400);
        CHECK(gcode_count(mock_client_, abort) == 1);
        CHECK(cal.get_state() != step);
        presenter().dismiss();
        nav.unregister_overlay_instance(root);
    };

    SECTION("a Z-offset adjustment") {
        zoffset.init_subjects();
        zoffset.set_api(&api_);
        check(
            zoffset,
            [](ZOffsetCalibrationPanel& p) {
                ZOffsetCalibrationTestAccess::force_state(
                    p, ZOffsetCalibrationPanel::State::ADJUSTING);
            },
            "ABORT");
    }
    SECTION("a heater calibration") {
        pid.init_subjects();
        pid.set_api(&api_);
        check(
            pid,
            [](PIDCalibrationPanel& p) {
                helix::ui::PIDCalibrationPanelTestAccess::start_clicked(p);
                helix::ui::UpdateQueue::instance().drain();
                REQUIRE(p.get_state() == PIDCalibrationPanel::State::CALIBRATING);
            },
            "TURN_OFF_HEATERS");
    }
}

// Capture turns the touch mapping off, and the fault's buttons need it.
TEST_CASE_METHOD(RecoveryPreheatFixture, "A fault over a touch calibration ends its session",
                 "[error-center][recovery-presenter][touch-calibration][2448]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    panels[static_cast<int>(helix::PanelId::Home)] = lv_obj_create(lv_screen_active());
    NavigationManager::instance().set_panels(panels.data());
    auto& touch = helix::ui::get_touch_calibration_overlay();
    REQUIRE(touch.show(lv_screen_active(), nullptr));
    process_lvgl(400);
    REQUIRE(helix::nav::is_on_top(touch.get_root()));

    presenter().present(make_afc_jam());
    process_lvgl(400);
    CHECK_FALSE(helix::nav::is_in_stack(touch.get_root()));
    CHECK(helix::nav::is_on_top(fault_dialog()));
    presenter().dismiss();
    process_lvgl(400);
}

TEST_CASE_METHOD(RecoveryPreheatFixture, "A tap never sends a fault's G-code into a running job",
                 "[error-center][recovery-presenter][2448]") {
    set_nozzle_c(300);
    auto fault = make_afc_jam();
    helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::PAUSED);
    ScopeExit idle(
        [] { helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::STANDBY); });
    presenter().present(fault);
    process_lvgl(20);
    REQUIRE(presenter().is_visible());

    // The print resumed with the panel still open.
    helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::PRINTING);
    TA::tap(presenter(), "TOOL_UNLOAD");
    process_lvgl(20);
    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 0);

    // Paused again, the same tap is sent.
    helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::PAUSED);
    presenter().present(fault);
    TA::tap(presenter(), "TOOL_UNLOAD");
    process_lvgl(20);
    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 1);

    // Tapped while paused with a cold nozzle, resumed before it is hot: the wait ends unsent.
    set_nozzle_c(25);
    presenter().present(fault);
    TA::tap(presenter(), "TOOL_UNLOAD");
    REQUIRE(TA::preheating(presenter()));
    helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::PRINTING);
    set_nozzle_c(300);
    process_lvgl(1500);
    CHECK_FALSE(TA::preheating(presenter()));
    CHECK(gcode_count(mock_client_, "TOOL_UNLOAD") == 1);
}

TEST_CASE_METHOD(RecoveryPreheatFixture, "A fault button with confirm_message asks before it sends",
                 "[error-center][recovery-presenter][1838]") {
    presenter().present(make_seat_fault());
    process_lvgl(20);

    // make_seat_fault(): Tool is seated (primary), Remove tool (danger, confirms).
    CHECK(painted(fault_button("btn_secondary"), StyleRole::ButtonDanger));
    press("btn_secondary");
    process_lvgl(20);
    CHECK(gcode_count(mock_client_, "MANUAL_TOOL_REMOVE") == 0);
    CHECK_THAT(helix::test::top_modal_text(), Catch::Matchers::ContainsSubstring("Hold it"));

    helix::test::answer_top_modal("btn_primary");
    process_lvgl(20);
    CHECK(gcode_count(mock_client_, "MANUAL_TOOL_REMOVE") == 1);
}

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "A Klipper action:prompt macro keeps the prompt renderer and wakes the display",
                 "[error-center][recovery-presenter][action_prompt][1838][2037]") {
    int wakes = 0;
    helix::set_display_wake_handler([&wakes] { ++wakes; });
    helix::GcodeResponseRouting routing;
    routing.attach(&mock_client_, &api_);
    helix::ActionPromptManager* prompts = routing.action_prompt_manager();
    REQUIRE(prompts != nullptr);

    prompts->process_line("// action:prompt_begin Load filament");
    prompts->process_line("// action:prompt_text Pick a lane");
    prompts->process_line("// action:prompt_button Lane 1|LOAD LANE=1|primary");
    CHECK(wakes == 0);
    prompts->process_line("// action:prompt_show");
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);

    CHECK(wakes == 1);
    CHECK(ModalStack::instance().dialog_for_component("action_prompt_modal") != nullptr);
    CHECK(fault_dialog() == nullptr);

    helix::set_display_wake_handler(nullptr);
    routing.detach_handlers(&mock_client_);
    routing.release_routers();
    helix::ActionPromptManager::set_instance(nullptr);
    process_lvgl(20);
}

namespace {

/// A paused ZMOD printer behind the app's real response routing: each line
/// reaches the prompt manager and the error router the way a console line does.
class ZmodConsoleFixture : public RecoveryPreheatFixture {
  public:
    ZmodConsoleFixture() {
        nlohmann::json objects = {"zmod_color", "zmod_afc", "extruder"};
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        get_printer_state().set_hardware(hw);
        get_printer_state().update_from_status(
            nlohmann::json{{"pause_resume", {{"is_paused", true}}}});
        routing_.attach(&mock_client_, &api_);
    }

    ~ZmodConsoleFixture() override {
        routing_.detach_handlers(&mock_client_);
        routing_.release_routers();
        helix::ActionPromptManager::set_instance(nullptr);
        get_printer_state().update_from_status(
            nlohmann::json{{"pause_resume", {{"is_paused", false}}}});
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
        process_lvgl(20);
    }

    void feed(const std::vector<std::string>& lines) {
        for (const auto& line : lines) {
            mock_client_.dispatch_gcode_response(line);
        }
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    static bool prompt_on_screen() {
        return ModalStack::instance().dialog_for_component("action_prompt_modal") != nullptr;
    }

    helix::GcodeResponseRouting routing_;
};

/// ZMOD's RESUME refusal (base_client.cfg): the `!!` line, then its own dialog
/// repeating it with a lone Ok.
std::vector<std::string> zmod_resume_refusal(const std::string& reason) {
    return {"!! Resumption interrupted !!! " + reason,
            "// action:prompt_begin Resumption interrupted !!!", "// action:prompt_text " + reason,
            "// action:prompt_footer_button Ok|RESPOND TYPE=command MSG=action:prompt_end|info",
            "// action:prompt_show"};
}

/// ZMOD's Creator 5 runout dialog for head @p t (_SENSOR_RUNOUT_HANDLER).
std::vector<std::string> zmod_head_runout_prompt(int t) {
    const std::string head = "T" + std::to_string(t);
    return {"// action:prompt_end",
            "// action:prompt_begin " + head + " runout",
            "// action:prompt_text " + head + " runout",
            "// action:prompt_text To load manually without pausing, press 'Manual'",
            "// action:prompt_footer_button OK|RESPOND TYPE=command MSG=action:prompt_end|primary",
            "// action:prompt_footer_button Manual|_SENSOR_NOT_PAUSE|secondary",
            "// action:prompt_show"};
}

} // namespace

TEST_CASE_METHOD(ZmodConsoleFixture, "A ZMOD resume refusal shows one dialog, not two",
                 "[recovery-presenter][action_prompt][2155]") {
    const std::string reason = GENERATE(
        std::string("\"extruder\" is not hot enough (2), please heat it up and press RESUME again"),
        std::string("\"e0_sensor\" has detected that the filament has run out, please load it "
                    "and press RESUME"));
    CAPTURE(reason);

    feed(zmod_resume_refusal(reason));

    CHECK(fault_dialog() != nullptr);
    CHECK_FALSE(prompt_on_screen());
    CHECK_FALSE(helix::ActionPromptManager::is_showing());
}

TEST_CASE_METHOD(ZmodConsoleFixture, "A ZMOD head runout pause closes that head's runout dialog",
                 "[recovery-presenter][action_prompt][2155]") {
    feed(zmod_head_runout_prompt(1));
    REQUIRE(prompt_on_screen());

    SECTION("the pause for that head") {
        feed({"!! Filament runout detected T1"});
        CHECK(fault_dialog() != nullptr);
        CHECK_FALSE(prompt_on_screen());
        CHECK_FALSE(helix::ActionPromptManager::is_showing());
    }
    SECTION("a pause for another head leaves it up") {
        feed({"!! Filament runout detected T2"});
        CHECK(fault_dialog() != nullptr);
        CHECK(helix::ActionPromptManager::current_prompt_name() == "T1 runout");
    }
}

TEST_CASE_METHOD(RecoveryPreheatFixture, "A lane flow starts on the lane its action names",
                 "[error-center][recovery-presenter][2137]") {
    int started_on = -2;
    helix::ui::register_guided_device_flow(
        helix::kLoadLaneFlowId, {nullptr, nullptr, [&started_on](int lane) { started_on = lane; }});
    helix::ErrorEvent fault = make_afc_jam();
    helix::RecoveryAction load{"Load", "", "[test]", "primary"};
    load.guided_flow = helix::kLoadLaneFlowId;
    load.lane = 2;
    fault.recovery_actions = {load};
    presenter().present(fault);
    process_lvgl(20);
    press("btn_primary");
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(started_on == 2);
    CHECK(mock_client_.gcode_script_history().empty());
    helix::ui::register_recovery_flows();
}

namespace {

/// A filament system that records the lanes it is asked to load and unload.
class LaneRecordingBackend : public helix::AmsBackendMock {
  public:
    LaneRecordingBackend() : helix::AmsBackendMock(4) {}
    helix::AmsError load_filament(int slot_index) override {
        loads.push_back(slot_index);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError change_tool(int tool) override {
        loads.push_back(tool);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError unload_filament(int slot_index) override {
        unloads.push_back(slot_index);
        return helix::AmsErrorHelper::success();
    }
    std::vector<int> loads;
    std::vector<int> unloads;
};

} // namespace

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "The clog alert's Cold Pull opens the cold pull flow, which keeps its refusals",
                 "[error-center][recovery-presenter][cold_pull]") {
    auto& st = get_printer_state();
    st.set_printer_connection_state(2, "Connected");
    st.temperature_state().init_extruders({"extruder"});
    helix_test::ScopedSharedResource<helix::ui::ColdPullRunner> runner(
        std::make_shared<helix::ui::ColdPullRunner>(st));
    runner.get().init_subjects();
    struct FlowRegistration {
        FlowRegistration() {
            helix::ui::register_cold_pull_flow();
        }
        ~FlowRegistration() {
            helix::ui::unregister_guided_device_flow(helix::kColdPullFlowId);
            NavigationManager::instance().go_back();
            helix::ui::UpdateQueue::instance().drain_until_empty();
            helix::ui::destroy_static_panels();
        }
    } registration;

    auto clog = helix::error_classify::classify(
        R"(!! {"code":"key845","msg":"Nozzle clog","values":[]})", {});
    REQUIRE(clog.has_value());
    auto refusal = [] {
        return static_cast<helix::ui::ColdPullRefusal>(
            lv_subject_get_int(lv_xml_get_subject(nullptr, "cold_pull_refusal")));
    };
    // A value no section expects, so a tap that never reached Setup shows.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "cold_pull_refusal"),
                       static_cast<int>(helix::ui::ColdPullRefusal::Running));
    auto tap = [&](const char* button) {
        presenter().present(*clog);
        process_lvgl(20);
        using Catch::Matchers::StartsWith;
        CHECK_THAT(helix::test::subtree_text(fault_button("btn_primary")), StartsWith("Cold Pull"));
        CHECK_THAT(helix::test::subtree_text(fault_button("btn_secondary")), StartsWith("OK"));
        press(button);
        process_lvgl(20);
        CHECK_FALSE(presenter().is_visible());
    };

    SECTION("idle: the flow opens at Setup ready to start, and the tap sends nothing") {
        tap("btn_primary");
        CHECK(helix::ui::get_cold_pull_overlay().is_visible());
        CHECK(refusal() == helix::ui::ColdPullRefusal::Ok);
        CHECK(mock_client_.gcode_script_history().empty());
    }
    SECTION("a paused print: Setup shows the refusal and Start heats nothing") {
        helix::test::set_wire_state(st, helix::PrintJobState::PAUSED);
        tap("btn_primary");
        CHECK(refusal() == helix::ui::ColdPullRefusal::JobHoldsMachine);
        CHECK(runner.get().start_from_setup() == helix::ui::ColdPullRefusal::JobHoldsMachine);
        process_lvgl(20);
        CHECK(mock_client_.gcode_script_history().empty());
        helix::test::set_wire_state(st, helix::PrintJobState::STANDBY);
    }
    SECTION("OK, or a flow nobody registered: the alert closes, answered, opening nothing") {
        const bool ok = GENERATE(true, false);
        if (!ok) {
            helix::ui::unregister_guided_device_flow(helix::kColdPullFlowId);
        }
        tap(ok ? "btn_secondary" : "btn_primary");
        CHECK_FALSE(helix::ui::get_cold_pull_overlay().is_visible());
        CHECK(refusal() == helix::ui::ColdPullRefusal::Running);
        CHECK(mock_client_.gcode_script_history().empty());
        CHECK(TA::handled_detail(presenter()) == clog->detail);
    }
}

namespace {

/// A filament system whose unit has stopped answering, with a fault that now
/// offers only Resume.
class UnlinkedBackend : public helix::AmsBackendMock, public helix::IUnitLink {
  public:
    UnlinkedBackend() : helix::AmsBackendMock(4) {}
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IUnitLink>()) {
            return static_cast<helix::IUnitLink*>(this);
        }
        return helix::AmsBackendMock::capability(tag);
    }
    [[nodiscard]] helix::AmsError link_refusal() const override {
        return helix::AmsErrorHelper::unit_offline("test unit offline");
    }
    std::optional<helix::ErrorEvent> current_error() const override {
        helix::ErrorEvent e;
        e.source = helix::ErrorSource::IFS;
        e.recovery_actions = {{"Resume", "RESUME", "ifs::resume", ""}};
        return e;
    }
};

} // namespace

TEST_CASE_METHOD(RecoveryPreheatFixture,
                 "RecoveryModalPresenter sends nothing a dropped unit link has withdrawn",
                 "[error-center][recovery-presenter][2240]") {
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::IFS;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.detail = "Load filament to the toolhead, then tap Resume.";
    e.recovery_actions = {{"Resume", "RESUME", "ifs::resume", ""},
                          {"Recover", "IFS_UNLOCK", "ifs::unlock", ""}};
    presenter().present(e);
    REQUIRE(presenter().is_visible());

    // The dialog was built while the unit answered; then its link dropped.
    helix::AmsState::instance().set_backend(std::make_unique<UnlinkedBackend>());
    TA::tap(presenter(), "IFS_UNLOCK");
    helix::ui::UpdateQueue::instance().drain();

    CHECK(gcode_count(mock_client_, "IFS_UNLOCK") == 0);
    helix::AmsState::instance().set_backend(nullptr);
}
