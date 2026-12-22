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
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "system/usage_actions.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::FirstLayerCoachOverlay;
using nlohmann::json;

namespace {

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
    /// A strip marker arrives, and nothing else yet.
    void marker(int n) {
        overlay.on_gcode_line_for_test("echo: helix_coach:strip=" + std::to_string(n) + "/6");
        helix::ui::UpdateQueue::instance().drain();
    }
    /// The strip starts extruding.
    void starts(int n) {
        overlay.on_gcode_line_for_test("echo: helix_coach:print=" + std::to_string(n) + "/6");
        helix::ui::UpdateQueue::instance().drain();
    }
    /// A strip marker arrives, the printer's report of what it was sent
    /// follows, and the strip starts.
    void strip(int n) {
        marker(n);
        report_offset(overlay.session_for_test().asked_microns() / 1000.0);
        starts(n);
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
    CHECK(shown("flc_error").empty());
    CHECK(shown("flc_offset_text") == "-0.120mm");
    // The missing-module refusal names the line to add.
    CHECK(
        FirstLayerCoachOverlay::refusal_text(helix::coach::Refusal::NoRespond).find("[respond]") !=
        std::string::npos);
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
    CHECK(shown("flc_next_text").find("0.05 lower") != std::string::npos);
    strip(3);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=-0.050", 0) == 0);
    CHECK(shown_int("flc_strip_state_2") == FirstLayerCoachOverlay::Printing);

    overlay.back_off_for_test(false);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=0.050", 0) == 0);
    CHECK(shown_int("flc_held") == 1);
    const std::string after_back_off = client.last_send_script();
    strip(4);
    CHECK(client.last_send_script() == after_back_off);

    // The print ends: the start goes back on, and the walk opens on strip 1.
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=0.050", 0) == 0);
    CHECK(overlay.judged_for_test() == 0);
    CHECK(shown_int("flc_strip_state_2") == FirstLayerCoachOverlay::BackedOff);
    CHECK(shown_int("flc_strip_state_3") == FirstLayerCoachOverlay::Held);

    overlay.judge_step_for_test(1);
    overlay.judge_step_for_test(1);
    CHECK(shown_int("flc_judge_candidate") == 0); // the backed-off strip
    overlay.pick_for_test();
    CHECK(overlay.stage() == FirstLayerCoachOverlay::JUDGE);

    overlay.judge_step_for_test(-1);
    CHECK(shown_int("flc_judge_candidate") == 1);
    overlay.pick_for_test();
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::RESULT);
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=-0.050", 0) == 0);
    CHECK(shown("flc_result_offset") == "-0.050mm");
    // A coarse pass with an inner strip picked offers the fine pass.
    CHECK(shown_int("flc_can_refine") == 1);
}

TEST_CASE_METHOD(CoachFixture, "a coach run judged to a result counts as a shown result once",
                 "[first_layer_coach][flc_overlay][feature_actions]") {
    using helix::usage::Action;
    const uint32_t before = helix::usage::pending(Action::CoachResultShown);
    report_offset(0.0);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    printing();
    for (int n = 1; n <= 6; ++n) {
        strip(n);
    }
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
    CHECK(helix::usage::pending(Action::CoachResultShown) == before);

    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    overlay.pick_for_test();
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::RESULT);
    CHECK(helix::usage::pending(Action::CoachResultShown) == before + 1);
    CHECK(history.entry("first_layer_coach") != nullptr);
    history.clear();
}

