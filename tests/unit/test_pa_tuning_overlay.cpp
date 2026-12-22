// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_overlay_pa_tuning.h"
#include "ui_print_tune_overlay.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "spool_tag_controller.h"
#include "spool_tag_service.h"
#include "spoolman_types.h"
#include "theme_manager.h"
#include "tool_state.h"
#include "tune_controller.h"
#include "xml_registration.h"

#include <chrono>
#include <thread>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::PaTuningOverlay;
using nlohmann::json;

namespace {

struct TunerFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPI api;
    PaTuningOverlay overlay;

    KlippyState klippy_before_ = KlippyState::SHUTDOWN;

    TunerFixture() : api(client, get_printer_state()) {
        auto& state = get_printer_state();
        state.init_subjects(false);
        klippy_before_ = static_cast<KlippyState>(
            lv_subject_get_int(state.network_state().get_klippy_state_subject()));
        state.set_klippy_state_sync(KlippyState::READY);
        state.temperature_state().init_extruders({"extruder"});
        client.connect("ws://mock/websocket", []() {}, []() {});
        overlay.init_subjects();
        overlay.set_api(&api);
        overlay.set_extruder_for_test("extruder");
        overlay.set_raise_on_start_for_test(false);
    }
    ~TunerFixture() override {
        overlay.cleanup();
        // This tuner dies with the test, often mid-run, but the Tuner button it
        // showed lives in the global Tune overlay: take it down with the tuner.
        if (auto* tune = helix::lazy_global_if_exists<PrintTuneOverlay>()) {
            tune->set_pa_session_active(false);
        }
        status({{"print_stats", {{"state", "standby"}, {"filename", ""}}}});
        client.stop_temperature_simulation();
        client.disconnect();
        get_printer_state().set_klippy_state_sync(klippy_before_);
    }

    void status(const json& s) {
        get_printer_state().update_from_status(s);
        helix::ui::UpdateQueue::instance().drain();
    }

    void start_session() {
        overlay.session_for_test().start(pa::TowerGeometry{}, pa::Ramp{0.0f, 0.09f, 10}, 0.04f);
        overlay.begin_observing_for_test();
    }

    void printing(int layer) {
        status({{"print_stats",
                 {{"state", "printing"},
                  {"filename", PaTuningOverlay::TEST_FILENAME},
                  {"info", {{"current_layer", layer}, {"total_layer", 156}}}}}});
    }

    /// The printer echoes K the way Klipper reports it.
    void report_k(double k) {
        status({{"extruder", {{"pressure_advance", k}}}});
    }
};

} // namespace

TEST_CASE_METHOD(TunerFixture, "the tuner ramps K on its own print and takes a nudge",
                 "[pa_tune][pa_tuner]") {
    // What the overlay's labels show, through the subjects they bind.
    const auto shown = [](const char* name) {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, name)));
    };
    start_session();
    printing(1);
    REQUIRE(overlay.session_for_test().state() == pa::TuningSession::State::Printing);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0000");
    report_k(0.0);

    printing(22);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0100");
    report_k(0.01);
    CHECK(shown("pa_tune_k_big") == "0.0100");
    CHECK(shown("pa_tune_mode_text").rfind("Ramp", 0) == 0);

    overlay.nudge_for_test(1); // default step 0.005
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0150");
    CHECK(overlay.session_for_test().mode() == pa::TuningSession::Mode::Manual);
    report_k(0.015);
    CHECK(shown("pa_tune_mode_text").rfind("Manual", 0) == 0);

    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    const auto bands = overlay.session_for_test().bands();
    REQUIRE(bands.size() == 2);
    CHECK(bands[1].value == Catch::Approx(0.015f));
    CHECK(shown("pa_tune_band_k_0") == "0.0000");

    overlay.select_band_for_test(0);
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();
    overlay.apply_pick_for_test();
    CHECK(overlay.stage() == PaTuningOverlay::RESULT);
    CHECK(history.entry("pa_tuning") != nullptr);
    history.clear();
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0000");
    CHECK(shown("pa_tune_result_k") == "0.0000");
    // A classic K can be written to the extruder's config section, and saved per material.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_can_save_config")) == 1);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_can_save_material")) == 1);
}

TEST_CASE_METHOD(TunerFixture, "a finished state from an earlier print does not end the run",
                 "[pa_tune][pa_tuner]") {
    status({{"print_stats", {{"state", "complete"}, {"filename", "benchy.gcode"}}}});
    start_session();
    CHECK(overlay.session_for_test().state() == pa::TuningSession::State::Starting);

    // Someone else's print starting is not ours either.
    status({{"print_stats", {{"state", "printing"}, {"filename", "benchy.gcode"}}}});
    CHECK(overlay.session_for_test().state() == pa::TuningSession::State::Starting);
}

