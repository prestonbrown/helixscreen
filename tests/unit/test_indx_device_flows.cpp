// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_device_section_detail_overlay.h"
#include "ui_guided_device_flow.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_calibration_pid.h"
#include "ui_panel_controls.h"
#include "ui_utils.h"
#include "ui_wizard_ams_identify.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/gcode_recording_api.h"
#include "../test_helpers/head_picker_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/pid_calibration_panel_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "indx_contract.h"
#include "macro_param_cache.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "temperature_service.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The INDX guided device flows: each asks before it moves the printer, tracks
// the run on the section's status line, and offers the save a calibration
// needs only when the calibration answered success.

using json = nlohmann::json;
using namespace helix;

namespace {

/// An INDX on a recording API, with a mounted tool and a cold nozzle.
class FlowIndx : public AmsBackendIndx {
  public:
    FlowIndx(IMoonrakerAPI* api, helix::IMoonrakerClient* client) : AmsBackendIndx(api, client) {
        running_ = true;
    }
    void feed(const json& status) {
        handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }

  protected:
    [[nodiscard]] double nozzle_target_c() const override {
        return 0.0;
    }
};

PrinterDiscovery indx_discovery(const std::vector<std::string>& extra) {
    json objects =
        json::array({"indx", "save_variables", "extruder", "toolhead", "gcode_macro TOOL_POSITIONS",
                     "gcode_macro _TOOLCHANGE_VARS", "gcode_macro CHANGE_TOOL",
                     "gcode_macro PARK_TOOL", "gcode_macro LOAD_FILAMENT"});
    for (int i = 0; i < 4; ++i) {
        objects.push_back("gcode_macro T" + std::to_string(i));
    }
    for (const auto& m : extra) {
        objects.push_back("gcode_macro " + m);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    const json config = {{"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", "4"}}}};
    hw.parse_config_keys(config);
    MacroParamCache::instance().populate_from_configfile(config, hw.macros());
    return hw;
}

const std::vector<std::string> kFlowMacros = {"MODE_STEALTH",     "MODE_NORMAL",
                                              "MODE_SPORT",       "TC_CYCLE_ALL",
                                              "MANUAL_TOOL_SEAT", "MANUAL_TOOL_REMOVE"};

class IndxFlowFixture : public LVGLUITestFixture {
  public:
    IndxFlowFixture() {
        set_moonraker_api(&api);
        register_indx_flows_once();
        reset_flow_subjects();
        harness->set_discovery(indx_discovery(kFlowMacros));
        harness->feed(json{{"save_variables", {{"variables", {{"active_tool", 1}}}}}});
    }
    ~IndxFlowFixture() override {
        reset_flow_subjects();
        set_moonraker_api(nullptr);
        MacroParamCache::instance().clear();
    }

    /// The flows' status subjects are file statics: each case starts and ends idle.
    static void reset_flow_subjects() {
        if (lv_subject_t* phase = lv_xml_get_subject(nullptr, "indx_flow_phase")) {
            lv_subject_set_int(phase, 0);
        }
        if (lv_subject_t* status = lv_xml_get_subject(nullptr, "indx_flow_status")) {
            lv_subject_set_string(status, "");
        }
    }

    static void register_indx_flows_once() {
        ui::register_indx_device_flows();
    }

    void start(const char* flow_id) {
        const ui::GuidedDeviceFlow* flow = ui::find_guided_device_flow(flow_id);
        REQUIRE(flow != nullptr);
        REQUIRE(flow->start);
        flow->start("label");
        process_lvgl(20);
    }

    static int phase() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "indx_flow_phase");
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
    static std::string status() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "indx_flow_status");
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }
    void settle() {
        ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }
    [[nodiscard]] bool sent(const std::string& gcode) const {
        return std::find(api.sent.begin(), api.sent.end(), gcode) != api.sent.end();
    }

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_TRIDENT};
    test::GcodeRecordingApi api{client, get_printer_state()};
    test::RegisteredBackend<FlowIndx> harness{&api, &client};
};

} // namespace

TEST_CASE_METHOD(IndxFlowFixture,
                 "INDX flows: the heater calibration asks, runs, then offers the save",
                 "[indx][flows]") {
    api.hold_acks = true;
    start("indx_heater_calibration");
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK(api.sent.empty());

    test::answer_top_modal("btn_primary");
    settle();
    CHECK(sent("INDX_CALIBRATE"));
    CHECK(phase() == 1);

    api.ack_held();
    settle();
    CHECK(phase() == 2);
    CHECK_THAT(status(), Catch::Matchers::ContainsSubstring("not saved"));
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK_THAT(test::top_modal_text(), Catch::Matchers::ContainsSubstring("printer.cfg"));

    test::answer_top_modal("btn_primary");
    settle();
    CHECK(sent("SAVE_CONFIG"));
    api.hold_acks = false;
    api.ack_held();
    settle();
}

