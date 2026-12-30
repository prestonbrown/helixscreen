// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_shared_extruder_tools.cpp
 * @brief Tools that share one extruder motor and heat with heaters of their own (Sovol M1D)
 *
 * toolhead.extruder reads "flexible_extruder" for T1-T6 alike; only the heater it has
 * borrowed tells which nozzle is on the carriage. A wrong answer heats the wrong nozzle
 * or leaves the old one on the carriage.
 */

#include "ui_temperature_utils.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "gcode_wait_line.h"
#include "lane_sources.h"
#include "preheat_widget.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_temperature_state.h"
#include "tool_heaters.h"
#include "tool_state.h"
#include "toolchanger_addon.h"
#include "tuning_test_print.h"

#include <chrono>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

json m1d_objects() {
    json objects = {"toolchanger",      "nozzle_changer",      "auxiliary_feed",
                    "extruder",         "heater_bed",          "flexible_extruder",
                    "toolhead",         "configfile",          "quad_gantry_level",
                    "fan_generic fan0", "fan_generic fan1",    "neopixel feed_neopixel",
                    "dual_carriage",    "gcode_macro _T_INNER"};
    for (int i = 6; i >= 0; --i) {
        const std::string n = std::to_string(i);
        objects.push_back("tool T" + n);
        objects.push_back("gcode_macro T" + n);
        if (i > 0) {
            objects.push_back("heater_generic Nozzle_" + n);
        }
    }
    return objects;
}

PrinterDiscovery m1d_discovery() {
    PrinterDiscovery hw;
    hw.parse_objects(m1d_objects());
    return hw;
}

json borrowed(const char* heater) {
    return {{"flexible_extruder", {{"bound_heater", heater}}}};
}

} // namespace

// The firmware's nozzle map can send T3 to nozzle 5, which nobody heated.
TEST_CASE("Shared extruder: a mount names the nozzle itself, past the firmware's map",
          "[toolchanger][shared-extruder]") {
    const PrinterDiscovery hw = m1d_discovery();
    helix::test::ToolChangerHelper tc(7);
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
    tc.feed_status("ready", 0);
    REQUIRE(tc.change_tool(3).success());
    CHECK(tc.sent().back() == "_T_INNER MAP=0 T=3");
    CHECK(tc.head_select_gcode(3) == "_T_INNER MAP=0 T=3");
    // UNSELECT_TOOL would clear the bookkeeping with the nozzle still on the carriage.
    CHECK_FALSE(tc.supports_tool_park());
}

// Homing initializes this changer and a swap homes first, so a cold printer takes a tool
// change. Uninitialized with every axis homed is a swap that failed: it waits for Reset.
TEST_CASE("Shared extruder: a cold changer takes a tool change, a failed one does not",
          "[toolchanger][shared-extruder]") {
    helix::test::ToolChangerHelper tc(7);
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(m1d_discovery()));
    tc.feed_status("uninitialized", -1);
    CHECK_FALSE(tc.get_system_info().is_busy());
    tc.feed(json{{"toolhead", {{"homed_axes", "xyz"}}}});
    CHECK(tc.get_system_info().is_busy());
    CHECK_FALSE(tc.change_tool(3).success());
    CHECK(tc.sent().empty());
    tc.feed(json{{"toolhead", {{"homed_axes", ""}}}});
    REQUIRE(tc.change_tool(3).success());
    CHECK(tc.sent().back() == "_T_INNER MAP=0 T=3");
}