TEST_CASE_METHOD(TunerFixture, "a pick after someone else's print started sends nothing",
                 "[pa_tune][pa_tuner]") {
    start_session();
    printing(1);
    report_k(0.0);
    printing(30);
    report_k(0.01);
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);

    // A different job takes the machine while the picker sits open.
    status({{"print_stats", {{"state", "printing"}, {"filename", "benchy.gcode"}}}});
    helix::tune::set_speed_percent(&api, 110);
    overlay.select_band_for_test(0);
    overlay.apply_pick_for_test();
    CHECK(client.last_send_script() == "M220 S110");
    CHECK(overlay.stage() == PaTuningOverlay::PICK);
}

TEST_CASE_METHOD(TunerFixture, "the Tune row's nudge during a run goes through the session",
                 "[pa_tune][pa_tuner]") {
    CHECK_FALSE(overlay.nudge_by(0.001f)); // no run yet: the caller sends itself
    start_session();
    printing(1);
    report_k(0.0);
    REQUIRE(overlay.nudge_by(0.001f));
    CHECK(overlay.session_for_test().mode() == pa::TuningSession::Mode::Manual);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0010");
    // The ramp no longer overwrites it at the next band.
    printing(22);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0010");
}

TEST_CASE_METHOD(TunerFixture, "with beta features off a result saves to the active spool",
                 "[pa_tune][pa_tuner][spoolman]") {
    struct BetaOff {
        bool prev = Config::get_instance()->is_beta_features_enabled();
        BetaOff() {
            Config::get_instance()->set<bool>("/beta_features", false);
        }
        ~BetaOff() {
            Config::get_instance()->set<bool>("/beta_features", prev);
        }
    } beta_off;
    client.set_mock_spoolman_enabled(true);
    auto& server = client.spoolman_mock();
    const int active = server.get_mock_active_spool_id();
    REQUIRE(active > 0);
    // Mock spools carry no filament id; Save to Spool writes to the filament.
    for (auto& spool : server.get_mock_spools()) {
        if (spool.id == active) {
            spool.filament_id = 7;
        }
    }

    start_session();
    printing(1);
    report_k(0.0);
    printing(22);
    report_k(0.01);
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    overlay.select_band_for_test(1);
    overlay.apply_pick_for_test();
    // Spoolman status, then the spool itself: one queued reply each.
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    INFO(lv_subject_get_string(lv_xml_get_subject(nullptr, "pa_tune_spoolman_text")));

    lv_subject_t* can_save = lv_xml_get_subject(nullptr, "pa_tune_can_save_spool");
    REQUIRE(can_save != nullptr);
    CHECK(lv_subject_get_int(can_save) == 1);

    const size_t patches = server.filament_updates.size();
    overlay.save_to_spool_for_test();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(server.filament_updates.size() == patches + 1);
    CHECK(server.filament_updates.back().data["extra"][kSpoolmanPaExtraKey] == "0.0100");
}

TEST_CASE_METHOD(TunerFixture, "a result names no save target while a tag reader sets PA",
                 "[pa_tune][pa_tuner][spool_tags]") {
    auto& tags = helix::spool_tags::controller();
    tags.attach([](const std::string&, const nlohmann::json&,
                   std::function<void(const nlohmann::json&)>,
                   std::function<void(const std::string&)>) {},
                nullptr);
    const bool owned = GENERATE(true, false);
    CAPTURE(owned);
    tags.update_from_status({{"lanetag_klipper", {{"contract", "1.0"}, {"pa_override", owned}}}});
    REQUIRE(tags.owns_pressure_advance() == owned);

    start_session();
    printing(1);
    report_k(0.0);
    printing(22);
    report_k(0.01);
    status({{"print_stats", {{"state", "complete"}}}});
    overlay.select_band_for_test(1);
    overlay.apply_pick_for_test();
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    const std::string line =
        lv_subject_get_string(lv_xml_get_subject(nullptr, "pa_tune_spoolman_text"));
    CHECK(line.empty() == owned);
    const std::string note =
        lv_subject_get_string(lv_xml_get_subject(nullptr, "pa_tune_result_note"));
    CHECK((note.find("to the spool") == std::string::npos) == owned);
    tags.detach();
}