TEST_CASE_METHOD(IndxFlowFixture,
                 "INDX flows: on Kalico the save offer promises no restart it will not make",
                 "[indx][flows][save_watch]") {
    ScopedEnv kalico{"HELIX_MOCK_KALICO", "1"};
    helix::writable_hardware(api).apply_printer_info(
        json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
    api.hold_acks = true;
    start("indx_heater_calibration");
    test::answer_top_modal("btn_primary");
    settle();
    api.ack_held();
    REQUIRE(wait_until([] { return ModalStack::instance().top_dialog() != nullptr; }, 2000));
    const std::string offer = test::top_modal_text();
    CHECK_THAT(offer, Catch::Matchers::ContainsSubstring("printer.cfg"));
    CHECK_THAT(offer, !Catch::Matchers::ContainsSubstring("estart"));

    api.hold_acks = false;
    test::answer_top_modal("btn_primary");
    REQUIRE(wait_until([this] { return sent("SAVE_CONFIG RESTART=0"); }, 2000));
}

TEST_CASE_METHOD(IndxFlowFixture, "INDX flows: a timed-out calibration offers no save",
                 "[indx][flows]") {
    api.time_out = {"INDX_CALIBRATE"};
    start("indx_heater_calibration");
    test::answer_top_modal("btn_primary");
    settle();
    CHECK(sent("INDX_CALIBRATE"));
    CHECK(phase() == 2);
    CHECK_THAT(status(), Catch::Matchers::ContainsSubstring("may still be"));
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK_FALSE(sent("SAVE_CONFIG"));
}

TEST_CASE_METHOD(IndxFlowFixture, "INDX flows: registered ids match the backend's actions",
                 "[indx][flows]") {
    int flows = 0;
    for (const auto& action : harness->get_device_actions()) {
        if (action.guided_flow.empty()) {
            continue;
        }
        INFO(action.id << " -> " << action.guided_flow);
        CHECK(ui::find_guided_device_flow(action.guided_flow) != nullptr);
        ++flows;
    }
    CHECK(flows >= 4);
}

TEST_CASE_METHOD(IndxFlowFixture, "INDX flows: seat by hand picks one tool, asks, then seats",
                 "[indx][flows]") {
    auto open_picker = [this]() {
        start(indx::kSeatByHandFlowId);
        lv_obj_t* picker = test::open_head_picker();
        REQUIRE(picker != nullptr);
        return picker;
    };
    auto click_row = [](lv_obj_t* picker, int head) {
        lv_obj_t* row = lv_obj_find_by_name(picker, ("item_" + std::to_string(head)).c_str());
        REQUIRE(row != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
        return row;
    };
    const auto checked = [](lv_obj_t* row) {
        lv_obj_t* box = lv_obj_find_by_name(row, "check");
        REQUIRE(box != nullptr);
        return lv_obj_has_state(box, LV_STATE_CHECKED);
    };
    auto accept = [this]() {
        lv_obj_send_event(lv_obj_find_by_name(lv_screen_active(), "btn_primary"), LV_EVENT_CLICKED,
                          nullptr);
        process_lvgl(200);
    };

    lv_obj_t* picker = open_picker();
    CHECK_THAT(static_cast<const char*>(
                   lv_subject_get_pointer(lv_xml_get_subject(nullptr, "head_picker_title_text"))),
               Catch::Matchers::ContainsSubstring("Seat which tool by hand?"));
    lv_obj_t* first = click_row(picker, 1);
    lv_obj_t* second = click_row(picker, 2);
    CHECK_FALSE(checked(first));
    CHECK(checked(second));
    accept();

    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK(test::top_modal_text().find(indx::seat_confirm_message(2)) != std::string::npos);
    CHECK(api.sent.empty());
    test::answer_top_modal("btn_secondary");
    settle();
    CHECK(api.sent.empty());

    click_row(open_picker(), 2);
    accept();
    test::answer_top_modal("btn_primary");
    settle();
    CHECK(api.sent == std::vector<std::string>{"MANUAL_TOOL_SEAT TOOL=2"});
}

TEST_CASE_METHOD(IndxFlowFixture, "INDX flows: a backend replaced mid-run does not wedge the flows",
                 "[indx][flows]") {
    api.hold_acks = true;
    start("indx_heater_calibration");
    test::answer_top_modal("btn_primary");
    settle();
    REQUIRE(phase() == 1);

    // A printer switch replaces the backend; the old run's answer never comes.
    auto replacement = std::make_unique<FlowIndx>(&api, &client);
    FlowIndx* fresh = replacement.get();
    AmsState::instance().set_backend(std::move(replacement));
    fresh->set_discovery(indx_discovery(kFlowMacros));
    fresh->feed(json{{"save_variables", {{"variables", {{"active_tool", 1}}}}}});
    api.ack_held();
    settle();

    api.hold_acks = false;
    start("indx_cycle_all");
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    test::answer_top_modal("btn_primary");
    settle();
    CHECK(sent("TC_CYCLE_ALL"));
    CHECK(phase() == 2);
    CHECK_THAT(status(), Catch::Matchers::ContainsSubstring("finished"));
}

TEST_CASE_METHOD(IndxFlowFixture, "INDX flows: the running line shows while the section is open",
                 "[indx][flows]") {
    // The real section overlay, rebuilt on every flow state change. AmsState's
    // subjects are initialized in place: deinit_subjects() would clear the
    // backends, freeing the one the fixture registered.
    ui::destroy_static_panels();
    settle();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    ams.sync_from_backend();
    auto& overlay = ui::get_ams_device_section_detail_overlay();
    overlay.init_subjects();
    overlay.show(test_screen(), "calibration", "Calibration");
    settle();

    api.hold_acks = true;
    start("indx_heater_calibration");
    test::answer_top_modal("btn_primary");
    settle();
    CHECK(sent("INDX_CALIBRATE"));
    CHECK(phase() == 1);
    CHECK_THAT(status(), Catch::Matchers::ContainsSubstring("Calibrating"));

    api.ack_held();
    settle();
    CHECK(phase() == 2);
    test::answer_top_modal("btn_secondary");
    settle();

    NavigationManager::instance().go_back();
    settle();
    ui::destroy_static_panels();
    settle();
}

// UI starts that heat the nozzle by name, and how they read a refusal from a
// shared-heater backend (INDX) with no tool on the head.

using IndxHelper = helix::test::GcodeCaptureBackend<helix::AmsBackendIndx>;

namespace {

/// An INDX backend registered with AmsState, its head empty.
struct EmptyHeadIndx {
    helix::test::RegisteredBackend<IndxHelper> harness;
    EmptyHeadIndx() {
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"indx", "save_variables", "extruder",
                                      "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
                                      "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"}));
        harness->set_discovery(hw);
        harness->feed(json{{"save_variables", {{"variables", {{"active_tool", -1}}}}},
                           {"gcode_macro TOOL_POSITIONS", {{"tool_count", 4}}}});
        REQUIRE_FALSE(helix::AmsState::instance().nozzle_heat_blocked_reason().empty());
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "AMS wizard names INDX by its display name",
                 "[ams][indx][wizard]") {
    EmptyHeadIndx indx;
    WizardAmsIdentifyStep step;
    step.init_subjects();
    // The wizard's XML reads the type name from this subject, which the
    // step fills when it builds its screen.
    lv_subject_t* type = lv_xml_get_subject(nullptr, "wizard_ams_type");
    REQUIRE(type != nullptr);
    lv_obj_t* root = step.create(test_screen());
    REQUIRE(root != nullptr);

    CHECK(std::string(lv_subject_get_string(type)) == "INDX");

    step.cleanup();
    lv_obj_delete(root);
}

TEST_CASE_METHOD(LVGLUITestFixture, "AMS wizard shows a logo only for a system with logo art",
                 "[ams][wizard]") {
    helix::AmsState::instance().init_subjects(true);
    WizardAmsIdentifyStep step;
    step.init_subjects();
    auto logo_shown = [&]() {
        lv_obj_t* root = step.create(test_screen());
        REQUIRE(root != nullptr);
        lv_obj_t* logo = lv_obj_find_by_name(root, "ams_logo");
        REQUIRE(logo != nullptr);
        const bool shown = !lv_obj_is_hidden(logo);
        step.cleanup();
        lv_obj_delete(root);
        return shown;
    };
    {
        helix::test::RegisteredBackend<helix::AmsBackendMock> mock(4);
        REQUIRE(helix::AmsState::get_logo(mock->get_system_info().type_name).path != nullptr);
        CHECK(logo_shown());
    }
    CHECK_FALSE(logo_shown());
}
