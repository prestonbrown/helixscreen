// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_pa_tuning.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tool_state.h"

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
    }
    ~TunerFixture() override {
        overlay.cleanup();
        client.stop_temperature_simulation();
        client.disconnect();
        get_printer_state().set_klippy_state_sync(klippy_before_);
    }

    void status(const json& s) {
        get_printer_state().update_from_status(s);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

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

TEST_CASE_METHOD(TunerFixture, "the towers do not start while the nozzle may not be heated",
                 "[pa_tune][pa_tuner][indx][heat]") {
    helix::test::RegisteredBackend<helix::test::GcodeCaptureBackend<helix::AmsBackendIndx>> harness;
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"indx", "save_variables", "extruder",
                                  "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
                                  "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"}));
    harness->set_discovery(hw);
    harness->feed(json{{"save_variables", {{"variables", {{"active_tool", -1}}}}}});
    REQUIRE_FALSE(AmsState::instance().nozzle_heat_blocked_reason().empty());

    status({{"extruder", {{"pressure_advance_model", "tanh"}, {"linear_advance", 0.02}}}});
    overlay.start_tuning_for_test();
    CHECK(overlay.error_for_test() == AmsState::instance().nozzle_heat_blocked_reason());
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
        load(1, "ASA", 260); // the ABS chip stands for it too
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

TEST_CASE_METHOD(TunerFixture, "the PA setup takes the tuned head's spool until a chip is tapped",
                 "[pa_tune][pa_tuner]") {
    TwoHeads heads(0);
    const auto chip_name = [&] { return helix::presets::name(overlay.selected_preset_for_test()); };
    overlay.on_activate();
    CHECK(chip_name() == "PLA");
    CHECK(overlay.nozzle_temp_for_test() == 205);
    overlay.select_head_for_test(1); // not the active tool
    CHECK(chip_name() == "ABS");
    CHECK(overlay.nozzle_temp_for_test() == 260);
    overlay.select_head_for_test(0);
    CHECK(chip_name() == "PLA");
    CHECK(overlay.nozzle_temp_for_test() == 205);

    int other = -1;
    for (int i = 0; i < helix::presets::kPresetCount && other < 0; ++i) {
        if (helix::presets::name(i) != "PLA" && helix::presets::name(i) != "ABS" &&
            helix::presets::slot_temps(i)) {
            other = i;
        }
    }
    REQUIRE(other >= 0);
    overlay.select_preset_for_test(other);
    overlay.select_head_for_test(1);
    CHECK(overlay.selected_preset_for_test() == other);
    CHECK(overlay.nozzle_temp_for_test() == helix::presets::slot_temps(other)->nozzle);

    // Closing the tuner forgets the tap.
    overlay.cleanup();
    overlay.on_activate();
    CHECK(chip_name() == "ABS");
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