TEST_CASE_METHOD(TunerFixture,
                 "under a nonlinear model the result is linear_advance: no spool save, no publish",
                 "[pa_tune][pa_tuner][pa_model]") {
    client.set_mock_spoolman_enabled(true);
    auto& server = client.spoolman_mock();
    const int active = server.get_mock_active_spool_id();
    REQUIRE(active > 0);
    for (auto& spool : server.get_mock_spools()) {
        if (spool.id == active) {
            spool.filament_id = 7;
        }
    }
    status({{"extruder", {{"pressure_advance_model", "tanh"}, {"linear_advance", 0.0}}}});
    REQUIRE(get_printer_state().temperature_state().extruder_pa_model("extruder").nonlinear());

    start_session();
    printing(1);
    status({{"extruder", {{"linear_advance", 0.0}}}});
    printing(22);
    status({{"extruder", {{"linear_advance", 0.01}}}});
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    overlay.select_band_for_test(1);
    overlay.apply_pick_for_test();
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    // A bare ADVANCE= would replace only linear_advance: nothing is sent.
    CHECK(client.last_send_script().find("ADVANCE=") == std::string::npos);

    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_can_save_spool")) == 0);
    // pressure_advance is not a key a nonlinear model reads.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_can_save_config")) == 0);
    // Stored per material it would print as MODEL=linear and drop the tuned offset.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_can_save_material")) == 0);
    CHECK(client.mock_db_get(pa::kMoonrakerNamespace, pa::kMoonrakerKey).is_null());
}

TEST_CASE_METHOD(TunerFixture,
                 "the setup offers the nonlinear model only where the firmware can select one",
                 "[pa_tune][pa_tuner][pa_model]") {
    const auto value = [](const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    };
    const auto summary = []() {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "pa_tune_summary")));
    };
    // Classic firmware: one K, nothing to choose.
    status({{"extruder", {{"pressure_advance", 0.04}}}});
    overlay.refresh_setup_for_test();
    CHECK(value("pa_tune_nl_available") == 0);
    CHECK(value("pa_tune_nl_mode") == 0);
    const std::string classic_summary = summary();

    // A selectable model on linear: offered, Linear K chosen.
    status({{"extruder", {{"pressure_advance_model", "linear"}, {"pressure_advance", 0.04}}}});
    overlay.refresh_setup_for_test();
    CHECK(value("pa_tune_nl_available") == 1);
    CHECK(value("pa_tune_nl_mode") == 0);
    overlay.choose_model_for_test(true);
    CHECK(value("pa_tune_nl_mode") == 1);
    overlay.choose_model_for_test(false);
    CHECK(value("pa_tune_nl_mode") == 0);

    // Already nonlinear: the setup follows the firmware, and the classic
    // tower's summary says it sweeps linear advance.
    status({{"extruder", {{"pressure_advance_model", "tanh"}, {"linear_advance", 0.02}}}});
    overlay.refresh_setup_for_test();
    CHECK(value("pa_tune_nl_available") == 1);
    CHECK(value("pa_tune_nl_mode") == 0); // the user's Linear K choice stands
    CHECK(summary() != classic_summary);
}

TEST_CASE("AMS lanes into one hotend are one head, and select no tool", "[pa_tune][pa_tuner]") {
    // Four lanes, one extruder: what a Happy Hare or AFC rig publishes.
    PhysicalHead lanes;
    lanes.extruder_name = "extruder";
    lanes.tool_indices = {0, 1, 2, 3};
    auto one = PaTuningOverlay::choose_head({lanes}, /*multi_extruder=*/false, 0, 2, "extruder");
    CHECK(one.tool == -1);
    CHECK(one.extruder == "extruder");

    // A changer with sparse numbering: the head's own tool is selected.
    PhysicalHead t0{std::string("extruder"), {0}};
    PhysicalHead t5{std::string("extruder5"), {5}};
    auto changer = PaTuningOverlay::choose_head({t0, t5}, true, 1, 0, "extruder");
    CHECK(changer.tool == 5);
    CHECK(changer.extruder == "extruder5");
    // Out-of-range picks clamp to a real head.
    CHECK(PaTuningOverlay::choose_head({t0, t5}, true, 9, 0, "extruder").tool == 5);
    CHECK(PaTuningOverlay::choose_head({}, true, 0, 0, "extruder1").extruder == "extruder1");
}

TEST_CASE_METHOD(TunerFixture,
                 "one status frame with the restore and the end marker keeps "
                 "the top band",
                 "[pa_tune][pa_tuner]") {
    start_session();
    printing(1);
    report_k(0.0);
    printing(156);
    report_k(0.09);
    // As Moonraker delivers it: both changes in a single notification.
    status({{"extruder", {{"pressure_advance", 0.04}}},
            {"print_stats", {{"info", {{"current_layer", 157}, {"total_layer", 156}}}}}});
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    CHECK(overlay.session_for_test().bands().back().value == Catch::Approx(0.09f));
}

TEST_CASE_METHOD(TunerFixture, "after the tower is done the Tune row sends on its own",
                 "[pa_tune][pa_tuner]") {
    start_session();
    printing(1);
    report_k(0.0);
    printing(157); // the end gcode's marker
    CHECK_FALSE(overlay.nudge_by(0.001f));
}

