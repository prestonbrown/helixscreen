// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_overlay_first_layer_coach.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tune_change_log.h"
#include "z_offset_utils.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::FirstLayerCoachOverlay;
using nlohmann::json;

namespace {

void marker_line(FirstLayerCoachOverlay& overlay, const char* kind, int n) {
    overlay.on_gcode_line_for_test(std::string("echo: helix_coach:") + kind + "=" +
                                   std::to_string(n) + "/6");
    helix::ui::UpdateQueue::instance().drain();
}

struct CoachFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPI api;
    FirstLayerCoachOverlay overlay;
    KlippyState klippy_before_ = KlippyState::SHUTDOWN;

    CoachFixture() : api(client, get_printer_state()) {
        auto& state = get_printer_state();
        state.init_subjects(false);
        klippy_before_ = static_cast<KlippyState>(
            lv_subject_get_int(state.network_state().get_klippy_state_subject()));
        state.set_klippy_state_sync(KlippyState::READY);
        state.temperature_state().init_extruders({"extruder"});
        client.connect("ws://mock/websocket", []() {}, []() {});
        overlay.init_subjects();
        overlay.set_api(&api);
        overlay.set_raise_on_start_for_test(false);
    }
    ~CoachFixture() override {
        overlay.cleanup();
        status({{"print_stats", {{"state", "standby"}, {"filename", ""}}}});
        client.stop_temperature_simulation();
        client.disconnect();
        get_printer_state().set_klippy_state_sync(klippy_before_);
    }