TEST_CASE_METHOD(CoachFixture, "leaving the coach mid-print holds the start height",
                 "[first_layer_coach][flc_overlay]") {
    report_offset(0.0);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    printing();
    strip(1);
    strip(2);
    strip(3);
    REQUIRE(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=-0.050", 0) == 0);
    overlay.left_for_test();
    CHECK(client.last_send_script().rfind("SET_GCODE_OFFSET Z_ADJUST=0.100", 0) == 0);
    const std::string held = client.last_send_script();
    strip(4);
    CHECK(client.last_send_script() == held);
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

TEST_CASE_METHOD(ShownCoachFixture,
                 "Back from the judging discards when the coach was already on top",
                 "[first_layer_coach][flc_overlay]") {
    REQUIRE(overlay.show(lv_screen_active()));
    settle();
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    status(
        {{"print_stats", {{"state", "printing"}, {"filename", helix::coach::upload_filename()}}}});
    overlay.on_gcode_line_for_test("echo: helix_coach:strip=1/6");
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
    // No Print Status ever buried the coach: each raise found it on top.
    REQUIRE(helix::nav::is_on_top(overlay.get_root()));

    NavigationManager::instance().go_back();
    settle();
    CHECK(overlay.stage() == FirstLayerCoachOverlay::SETUP);
}

TEST_CASE_METHOD(CoachFixture,
                 "the coach hears only what the printer reports, not the step it expects",
                 "[first_layer_coach][flc_overlay]") {
    report_offset(0.0);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    printing();
    strip(1);
    marker(2); // sends -0.050; the printer's report of it is still on its way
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
    SECTION("a send the printer never reports is not recorded as printed") {
        starts(2);
        status({{"print_stats", {{"state", "complete"}}}});
        REQUIRE(overlay.stage() == FirstLayerCoachOverlay::JUDGE);
        CHECK(overlay.session_for_test().strips()[1].printed_microns == 0);
    }
}

TEST_CASE_METHOD(CoachFixture,
                 "the map lights a strip when it starts, not when its offset goes out",
                 "[first_layer_coach][flc_overlay]") {
    report_offset(0.0);
    overlay.start_run_for_test(helix::coach::pass_for(helix::coach::Answer::TooHigh, 0.2f), 0);
    printing();
    strip(1);
    strip(2);
    marker(3); // strip 2 has ended; strip 3 is still to start
    report_offset(-0.100);
    CHECK(shown_int("flc_strip_state_1") == FirstLayerCoachOverlay::Printing);
    CHECK(shown_int("flc_strip_state_2") == FirstLayerCoachOverlay::Planned);
    starts(3);
    CHECK(shown_int("flc_strip_state_1") == FirstLayerCoachOverlay::Printed);
    CHECK(shown_int("flc_strip_state_2") == FirstLayerCoachOverlay::Printing);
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
    settle();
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
    marker(3); // asks for -0.100; the printer still reports -0.050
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
}

TEST_CASE_METHOD(
    ShownCoachFixture,
    "the coach's strip map shows one row per strip and the judging shows three samples",
    "[first_layer_coach][flc_overlay]") {
    REQUIRE(overlay.show(lv_screen_active()));
    settle();
    // A five-strip pass, as a printer whose Z axis clamps the sixth makes.
    helix::coach::Pass five{50, {0, -50, -100, -150, -200}};
    overlay.start_run_for_test(five, 0);
    status(
        {{"print_stats", {{"state", "printing"}, {"filename", helix::coach::upload_filename()}}}});
    lv_obj_t* root = overlay.get_root();
    lv_obj_t* map = lv_obj_find_by_name(root, "flc_run_map");
    REQUIRE(map != nullptr);
    lv_obj_t* fifth = lv_obj_find_by_name(map, "flc_strip_4");
    lv_obj_t* sixth = lv_obj_find_by_name(map, "flc_strip_5");
    REQUIRE(fifth != nullptr);
    REQUIRE(sixth != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(fifth));
    CHECK(lv_obj_is_hidden(sixth));

    lv_obj_t* samples = lv_obj_find_by_name(root, "flc_samples");
    REQUIRE(samples != nullptr);
    CHECK(lv_obj_get_child_count(samples) == 3);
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
        const std::string of = std::to_string(n) + "/6";
        overlay.on_gcode_line_for_test("echo: helix_coach:strip=" + of);
        const double mm = overlay.session_for_test().asked_microns() / 1000.0;
        status({{"gcode_move", {{"homing_origin", {0.0, 0.0, mm, 0.0}}}}});
        overlay.on_gcode_line_for_test("echo: helix_coach:print=" + of);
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
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "flc_judge_title"))) ==
          "Strip 4 of 6");

    // Once a strip is picked the map only shows the result.
    overlay.pick_for_test();
    REQUIRE(overlay.stage() == FirstLayerCoachOverlay::RESULT);
    CHECK_FALSE(lv_obj_is_clickable(row));
    overlay.judge_strip_for_test(0);
    CHECK(overlay.judged_for_test() == 3);
}