// The channel map is Sovol's to change, so nozzle 2 is fed by channel 5 here.
TEST_CASE_METHOD(LVGLTestFixture,
                 "Shared extruder: the feeder's channels say which nozzles have filament",
                 "[toolchanger][shared-extruder]") {
    const PrinterDiscovery hw = m1d_discovery();
    CHECK(toolchanger_addon::required_status_objects(hw) ==
          std::vector<std::string>{"auxiliary_feed"});
    // The feeder reads no carriage: tool_number still says what is mounted.
    CHECK_FALSE(toolchanger_addon::resolve_tool_sensor(hw).present);

    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> registered{7};
    auto& tc = *registered;
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
    tc.set_lane_feed(toolchanger_addon::resolve_lane_feed(hw));
    tc.feed_status("ready", 4);
    const auto status = [&tc](int slot) { return tc.get_slot_info(slot).status; };
    tc.feed(
        json{{"auxiliary_feed",
              {{"nozzle_to_channel", {{"1", 1}, {"2", 5}, {"3", 3}, {"4", 4}, {"5", 2}, {"6", 6}}},
               {"switch_states", {true, true, true, false, false, true}},
               {"current_channel", 1},
               {"loading", false},
               {"unloading", false}}}});
    CHECK(status(0) == SlotStatus::AVAILABLE); // no channel, no claim
    CHECK(status(1) == SlotStatus::AVAILABLE);
    CHECK(status(2) == SlotStatus::EMPTY);
    CHECK(status(4) == SlotStatus::LOADED); // mounted: filament may still be in the tube
    CHECK(status(5) == SlotStatus::AVAILABLE);

    // The switch senses filament, never whether the nozzle is in its dock, and only a lasting
    // empty reading makes the lane forget its spool.
    const auto sensed = [&tc](int slot) {
        return helix::ams::lane_sources(tc.lane_id(slot)).sensed.value();
    };
    CHECK(sensed(2).present == std::optional<bool>(false));
    CHECK(sensed(2).tool_docked == std::optional<bool>(true));
    CHECK(sensed(1).present == std::optional<bool>(true));
    CHECK_FALSE(sensed(0).present.has_value());
    CHECK_FALSE(sensed(4).present.has_value());
    CHECK(tc.lane_empty_settle_ms() > 0);

    // Two nozzles may share a channel, and both read it.
    tc.feed(json{
        {"auxiliary_feed",
         {{"nozzle_to_channel", {{"1", 1}, {"2", 5}, {"3", 5}, {"4", 4}, {"5", 2}, {"6", 6}}}}}});
    CHECK(status(2) == SlotStatus::EMPTY);
    CHECK(status(3) == SlotStatus::EMPTY);

    // A later frame carries only what changed.
    tc.feed(json{{"auxiliary_feed", {{"switch_states", {true, true, true, false, true, true}}}}});
    CHECK(status(2) == SlotStatus::AVAILABLE);

    tc.feed(json{{"auxiliary_feed", {{"loading", true}, {"current_channel", 5}}}});
    CHECK(tc.get_system_info().action == AmsAction::LOADING);
    CHECK(tc.get_system_info().pending_target_slot == 2);
    CHECK_FALSE(tc.change_tool(3).success());
    CHECK(tc.sent().empty());
    tc.feed(json{{"auxiliary_feed", {{"loading", false}, {"unloading", true}}}});
    CHECK(tc.get_system_info().action == AmsAction::UNLOADING);
    tc.feed(json{{"auxiliary_feed", {{"unloading", false}}}});
    CHECK(tc.get_system_info().action == AmsAction::IDLE);

    // A feeder that never says it finished turns into an error once, and stops holding off tool
    // changes.
    tc.feed(json{{"auxiliary_feed", {{"loading", true}}}});
    ToolChangerTestAccess::age_action(tc, std::chrono::minutes(60));
    tc.feed(json{{"auxiliary_feed", {{"switch_states", {true, true, true, true, true, true}}}}});
    CHECK(tc.get_system_info().action == AmsAction::ERROR);
    REQUIRE(tc.change_tool(3).success());
    tc.ack(0);
    tc.feed_status("ready", 3);
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(tc.change_tool(4).success());
}

TEST_CASE("Shared extruder: every tool is a head of its own and preheats its own heater",
          "[tool][shared-extruder]") {
    lv_init_safe();
    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    ts.init_tools(m1d_discovery());

    ToolTopology topo;
    topo.tool_count = 7;
    topo.tool_to_slot = {0, 1, 2, 3, 4, 5, 6};
    topo.tool_extruder.resize(7);
    topo.active_tool = 3;
    ts.set_ams_topology(topo);
    // Every one of T1-T6 names the motor it shares.
    json status;
    for (int i = 1; i <= 6; ++i) {
        status["tool T" + std::to_string(i)] = {{"extruder", "flexible_extruder"},
                                                {"fan", nullptr}};
    }
    ts.update_from_status(status);

    CHECK(ts.physical_heads().size() == 7);
    CHECK(ts.head_identity_for_tool(5).index == 5);
    using Names = std::vector<std::string>;
    CHECK(PreheatWidget::collect_preheat_heaters(ts.tools(), 0) == Names{"extruder"});
    CHECK(PreheatWidget::collect_preheat_heaters(ts.tools(), 3) ==
          Names{"heater_generic Nozzle_3"});
    CHECK(PreheatWidget::collect_preheat_heaters(ts.tools(), -1).size() == 7);
    CHECK(ts.tools()[3].fan_name == "fan_generic fan1");

    // A nozzle no tool holds selects no head: tool 0 would heat and print on the wrong one.
    CHECK(ts.head_number_for_nozzle("heater_generic Nozzle_3") == 3);
    CHECK(ts.head_number_for_nozzle("extruder") == 0);
    CHECK_FALSE(ts.head_number_for_nozzle("").has_value());
    CHECK_FALSE(ts.head_number_for_nozzle("flexible_extruder").has_value());
    CHECK(ts.motor_for_nozzle("heater_generic Nozzle_3") == "flexible_extruder");
    CHECK(ts.motor_for_nozzle("extruder") == "extruder");
    // The stock config allows cold extrusion; HelixScreen does not.
    SafetyLimits stock;
    stock.min_extrude_temp_celsius = 0.0;
    CHECK(helix::ui::temperature::extrusion_floor_c(stock, "heater_generic Nozzle_3") == 170);
    CHECK(helix::ui::temperature::extrusion_floor_c(stock) == 170);
    ts.deinit_subjects();
}