TEST_CASE("the tower refuses a tool whose head nothing can mount", "[pa_tune][pa_tuner]") {
    pa::TestPrintParams p;
    p.tool = 2;
    p.select_head_gcode.clear();
    CHECK_FALSE(PaTuningOverlay::head_mount_refusal(p).empty());

    p.select_head_gcode = "AFC_SELECT_TOOL TOOL=extruder2";
    CHECK(PaTuningOverlay::head_mount_refusal(p).empty());

    // No tool chosen: a single head needs no mount command.
    p.tool = -1;
    p.select_head_gcode.clear();
    CHECK(PaTuningOverlay::head_mount_refusal(p).empty());
}

TEST_CASE("the tower's pre-print routing is its own tool on its own head", "[pa_tune][pa_tuner]") {
    CHECK(PaTuningOverlay::tower_routing(2) == std::map<int, int>{{2, 2}});
    CHECK(PaTuningOverlay::tower_routing(-1) == std::map<int, int>{{0, 0}});
}

namespace {

/// The overlay over the API mock, which records deletes.
struct TunerMockApiFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api{client, get_printer_state()};
    PaTuningOverlay overlay;

    TunerMockApiFixture() {
        get_printer_state().init_subjects(false);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        get_printer_state().temperature_state().init_extruders({"extruder"});
        overlay.init_subjects();
        overlay.set_api(&api);
        overlay.set_extruder_for_test("extruder");
        overlay.set_raise_on_start_for_test(false);
    }
    ~TunerMockApiFixture() override {
        overlay.cleanup();
        status({{"print_stats", {{"state", "standby"}, {"filename", ""}}}});
    }
    void status(const json& s) {
        get_printer_state().update_from_status(s);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(TunerMockApiFixture, "the tower file is deleted when its print ends",
                 "[pa_tune][pa_tuner]") {
    overlay.session_for_test().start(pa::TowerGeometry{}, pa::Ramp{}, 0.04f);
    overlay.begin_observing_for_test();
    status({{"print_stats",
             {{"state", "printing"},
              {"filename", PaTuningOverlay::TEST_FILENAME},
              {"info", {{"current_layer", 3}, {"total_layer", 156}}}}}});
    CHECK(api.files_mock().deleted_files().empty());
    status({{"print_stats", {{"state", "cancelled"}}}});
    CHECK(api.files_mock().deleted_files() ==
          std::vector<std::string>{std::string("gcodes/") + PaTuningOverlay::TEST_FILENAME});
}

TEST_CASE_METHOD(TunerFixture, "the tower does not start while the nozzle may not be heated",
                 "[pa_tune][pa_tuner][indx][heat]") {
    helix::test::RegisteredBackend<helix::test::GcodeCaptureBackend<helix::AmsBackendIndx>> harness;
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"indx", "save_variables", "extruder",
                                  "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
                                  "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"}));
    harness->set_discovery(hw);
    harness->feed(json{{"save_variables", {{"variables", {{"active_tool", -1}}}}}});
    REQUIRE_FALSE(AmsState::instance().nozzle_heat_blocked_reason().empty());

    overlay.confirm_and_start_for_test();
    CHECK(overlay.error_for_test() == AmsState::instance().nozzle_heat_blocked_reason());
}

TEST_CASE_METHOD(TunerFixture, "the Tune row's Tuner button follows the run while Tune shows",
                 "[pa_tune][pa_tuner][tune_inline]") {
    // Print Status's inline Tune stays up for the whole print: the button
    // must come and go with the run, not with the view's activation.
    get_print_tune_overlay().prepare_inline(&api, get_printer_state(), lv_screen_active());
    lv_subject_t* active = lv_xml_get_subject(nullptr, "tune_pa_session_active");
    REQUIRE(active != nullptr);
    lv_subject_set_int(active, 0);

    start_session();
    printing(1);
    REQUIRE(overlay.session_active());
    CHECK(lv_subject_get_int(active) == 1);

    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    overlay.select_band_for_test(0);
    overlay.apply_pick_for_test();
    REQUIRE_FALSE(overlay.session_active());
    CHECK(lv_subject_get_int(active) == 0);
}

TEST_CASE_METHOD(TunerFixture, "no K is sent while the start macro is still heating",
                 "[pa_tune][pa_tuner][timeout]") {
    start_session();
    // Printing, but no layer yet: PRINT_START is still homing and heating, and a
    // SET_PRESSURE_ADVANCE sent now would queue behind its M190.
    printing(0);
    CHECK(client.last_send_script().find("SET_PRESSURE_ADVANCE") == std::string::npos);
    printing(1);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0000");
}