    void status(const json& s) {
        get_printer_state().update_from_status(s);
        helix::ui::UpdateQueue::instance().drain();
    }
    void report_offset(double mm) {
        status({{"gcode_move", {{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
    }
    void printing() {
        status({{"print_stats",
                 {{"state", "printing"}, {"filename", helix::coach::upload_filename()}}}});
    }
    /// A strip marker arrives, the printer's report of what it was sent
    /// follows, and the strip starts.
    void strip(int n) {
        marker_line(overlay, "strip", n);
        report_offset(overlay.session_for_test().asked_microns() / 1000.0);
        marker_line(overlay, "print", n);
    }
    static std::string shown(const char* name) {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
    }
    static int shown_int(const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    }
};

} // namespace

TEST_CASE_METHOD(CoachFixture, "the coach refuses to start until the printer reports its Z offset",
                 "[first_layer_coach][flc_overlay]") {
    REQUIRE_FALSE(get_printer_state().motion_state().z_offset_reported());
    overlay.refresh_setup_for_test();
    CHECK(shown_int("flc_can_start") == 0);
    CHECK(shown("flc_error") ==
          FirstLayerCoachOverlay::refusal_text(helix::coach::Refusal::OffsetUnknown));

    report_offset(-0.12);
    status({{"toolhead",
             {{"axis_minimum", {0.0, 0.0, -2.0, 0.0}},
              {"axis_maximum", {220.0, 220.0, 250.0, 0.0}}}}});
    overlay.refresh_setup_for_test();
    CHECK(shown_int("flc_can_start") == 1);

    // This firmware would keep the last strip's step for the mounted head.
    helix::PrinterDiscovery c5;
    c5.parse_objects(json::array({"gcode_move", "zmod_color", "gcode_button extruder_grab1",
                                  "gcode_macro SAVE_ZMOD_DATA", "gcode_macro _TEST_POINT"}));
    get_printer_state().set_hardware(c5);
    overlay.refresh_setup_for_test();
    get_printer_state().set_hardware(helix::PrinterDiscovery{});
    CHECK(shown_int("flc_can_start") == 0);
}

TEST_CASE_METHOD(CoachFixture,
                 "a coach run steps the offset per strip, backs off at once, and is judged",
                 "[first_layer_coach][flc_overlay]") {
    report_offset(0.0);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    printing();
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::RUNNING);

    strip(1); // the first strip prints at the start: nothing to send
    strip(2);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=-0.050", 0) == 0);
    marker_line(overlay, "strip", 3); // strip 2 has ended; strip 3 is still to start
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=-0.050", 0) == 0);
    report_offset(-0.100);
    CHECK(shown_int("flc_strip_state_1") == FirstLayerCoachOverlay::Printing);
    CHECK(shown_int("flc_strip_state_2") == FirstLayerCoachOverlay::Planned);
    marker_line(overlay, "print", 3);
    CHECK(shown_int("flc_strip_state_1") == FirstLayerCoachOverlay::Printed);
    CHECK(shown_int("flc_strip_state_2") == FirstLayerCoachOverlay::Printing);

    overlay.back_off_for_test(false);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=0.050", 0) == 0);
    CHECK(shown_int("flc_held") == 1);
    const std::string after_back_off = client.last_send_script();
    strip(4);
    CHECK(client.last_send_script() == after_back_off);
    overlay.left_for_test(); // strip 4 is not rejected for that
    CHECK_FALSE(overlay.session_for_test().strips()[3].backed_off);

    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z=0.000", 0) == 0);
    CHECK(overlay.judged_for_test() == 0);
    CHECK(shown_int("flc_strip_state_2") == FirstLayerCoachOverlay::BackedOff);
    CHECK(shown_int("flc_strip_state_3") == FirstLayerCoachOverlay::Held);

    overlay.judge_step_for_test(1);
    overlay.judge_step_for_test(1);
    CHECK(shown_int("flc_judge_candidate") == 0); // the backed-off strip
    overlay.pick_for_test();
    CHECK(overlay.stage() == FirstLayerCoachOverlay::JUDGE);

    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    overlay.judge_step_for_test(-1);
    CHECK(shown_int("flc_judge_candidate") == 1);
    // Never into someone else's print.
    status({{"print_stats", {{"state", "printing"}, {"filename", "other.gcode"}}}});
    overlay.pick_for_test();
    CHECK(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
    status({{"print_stats", {{"state", "complete"}}}});
    overlay.pick_for_test();
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::RESULT);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z=-0.050", 0) == 0);
    CHECK(shown("flc_result_offset") == "-0.050mm");
    // A coarse pass with an inner strip picked offers the fine pass.
    CHECK(shown_int("flc_can_refine") == 1);
    CHECK(history.entry("first_layer_coach") != nullptr);
    history.clear();
}

TEST_CASE_METHOD(CoachFixture, "a coach run leaves only the picked change to save",
                 "[first_layer_coach][flc_overlay]") {
    // {offset the start macro sets, strip picked (-1: canceled), left to save}
    const auto [start_mm, picked, unsaved] = GENERATE(table<double, int, int>(
        {{0.02, 1, -30}, {0.02, 0, 20}, {0.02, -1, 20}, {0.05, 1, -50}, {0.05, -1, 0}}));
    auto& state = get_printer_state();
    state.set_printer_type_sync("Snapmaker U1"); // a save folds the pending adjustment
    report_offset(0.02);
    helix::zoffset::settle_adjustment(state, 20);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 20);
    printing();
    helix::zoffset::settle_adjustment(state, 0); // a print start drops it on this printer
    report_offset(start_mm);
    for (int n = 1; n <= 6; ++n) {
        strip(n);
    }
    report_offset(picked < 0 ? -0.23 : 0.02); // a canceled file never puts its start back
    status({{"print_stats", {{"state", picked < 0 ? "cancelled" : "complete"}}}});
    if (picked >= 0) {
        overlay.judge_strip_for_test(picked);
        overlay.pick_for_test();
    }
    CHECK(helix::zoffset::folded_offset_microns() == unsaved);
    CHECK_FALSE(helix::tune::ChangeTracker::instance().log().z); // nothing for a Reset to undo
    helix::zoffset::settle_adjustment(state, 0);
    state.set_printer_type_sync("");
}

namespace {

/// The coach on a real navigation stack, raising itself as the app does.
struct ShownCoachFixture : LVGLUITestFixture {
    MoonrakerClientMock client;
    MoonrakerAPI api;
    FirstLayerCoachOverlay overlay;
    std::array<lv_obj_t*, kUiPanelCount> panels_{};

    ShownCoachFixture() : api(client, get_printer_state()) {
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
        auto& state = get_printer_state();
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        overlay.init_subjects();
        overlay.set_api(&api);
    }
    ~ShownCoachFixture() override {
        overlay.cleanup();
        status({{"print_stats", {{"state", "standby"}, {"filename", ""}}}});
        settle();
    }
    void status(const json& s) {
        get_printer_state().update_from_status(s);
        settle();
    }
    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }
};

} // namespace

TEST_CASE_METHOD(CoachFixture,
                 "the coach hears only what the printer reports, not the step it expects",
                 "[first_layer_coach][flc_overlay]") {
    report_offset(0.0);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    printing();
    strip(1);
    marker_line(overlay, "strip",
                2); // sends -0.050; the printer's report of it is still on its way
    REQUIRE(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=-0.050", 0) == 0);

    SECTION("a tap racing the report keeps the run's own record") {
        // Strip 1 still prints at 0: one step up from it, before any report.
        overlay.back_off_for_test(false);
        REQUIRE(overlay.session_for_test().asked_microns() == 50);
        report_offset(-0.050); // the first send's report, late
        CHECK(overlay.session_for_test().asked_microns() == 50);
        report_offset(0.050);
        CHECK(overlay.session_for_test().asked_microns() == 50);
    }
    SECTION("a return to the start the printer refused is made after the print") {
        report_offset(-0.050);
        overlay.back_off_for_test(true); // shown at once, never reported
        status({{"print_stats", {{"state", "cancelled"}}}});
        CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z=0.000", 0) == 0);
    }
    SECTION("a send the printer never reports is not recorded as printed") {
        marker_line(overlay, "print", 2);
        status({{"print_stats", {{"state", "complete"}}}});
        REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
        CHECK(overlay.session_for_test().strips()[1].printed_microns == 0);
    }
}

TEST_CASE_METHOD(ShownCoachFixture,
                 "a raise that runs out of retries is no longer a raise in progress",
                 "[first_layer_coach][flc_overlay]") {
    REQUIRE(overlay.show(lv_screen_active()));
    settle();
    // Something else on top, as Print Status is at a print's start.
    lv_obj_t* cover = lv_obj_create(lv_screen_active());
    NavigationManager::instance().register_overlay_instance(cover, nullptr);
    NavigationManager::instance().push_overlay(cover);
    settle();
    REQUIRE_FALSE(helix::nav::is_on_top(overlay.get_root()));

    REQUIRE(overlay.raise_to_top(1)); // taken off the stack, to be pushed again
    CHECK(overlay.raise_in_progress());
    REQUIRE(helix::nav::is_in_stack(overlay.get_root())); // the stack still holds it
    CHECK_FALSE(overlay.raise_to_top(0));                 // the last retry: give up
    CHECK_FALSE(overlay.raise_in_progress());
}

TEST_CASE_METHOD(
    CoachFixture,
    "the running screen shows the printer's offset and warns when a change goes unconfirmed",
    "[first_layer_coach][flc_overlay]") {
    report_offset(0.0);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    printing();
    strip(1);
    strip(2);
    marker_line(overlay, "strip", 3); // asks for -0.100; the printer still reports -0.050
    CHECK(shown("flc_now_offset") == "-0.050mm");

    overlay.check_confirmation_for_test(10000);
    CHECK(shown_int("flc_unconfirmed") == 0);
    overlay.check_confirmation_for_test(12900);
    CHECK(shown_int("flc_unconfirmed") == 0);
    overlay.check_confirmation_for_test(13000);
    CHECK(shown_int("flc_unconfirmed") == 1);

    report_offset(-0.100);
    CHECK(shown("flc_now_offset") == "-0.100mm");
    overlay.check_confirmation_for_test(13500);
    CHECK(shown_int("flc_unconfirmed") == 0);

    marker_line(overlay, "print", 3);
    overlay.left_for_test();
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=0.100", 0) == 0);
    const std::string left_at = client.last_send_script();
    strip(4);
    CHECK(client.last_send_script() == left_at);
    CHECK(shown_int("flc_can_lower") == 1);
    overlay.nudge_for_test(1);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=0.010", 0) == 0);
}

TEST_CASE_METHOD(ShownCoachFixture, "a tap on a strip in the judging map judges that strip",
                 "[first_layer_coach][flc_overlay]") {
    REQUIRE(overlay.show(lv_screen_active()));
    settle();
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    status(
        {{"print_stats", {{"state", "printing"}, {"filename", helix::coach::upload_filename()}}}});
    lv_obj_t* root = overlay.get_root();
    lv_obj_t* running =
        lv_obj_find_by_name(lv_obj_find_by_name(root, "flc_run_map"), "flc_strip_3");
    REQUIRE(running != nullptr);
    CHECK_FALSE(lv_obj_is_clickable(running));

    for (int n = 1; n <= 6; ++n) {
        marker_line(overlay, "strip", n);
        const double mm = overlay.session_for_test().asked_microns() / 1000.0;
        status({{"gcode_move", {{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
        marker_line(overlay, "print", n);
    }
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
    REQUIRE(overlay.judged_for_test() == 0);
    lv_obj_t* row = lv_obj_find_by_name(lv_obj_find_by_name(root, "flc_judge_map"), "flc_strip_3");
    REQUIRE(row != nullptr);
    CHECK(lv_obj_is_clickable(row));

    overlay.judge_strip_for_test(3);
    CHECK(overlay.judged_for_test() == 3);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "flc_strip_state_3")) ==
          FirstLayerCoachOverlay::Judged);

    // Once a strip is picked the map only shows the result.
    overlay.pick_for_test();
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::RESULT);
    CHECK_FALSE(lv_obj_is_clickable(row));
    overlay.judge_strip_for_test(0);
    CHECK(overlay.judged_for_test() == 3);
    // Back from a judging discards, with the coach already on top.
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    status(
        {{"print_stats", {{"state", "printing"}, {"filename", helix::coach::upload_filename()}}}});
    overlay.on_gcode_line_for_test("echo: helix_coach:strip=1/6");
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
    REQUIRE(helix::nav::is_on_top(overlay.get_root()));
    NavigationManager::instance().go_back();
    settle();
    CHECK(overlay.stage() == FirstLayerCoachOverlay::SETUP);
}