// Klipper finds a heater by the last word of its section and a sensor by the whole of it.
TEST_CASE("Shared extruder: a test print heats and waits on the nozzle Klipper knows",
          "[calibration][shared-extruder]") {
    tuning::MachineSetup m;
    m.heater = "heater_generic Nozzle_3";
    m.nozzle_temp = 210;
    const auto lines = tuning::filament_change_lines(m, 3);
    REQUIRE(lines.size() >= 4);
    const auto* end = lines.data() + lines.size() - 4;
    CHECK(end[0] == "SET_HEATER_TEMPERATURE HEATER=Nozzle_3 TARGET=210");
    CHECK(end[1] == "TEMPERATURE_WAIT SENSOR=\"heater_generic Nozzle_3\" MINIMUM=208");
    CHECK(classify_wait_line(end[1]).sensor == "heater_generic nozzle_3");
    // A change macro may leave its own speed or flow behind.
    CHECK(end[2] == "M220 S100");
    CHECK(end[3] == "M221 S100");
}

TEST_CASE("Shared extruder: the active nozzle is the heater it has borrowed",
          "[temperature][shared-extruder]") {
    lv_init_safe();
    PrinterTemperatureState temps;
    temps.init_subjects(false);
    const PrinterDiscovery hw = m1d_discovery();
    temps.init_extruders(hw.heaters(), tool_heaters::resolve(hw));
    REQUIRE(temps.extruders().size() == 7);

    temps.update_from_status(borrowed("Nozzle_3"));
    CHECK(temps.active_extruder_name() == "extruder"); // T0 still prints
    // The carriage with the shared extruder takes over empty: T0 is not what is mounted.
    temps.update_from_status(borrowed(""));
    temps.set_active_extruder("flexible_extruder");
    CHECK(temps.active_extruder_name().empty());
    temps.set_active_extruder("extruder");
    CHECK(temps.active_extruder_name() == "extruder");
    temps.update_from_status(borrowed("Nozzle_3"));
    temps.set_active_extruder("flexible_extruder");
    CHECK(temps.active_extruder_name() == "heater_generic Nozzle_3");
    // One nozzle put down, the next picked up: toolhead.extruder never changes.
    temps.update_from_status(borrowed(""));
    CHECK(temps.active_extruder_name() == "heater_generic Nozzle_3");
    temps.update_from_status(borrowed("Nozzle_5"));
    CHECK(temps.active_extruder_name() == "heater_generic Nozzle_5");
    temps.set_active_extruder("extruder");
    CHECK(temps.active_extruder_name() == "extruder");
    temps.deinit_subjects();
}

TEST_CASE("Shared extruder: the M1D is no Voron 2.4", "[printer_detector][shared-extruder]") {
    const PrinterDiscovery hw = m1d_discovery();
    PrinterHardwareData hardware;
    hardware.heaters = hw.heaters();
    hardware.fans = hw.fans();
    hardware.leds = hw.leds();
    hardware.printer_objects = hw.printer_objects();
    hardware.steppers = {"stepper_x",  "stepper_y",  "stepper_y1", "stepper_z",
                         "stepper_z1", "stepper_z2", "stepper_z3"};
    hardware.kinematics = "cartesian";
    hardware.objects_reported = true;
    const auto result = PrinterDetector::detect(hardware);
    CHECK(result.type_name == "Sovol M1D Essential");
    CHECK(PrinterDetector::meets_autosave_threshold(result));
}