TEST_CASE_METHOD(TunerFixture, "ending the test puts the original K back before any pick",
                 "[pa_tune][pa_tuner][restore]") {
    start_session(); // the printer ran K 0.04 before the test
    printing(1);
    report_k(0.0);
    printing(22);
    report_k(0.01);
    // A cancel never reaches the tower's own restore line.
    status({{"print_stats", {{"state", "cancelled"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0400");
}

TEST_CASE_METHOD(TunerFixture, "a classic K tower is refused on a nonlinear extruder",
                 "[pa_tune][pa_tuner][pa_model]") {
    status({{"extruder", {{"pressure_advance_model", "tanh"}, {"linear_advance", 0.02}}}});
    REQUIRE(get_printer_state().temperature_state().extruder_pa_model("extruder").nonlinear());
    overlay.choose_model_for_test(false);

    overlay.confirm_and_start_for_test();
    CHECK_FALSE(overlay.error_for_test().empty());
    CHECK(overlay.stage() == PaTuningOverlay::SETUP);
    CHECK(client.last_send_script().find("ADVANCE=") == std::string::npos);
    // The setup now offers the Nonlinear tuner instead.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_nl_mode")) == 1);
}

TEST_CASE_METHOD(TunerFixture, "the display stays awake on the pick stage only",
                 "[pa_tune][pa_tuner][awake]") {
    start_session();
    printing(1);
    report_k(0.0);
    printing(22);
    report_k(0.01);
    CHECK_FALSE(overlay.awake_held_for_test());
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    CHECK(overlay.awake_held_for_test());
    // A covered tuner no longer waits on the user.
    overlay.on_deactivating(DeactivateReason::NavigateAway);
    CHECK_FALSE(overlay.awake_held_for_test());
    overlay.select_band_for_test(1);
    overlay.apply_pick_for_test();
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    // The result is not held: a screen left on it must let the display sleep.
    CHECK_FALSE(overlay.awake_held_for_test());
}

TEST_CASE_METHOD(TunerFixture, "the tower's Print Status page leaves the stack when its print ends",
                 "[pa_tune][pa_tuner][nav]") {
    theme_manager_register_responsive_spacing(lv_display_get_default());
    auto& nav = NavigationManager::instance();
    nav.init();
    std::array<lv_obj_t*, kUiPanelCount> roots{};
    for (auto& r : roots) {
        r = lv_obj_create(lv_screen_active());
    }
    nav.set_panels(roots.data());
    lv_obj_t* page = lv_obj_create(lv_screen_active());
    nav.register_overlay_instance(page, nullptr);
    nav.push_overlay(page);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(helix::nav::is_in_stack(page));
    overlay.set_print_status_page_source_for_test([page]() { return page; });

    start_session();
    printing(1);
    report_k(0.0);
    printing(22);
    report_k(0.01);
    CHECK(helix::nav::is_in_stack(page)); // still there while the tower prints
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(400);
    helix::ui::UpdateQueue::instance().drain();
    // The page's Reprint would run the tower outside the tuner, and Done would
    // land on it instead of where the tuner was opened.
    CHECK_FALSE(helix::nav::is_in_stack(page));
    nav.deinit_subjects();
}

TEST_CASE_METHOD(TunerFixture, "a previous tower's end marker does not start this run",
                 "[pa_tune][pa_tuner][timeout]") {
    // The last tower ended on its layer past the top; nothing clears that count.
    status({{"print_stats", {{"state", "standby"}, {"info", {{"current_layer", 157}}}}}});
    start_session();
    status(
        {{"print_stats", {{"state", "printing"}, {"filename", PaTuningOverlay::TEST_FILENAME}}}});
    CHECK(client.last_send_script().find("SET_PRESSURE_ADVANCE") == std::string::npos);
    CHECK(overlay.session_for_test().state() == pa::TuningSession::State::Starting);

    printing(1);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0000");
    report_k(0.0);
    printing(22);
    // The ramp runs: the stale marker did not declare this tower done.
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0100");
    CHECK(overlay.nudge_by(0.005f));
}

TEST_CASE_METHOD(TunerFixture, "a previous job's layer below the tower top does not start this run",
                 "[pa_tune][pa_tuner][timeout]") {
    // An earlier tower ended at layer 40 and nothing cleared the count.
    status({{"print_stats", {{"state", "standby"}, {"info", {{"current_layer", 40}}}}}});
    start_session();
    status(
        {{"print_stats", {{"state", "printing"}, {"filename", PaTuningOverlay::TEST_FILENAME}}}});
    CHECK(client.last_send_script().find("SET_PRESSURE_ADVANCE") == std::string::npos);
    CHECK(overlay.session_for_test().state() == pa::TuningSession::State::Starting);
    CHECK(overlay.session_for_test().bands().empty());

    // This print's own first layer starts the ramp and the log.
    printing(1);
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0000");
    CHECK(overlay.session_for_test().state() == pa::TuningSession::State::Printing);
}

TEST_CASE_METHOD(TunerFixture, "a tap on the pick screen's tower picks the band printed there",
                 "[pa_tune][pa_tuner][pa_tower_pick]") {
    start_session();
    printing(1);
    report_k(0.0);
    printing(30);
    report_k(0.01);
    status({{"print_stats", {{"state", "complete"}}}});
    REQUIRE(overlay.stage() == PaTuningOverlay::PICK);
    const auto bands = overlay.session_for_test().bands();
    REQUIRE(bands.size() == 2);

    const auto band_picked = [] {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_band_picked"));
    };
    // Inside the second band.
    overlay.tower_tap_for_test((bands[1].low + bands[1].high) / 2.0f);
    CHECK(overlay.picked_for_test() == 1);
    CHECK(band_picked() == 1);
    CHECK(std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "pa_tune_pick_k"))) ==
          "0.0100");
    // Inside the first.
    overlay.tower_tap_for_test((bands[0].low + bands[0].high) / 2.0f);
    CHECK(overlay.picked_for_test() == 0);
    // Above the tower: nothing changes.
    overlay.tower_tap_for_test(bands[1].high + 5.0f);
    CHECK(overlay.picked_for_test() == 0);
}

TEST_CASE_METHOD(TunerFixture,
                 "the nonlinear setup shows a card per tower the extruder kind prints",
                 "[pa_tune][pa_tuner][pa_tune_setup]") {
    const auto cards = [] {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "pa_tune_nl_pass_count"));
    };
    overlay.set_kind_for_test(pa::ExtruderKind::DirectDrive);
    CHECK(cards() == 3);
    // Bowden checks the offset a second time: four towers, four cards, as the time line counts.
    overlay.set_kind_for_test(pa::ExtruderKind::Bowden);
    CHECK(cards() == 4);
}

TEST_CASE_METHOD(TunerFixture,
                 "each nonlinear setup card says where to look, short on small screens",
                 "[pa_tune][pa_tuner][pa_tune_setup]") {
    const auto text = [](const std::string& name) {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, name.c_str())));
    };
    const auto thumb = [](int i) {
        const auto name = "pa_tune_nl_thumb_" + std::to_string(i);
        return std::string(static_cast<const char*>(
            lv_subject_get_pointer(lv_xml_get_subject(nullptr, name.c_str()))));
    };
    overlay.set_kind_for_test(pa::ExtruderKind::DirectDrive);
    // The left-side card has a shorter line for the smallest screens; the others have one line.
    const std::string left = text("pa_tune_nl_look_0"),
                      left_short = text("pa_tune_nl_look_short_0");
    CHECK_FALSE(left_short.empty());
    CHECK(left_short.size() < left.size());
    CHECK(text("pa_tune_nl_look_short_1") == text("pa_tune_nl_look_1"));

    // Bowden's first tower is judged on the front in plain light; only the time offset's is lit.
    overlay.set_kind_for_test(pa::ExtruderKind::Bowden);
    REQUIRE(text("pa_tune_nl_pass_0").find("Linear advance") != std::string::npos);
    REQUIRE(text("pa_tune_nl_pass_2").find("Time offset") != std::string::npos);
    CHECK(thumb(0) != thumb(2));
    CHECK(thumb(0).find("front") != std::string::npos);
}

TEST_CASE_METHOD(TunerFixture,
                 "the nonlinear setup says the towers print at the printer's max_accel",
                 "[pa_tune][pa_tuner][pa_tune_setup]") {
    const auto note = [] {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "pa_tune_nl_accel")));
    };
    // The mock toolhead reports a max_accel of 10000 mm/s².
    overlay.query_max_accel_for_test();
    for (int i = 0; i < 50 && note().find("10000") == std::string::npos; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(note().find("10000") != std::string::npos);
}

namespace {

/// Two heads on a changer: T0 holding PLA at 205, T1 holding PETG at 240, with
/// @p active_tool selected. Hands back the tool changer's registration.
struct TwoHeads {
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> harness{2};

    explicit TwoHeads(int active_tool) {
        get_printer_state().temperature_state().init_extruders({"extruder", "extruder1"});
        harness->feed_status("ready", active_tool);
        const auto load = [this](int slot, const char* material, int temp) {
            SlotInfo info = harness->get_slot_info(slot);
            info.material = material;
            info.catalog_id.clear();
            info.nozzle_temp_recommended = 0;
            info.nozzle_temp_min = info.nozzle_temp_max = temp;
            REQUIRE(harness->apply_user_edit(slot, info).success());
        };
        load(0, "PLA", 205);
        load(1, "PETG", 240);
        auto& tools = ToolState::instance();
        tools.deinit_subjects();
        tools.init_subjects(false);
        ToolTopology topo;
        topo.tool_count = 2;
        topo.active_tool = active_tool;
        topo.tool_to_slot = {0, 1};
        topo.tool_extruder = {"extruder", "extruder1"};
        tools.set_ams_topology(topo);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(tools.has_multiple_extruders());
    }
    ~TwoHeads() {
        ToolState::instance().deinit_subjects();
        get_printer_state().temperature_state().init_extruders({"extruder"});
    }
};

} // namespace

TEST_CASE_METHOD(TunerFixture, "the PA setup takes the tuned head's spool, not the active tool's",
                 "[pa_tune][pa_tuner]") {
    TwoHeads heads(0);
    const auto chip_name = [&] { return helix::presets::name(overlay.selected_preset_for_test()); };
    overlay.on_activate();
    CHECK(chip_name() == "PLA");
    CHECK(overlay.nozzle_temp_for_test() == 205);

    SECTION("each head's own spool picks the chip and its temperature") {
        overlay.select_head_for_test(1);
        CHECK(chip_name() == "PETG");
        CHECK(overlay.nozzle_temp_for_test() == 240);
        overlay.select_head_for_test(0);
        CHECK(chip_name() == "PLA");
        CHECK(overlay.nozzle_temp_for_test() == 205);
    }
    SECTION("a tapped chip stays picked when the head changes") {
        int other = -1;
        for (int i = 0; i < helix::presets::kPresetCount && other < 0; ++i) {
            if (helix::presets::name(i) != "PLA" && helix::presets::name(i) != "PETG" &&
                helix::presets::slot_temps(i)) {
                other = i;
            }
        }
        REQUIRE(other >= 0);
        overlay.select_preset_for_test(other);
        overlay.select_head_for_test(1);
        CHECK(overlay.selected_preset_for_test() == other);
        CHECK(overlay.nozzle_temp_for_test() == helix::presets::slot_temps(other)->nozzle);
    }

    overlay.cleanup();
}

TEST_CASE_METHOD(TunerFixture, "opening the PA setup asks the printer for its max_accel",
                 "[pa_tune][pa_tuner]") {
    const auto note = [] {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, "pa_tune_nl_accel")));
    };
    REQUIRE(note().find("10000") == std::string::npos);
    overlay.on_activate();
    // The mock toolhead reports a max_accel of 10000 mm/s².
    for (int i = 0; i < 50 && note().find("10000") == std::string::npos; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(note().find("10000") != std::string::npos);
    overlay.cleanup();
}

TEST_CASE_METHOD(TunerFixture,
                 "closing the tuner lets the tuned head's spool pick the material again",
                 "[pa_tune][pa_tuner]") {
    TwoHeads heads(0);
    const auto chip_name = [&] { return helix::presets::name(overlay.selected_preset_for_test()); };
    overlay.on_activate();
    overlay.select_head_for_test(1);
    REQUIRE(chip_name() == "PETG");
    int other = -1;
    for (int i = 0; i < helix::presets::kPresetCount && other < 0; ++i) {
        if (helix::presets::name(i) != "PETG" && helix::presets::slot_temps(i)) {
            other = i;
        }
    }
    REQUIRE(other >= 0);
    overlay.select_preset_for_test(other);
    overlay.select_head_for_test(1);
    REQUIRE(overlay.selected_preset_for_test() == other);

    overlay.cleanup();
    overlay.on_activate();
    CHECK(chip_name() == "PETG");
    overlay.cleanup();
}

TEST_CASE_METHOD(TunerFixture, "the tower's line width follows the nozzle on the head being tuned",
                 "[pa_tune][pa_tuner][nozzle_size]") {
    TwoHeads heads(0);
    // The head's size is its own: T0 and T1 report different diameters.
    status({{"extruder", {{"nozzle_diameter", 0.4}}}, {"extruder1", {{"nozzle_diameter", 0.6}}}});

    SECTION("the head being tuned reaches the print, live") {
        overlay.select_head_for_test(1);
        CHECK(overlay.build_params_for_test().nozzle_diameter_mm == Catch::Approx(0.6f));
        overlay.select_head_for_test(0);
        CHECK(overlay.build_params_for_test().nozzle_diameter_mm == Catch::Approx(0.4f));
    }
    SECTION("a head with only a configured size uses it") {
        status({{"extruder1", {{"nozzle_diameter", 0.0}}}});
        helix::PrinterDiscovery hw;
        hw.parse_fit_limits(json{{"extruder", {{"nozzle_diameter", 0.4}}},
                                 {"extruder1", {{"nozzle_diameter", 0.8}}}});
        get_printer_state().set_hardware(hw);
        overlay.select_head_for_test(1);
        // A live 0 means "not reported": the 0.6 above was kept, so clear it.
        get_printer_state().temperature_state().init_extruders({});
        get_printer_state().temperature_state().init_extruders({"extruder", "extruder1"});
        CHECK(overlay.build_params_for_test().nozzle_diameter_mm == Catch::Approx(0.8f));
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
    }
}

namespace {

/// A tuner on a result screen, saving through a mock API with a printer.cfg to edit.
struct SaveWiringFixture : TunerFixture {
    MoonrakerAPIMock mock_api{client, get_printer_state()};

    SaveWiringFixture() {
        mock_api.set_config_files(
            {{"printer.cfg",
              "[printer]\nkinematics: corexy\n[extruder]\npressure_advance: 0.04\n"}});
        client.set_simulation_speedup(1000.0);
        overlay.set_api(&mock_api);
        start_session();
        printing(1);
        report_k(0.0);
        printing(22);
        report_k(0.01);
        status({{"print_stats", {{"state", "complete"}}}});
        overlay.select_band_for_test(1);
        overlay.apply_pick_for_test();
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::UpdateQueue::instance().drain();
    }
    ~SaveWiringFixture() override {
        overlay.set_api(&api);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static std::string shown(const char* name) {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
    }
    static int flag(const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    }
    /// The save answers on the main thread once the printer has.
    bool saved_text_is(const std::string& needle) {
        return wait_until(
            [&]() {
                helix::ui::UpdateQueue::instance().drain();
                return shown("pa_tune_spoolman_text").find(needle) != std::string::npos;
            },
            15000);
    }
};

} // namespace

TEST_CASE_METHOD(SaveWiringFixture, "Save to Config says so when the printer applied the value",
                 "[pa_tune][settings_apply][wiring]") {
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    // Klipper reports the value it now runs; the mock's query answers only what a test sets.
    client.set_object_status("extruder", {{"pressure_advance", 0.01}});
    overlay.save_to_config_for_test();
    CHECK(flag("pa_tune_can_save_config") == 0);
    REQUIRE(saved_text_is("Saved to the printer config"));
    CHECK(flag("pa_tune_can_save_config") == 0);
}

TEST_CASE_METHOD(SaveWiringFixture,
                 "Save to Config tells a refused command apart: saved, takes effect at the restart",
                 "[pa_tune][settings_apply][wiring]") {
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    client.fail_next("printer.gcode.script");
    overlay.save_to_config_for_test();
    REQUIRE(saved_text_is("next Klipper restart"));
    CHECK(shown("pa_tune_spoolman_text").find("Saved to the printer config") == std::string::npos);
}

TEST_CASE_METHOD(SaveWiringFixture, "a Save to Config that fails gives the button back",
                 "[pa_tune][settings_apply][wiring]") {
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    mock_api.transfers_mock().set_config_upload_error("printer.cfg",
                                                      MoonrakerError::unknown("disk full"));
    overlay.save_to_config_for_test();
    REQUIRE(saved_text_is("The change was not saved. Your config was put back."));
    CHECK(flag("pa_tune_can_save_config") == 1);
}

namespace {

/// SaveWiringFixture with the app's globals, theme and widgets, which building the overlay
/// from its XML needs; the theme wants no screen present while it initializes.
struct SaveWiringXmlFixture : SaveWiringFixture {
    SaveWiringXmlFixture() {
        lv_obj_delete(m_test_screen);
        m_test_screen = nullptr;
        XMLTestFixture::setup_global_xml_registrations_once();
        helix::register_xml_on_first_use();
        create_test_screen();
    }
};

} // namespace

TEST_CASE_METHOD(SaveWiringXmlFixture,
                 "a Save to Config that fails says so while a tag reader sets PA",
                 "[pa_tune][settings_apply][wiring][spool_tags]") {
    auto& tags = helix::spool_tags::controller();
    tags.attach([](const std::string&, const nlohmann::json&,
                   std::function<void(const nlohmann::json&)>,
                   std::function<void(const std::string&)>) {},
                nullptr);
    tags.update_from_status({{"lanetag_klipper", {{"contract", "1.0"}, {"pa_override", true}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(flag("spool_tags_owns_pa") == 1);
    REQUIRE(overlay.stage() == PaTuningOverlay::RESULT);
    lv_obj_t* root =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "pa_tuning_overlay", nullptr));
    REQUIRE(root != nullptr);
    lv_obj_t* line = lv_obj_find_by_name(root, "pa_spoolman_text");
    REQUIRE(line != nullptr);

    mock_api.transfers_mock().set_config_upload_error("printer.cfg",
                                                      MoonrakerError::unknown("disk full"));
    overlay.save_to_config_for_test();
    const bool reported = saved_text_is("The change was not saved. Your config was put back.");
    const bool line_hidden = lv_obj_has_flag(line, LV_OBJ_FLAG_HIDDEN);
    const std::string text = lv_label_get_text(line);
    lv_obj_delete(root);
    tags.detach();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(reported);
    CHECK_FALSE(line_hidden);
    CHECK(text.find("not saved") != std::string::npos);
}
