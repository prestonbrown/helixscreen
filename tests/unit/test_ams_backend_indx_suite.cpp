// SPDX-License-Identifier: GPL-3.0-or-later

// AmsBackendIndx on the INDX Suite: printer.indx_api.screen (API 1.2) names
// the command for each action and hints whether it would run. Shapes from
// Bondtech's extension API notes (docs/extension-api-changes.md, beta 12.1).
// Gcode is captured, never sent.

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/seeded_override.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "ams_error_bridge.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "fault_surface_correlation.h"
#include "filament_op_dispatch.h"
#include "macro_param_cache.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"

#include <any>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

/// What the Suite lists: no gcode_macro CHANGE_TOOL (indx_api registers the
/// command), the macro set's optional macros, and indx_api.
json suite_objects(int tools = 4) {
    json objects = json::array({"indx",
                                "indx_api",
                                "save_variables",
                                "extruder",
                                "heater_bed",
                                "toolhead",
                                "gcode_move",
                                "configfile",
                                "gcode_macro TOOL_POSITIONS",
                                "gcode_macro _TOOLCHANGE_VARS",
                                "gcode_macro PARK_TOOL",
                                "gcode_macro LOAD_FILAMENT",
                                "gcode_macro MODE_STEALTH",
                                "gcode_macro MODE_NORMAL",
                                "gcode_macro MODE_SPORT",
                                "gcode_macro TC_CYCLE_ALL",
                                "gcode_macro MANUAL_TOOL_SEAT",
                                "gcode_macro MANUAL_TOOL_REMOVE",
                                "gcode_macro SET_TOOL_FILAMENT",
                                "gcode_macro INDX_SET_SPOOL"});
    for (int i = 0; i < tools; ++i) {
        objects.push_back("gcode_macro T" + std::to_string(i));
    }
    objects.push_back("gcode_macro INDX_SET_MATERIAL");
    return objects;
}

PrinterDiscovery discover(const json& objects, int config_tools = 4) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    const json config = {
        {"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", std::to_string(config_tools)}}}};
    hw.parse_config_keys(config);
    MacroParamCache::instance().populate_from_configfile(config, hw.macros());
    return hw;
}

json action(const std::string& cmd, json confirmed = nullptr, bool allowed = true,
            json why = nullptr) {
    return {{"cmd", cmd},
            {"confirmed", std::move(confirmed)},
            {"params", json::array()},
            {"allowed", allowed},
            {"why", std::move(why)},
            {"per_tool", false}};
}

/// Every action a full install offers, with the commands Bondtech documents.
/// The change is the one INDX names with a tool manager on board, so a line
/// from the template can't be mistaken for the macro contract's T<n>.
json suite_actions() {
    return {{"change", action("_INDX_CHANGE_TOOL TOOL={tool}", "_INDX_CHANGE_TOOL TOOL={tool}")},
            {"park", action("PARK_TOOL", "PARK_TOOL")},
            {"load",
             action("INDX_LOAD TOOL={tool} TYPE={type}", "LOAD_FILAMENT TOOL={tool} TYPE={type}")},
            {"unload", action("INDX_UNLOAD TOOL={tool}", "INDX_UNLOAD TOOL={tool} CONFIRM=1")},
            {"seat_by_hand", action("INDX_SEAT_TOOL_BY_HAND TOOL={tool}")},
            {"release_by_hand",
             action("INDX_RELEASE_TOOL_BY_HAND", "INDX_RELEASE_TOOL_BY_HAND CONFIRM=1")},
            {"test_all_tools", action("INDX_TEST_ALL_TOOLS", "INDX_TEST_ALL_TOOLS")},
            {"heater_cal", action("INDX_CAL_HEATER", "INDX_CAL_HEATER CONFIRM=1")},
            {"fan_cal", action("INDX_CAL_FAN", "INDX_CAL_FAN CONFIRM=1")},
            {"speed", action("MODE_{mode}", "MODE_{mode} CONFIRM=1")},
            {"heat", action("INDX_SET_TEMP TARGET={temp}", "INDX_SET_TEMP TARGET={temp}")}};
}

json suite_frame(const json& actions = suite_actions(), int api_minor = 2, int active_tool = 0) {
    return {{"save_variables", {{"variables", {{"active_tool", active_tool}}}}},
            {"indx_api",
             {{"api", 1},
              {"api_minor", api_minor},
              {"screen",
               {{"seat_suspect", -1},
                {"docks_calibrated", true},
                {"latch", "locked"},
                {"speed_mode", "normal"},
                {"speed_modes", {"stealth", "normal", "sport", "race"}},
                {"toolchange_count", 3},
                {"actions", actions}}}}}};
}

/// A screen frame with only @p screen's keys (Klipper sends the changed key whole).
json screen_frame(const json& screen) {
    return {{"indx_api", {{"screen", screen}}}};
}

struct IndxFixture {
    ~IndxFixture() {
        MacroParamCache::instance().clear();
    }
};

class SuiteIndx : public test::GcodeCaptureBackend<AmsBackendIndx> {
  public:
    double target_c = 0.0;
    bool paused = false;

  protected:
    [[nodiscard]] double nozzle_target_c() const override {
        return target_c;
    }
    [[nodiscard]] bool print_paused() const override {
        return paused;
    }
};

/// indx_api.tools for @p n tools, each docked with nothing recorded.
json tool_records(int n = 4) {
    json tools = json::array();
    for (int i = 0; i < n; ++i) {
        tools.push_back({{"state", "docked"},
                         {"loaded", false},
                         {"material", nullptr},
                         {"color", nullptr},
                         {"nozzle", 0.4},
                         {"dock_present", nullptr}});
    }
    return tools;
}

json stop_record(const std::string& reason, double time, const std::string& source = "indx") {
    return {{"reason", reason}, {"source", source}, {"check", "seat"}, {"tool", 1}, {"time", time}};
}

const helix::printer::DeviceAction* find_action(const std::vector<helix::printer::DeviceAction>& as,
                                                const std::string& id) {
    for (const auto& a : as) {
        if (a.id == id) {
            return &a;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(IndxFixture, "INDX Suite: change, park and load send INDX's own lines",
                 "[ams][indx][suite]") {
    test::RegisteredBackend<SuiteIndx> harness;
    SuiteIndx& b = *harness;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    b.feed(json{
        {"gcode_macro LOAD_FILAMENT",
         {{"filament_presets", {{"PETG", {{"temp", 240}, {"density", 1.27}, {"hc", 1.3}}}}}}}});
    REQUIRE(b.get_system_info().total_slots == 4);

    // Each operation holds the backend busy until Klipper answers, and the
    // capture never answers: one backend per operation.
    SuiteIndx changer;
    changer.set_discovery(discover(suite_objects()));
    changer.feed(suite_frame());
    REQUIRE(changer.change_tool(2).success());
    CHECK(changer.sent().back() == "_INDX_CHANGE_TOOL TOOL=2");

    SuiteIndx parker;
    parker.set_discovery(discover(suite_objects()));
    parker.feed(suite_frame());
    REQUIRE(parker.park_active_tool().success());
    CHECK(parker.sent().back() == "PARK_TOOL");

    // The user chose Load here, so INDX's confirmed line: no second question.
    SlotInfo petg = b.get_slot_info(1);
    petg.material = "PETG";
    REQUIRE(test::apply_edit(b, 1, petg).success());
    REQUIRE(b.load_filament(1).success());
    CHECK(b.sent().back() == "LOAD_FILAMENT TOOL=1 TYPE=PETG");

    // No preset to name: the template can't be filled, the macro line by
    // temperature goes instead.
    test::RegisteredBackend<SuiteIndx> other;
    SuiteIndx& c = *other;
    c.set_discovery(discover(suite_objects()));
    c.feed(suite_frame());
    SlotInfo odd = c.get_slot_info(3);
    odd.material = "Unobtainium";
    REQUIRE(test::apply_edit(c, 3, odd).success());
    REQUIRE(c.load_filament(3).success());
    CHECK_THAT(c.sent().back(), Catch::Matchers::StartsWith("LOAD_FILAMENT TOOL=3 TEMP="));
}

namespace {

/// A discovery whose @p macro template reads MEASURE.
PrinterDiscovery discover_measuring(const std::string& macro) {
    json objects = suite_objects();
    if (macro != "LOAD_FILAMENT") {
        objects.push_back("gcode_macro " + macro);
    }
    PrinterDiscovery hw = discover(objects);
    const json config = {{"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", "4"}}},
                         {"gcode_macro " + macro,
                          {{"gcode", "{% set measure = params.MEASURE|default(0)|int %}\nG4 P0"}}}};
    MacroParamCache::instance().populate_from_configfile(config, hw.macros());
    return hw;
}

const json kPetgPreset = {
    {"gcode_macro LOAD_FILAMENT",
     {{"filament_presets", {{"PETG", {{"temp", 240}, {"density", 1.27}, {"hc", 1.3}}}}}}}};

/// The line one load sends with @p recorded on INDX's record of tool 1 and
/// @p material on the lane.
std::string load_line_for(const char* recorded, const char* material, bool measured = false,
                          uint32_t color = 0) {
    test::RegisteredBackend<SuiteIndx> harness;
    SuiteIndx& b = *harness;
    b.set_discovery(measured ? discover_measuring("_INDX_FIL_LOAD") : discover(suite_objects()));
    b.feed(suite_frame());
    b.feed(kPetgPreset);
    SlotInfo lane = b.get_slot_info(1);
    lane.material = material;
    if (color != 0) {
        lane.color_rgb = color;
    }
    REQUIRE(test::apply_edit(b, 1, lane).success());
    json tools = tool_records();
    if (recorded != nullptr) {
        tools[1]["material"] = recorded;
    }
    b.feed(json{{"indx_api", {{"tools", tools}}}});
    REQUIRE((measured ? b.load_filament_measured(1) : b.load_filament(1)).success());
    return b.sent().back();
}

} // namespace

TEST_CASE_METHOD(IndxFixture,
                 "INDX Suite: a tool with a material recorded loads by INDX's question",
                 "[ams][indx][suite]") {
    // LOAD_FILAMENT refuses such a tool; INDX_LOAD asks to unload it first.
    CHECK(load_line_for("PETG", "PETG") == "INDX_LOAD TOOL=1 TYPE=PETG");
    CHECK_THAT(load_line_for("Unobtainium", "Unobtainium"),
               Catch::Matchers::StartsWith("INDX_LOAD TOOL=1 TYPE=UNOBTAINIUM TEMP="));
    CHECK(load_line_for(nullptr, "PETG") == "LOAD_FILAMENT TOOL=1 TYPE=PETG");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: a batch load refuses a tool INDX would ask about",
                 "[ams][indx][suite][batch]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    json tools = tool_records();
    tools[2]["material"] = "PLA";
    b.feed(json{{"indx_api", {{"tools", tools}}}});
    const AmsError refused = b.load_filament_batch({1, 2});
    CHECK(refused.result == AmsResult::WRONG_STATE);
    CHECK_THAT(refused.user_msg, Catch::Matchers::ContainsSubstring("T2"));
    // Empty tools get past it, to a send this backend has no API for.
    CHECK(b.load_filament_batch({0, 1}).result != AmsResult::WRONG_STATE);
}

TEST_CASE_METHOD(IndxFixture, "INDX: Load and Measure is offered where the load macro measures",
                 "[ams][indx][suite]") {
    SuiteIndx plain;
    plain.set_discovery(discover(suite_objects()));
    plain.feed(suite_frame());
    CHECK_FALSE(plain.supports_measured_load());
    const size_t before = plain.sent().size();
    CHECK_FALSE(plain.load_filament_measured(1).success());
    CHECK(plain.sent().size() == before);

    // The Suite records the measurement for the tool. The INDX Macros' own
    // LOAD_FILAMENT applies it to the printer, and the next pickup drops it.
    SuiteIndx suite;
    suite.set_discovery(discover_measuring("_INDX_FIL_LOAD"));
    CHECK(suite.supports_measured_load());
    SuiteIndx macros;
    macros.set_discovery(discover_measuring("LOAD_FILAMENT"));
    CHECK_FALSE(macros.supports_measured_load());

    // MEASURE=1 is taken for a recorded tool too.
    CHECK(load_line_for(nullptr, "PETG", true) == "LOAD_FILAMENT TOOL=1 TYPE=PETG MEASURE=1");
    CHECK(load_line_for("PETG", "PETG", true) == "LOAD_FILAMENT TOOL=1 TYPE=PETG MEASURE=1");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: a load keeps the material and color INDX records",
                 "[ams][indx][suite]") {
    // INDX records TYPE and COLOR from the load line: CUSTOM and no color when
    // they are left out.
    CHECK(load_line_for(nullptr, "PETG", false, 0x2040C0) ==
          "LOAD_FILAMENT TOOL=1 TYPE=PETG COLOR=2040c0");
    CHECK(load_line_for("PETG", "PETG", false, 0x2040C0) ==
          "INDX_LOAD TOOL=1 TYPE=PETG COLOR=2040c0");
    CHECK(load_line_for("PETG", "PETG", true, 0x2040C0) ==
          "LOAD_FILAMENT TOOL=1 TYPE=PETG COLOR=2040c0 MEASURE=1");
    const std::string no_preset = load_line_for("PVA", "PVA", true, 0x2040C0);
    CHECK_THAT(no_preset, Catch::Matchers::StartsWith("LOAD_FILAMENT TOOL=1 TYPE=PVA TEMP="));
    CHECK_THAT(no_preset, Catch::Matchers::EndsWith(" COLOR=2040c0 MEASURE=1"));
    // PCTG is in PETG's family: INDX's own word is not renamed to the preset.
    CHECK_THAT(load_line_for("PCTG", "PCTG"),
               Catch::Matchers::StartsWith("INDX_LOAD TOOL=1 TYPE=PCTG TEMP="));
    CHECK(load_line_for(nullptr, "PCTG") == "LOAD_FILAMENT TOOL=1 TYPE=PETG");
}

TEST_CASE_METHOD(IndxFixture, "INDX: Load and Measure keeps the refusals of Load",
                 "[ams][indx][suite]") {
    SuiteIndx b;
    b.set_discovery(discover_measuring("_INDX_FIL_LOAD"));
    b.feed(suite_frame());
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", json::array({3})}}}});
    const size_t before = b.sent().size();
    CHECK_FALSE(b.load_filament_measured(3).success());
    CHECK(b.sent().size() == before);
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: INDX's hints refuse, per tool and for the action",
                 "[ams][indx][suite]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["change"]["per_tool"] = true;
    actions["change"]["tools"] = {{"3", {{"allowed", false}, {"why", "Dock 4 is not measured"}}}};
    actions["park"]["allowed"] = false;
    actions["park"]["why"] = "A tool change is running";
    b.feed(suite_frame(actions));

    const AmsError refused = b.change_tool(3);
    CHECK_FALSE(refused.success());
    CHECK(refused.user_msg == "Dock 4 is not measured");
    const AmsError park = b.park_active_tool();
    CHECK_FALSE(park.success());
    CHECK(park.user_msg == "A tool change is running");
    CHECK(b.sent().empty());
    CHECK(b.change_tool(1).success());
    CHECK(b.sent() == std::vector<std::string>{"_INDX_CHANGE_TOOL TOOL=1"});
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: unload is INDX_UNLOAD's confirmed line, tracked",
                 "[ams][indx][suite]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["unload"]["per_tool"] = true;
    actions["unload"]["tools"] = {{"3", {{"allowed", false}, {"why", "T3 has no heating"}}}};
    b.feed(suite_frame(actions));

    CHECK_FALSE(b.unload_is_manual());
    CHECK(b.head_filament_ops(1).unload == FilamentOpSupport::Automatic);
    // An external spool is not INDX's to unload.
    CHECK_FALSE(b.unload_filament(helix::ui::kExternalSpoolSlot).success());
    CHECK_FALSE(b.unload_filament(3).success());
    CHECK(b.sent().empty());
    // The user chose Unload: INDX's confirmed line, so the run is the tracked
    // operation and the backend stays busy until INDX finishes.
    REQUIRE(b.unload_filament(1).success());
    CHECK(b.sent().back() == "INDX_UNLOAD TOOL=1 CONFIRM=1");
    CHECK(b.get_current_action() == AmsAction::UNLOADING);

    // An install that can't unload leaves the action out: unload is by hand.
    SuiteIndx c;
    c.set_discovery(discover(suite_objects()));
    actions.erase("unload");
    c.feed(suite_frame(actions));
    CHECK(c.unload_is_manual());
    CHECK(c.head_filament_ops(1).unload == FilamentOpSupport::Manual);
    CHECK_FALSE(c.unload_filament(1).success());
    CHECK(c.sent().empty());
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: speed modes are INDX's, race included",
                 "[ams][indx][suite][device]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["speed"]["modes"] = {{"race", {{"allowed", false}, {"why", "Not while printing"}}}};
    b.feed(suite_frame(actions));

    auto device = b.get_device_actions();
    const auto* speed = find_action(device, "speed_mode");
    REQUIRE(speed != nullptr);
    CHECK(speed->options == std::vector<std::string>{"Stealth", "Normal", "Sport", "Race"});
    CHECK(std::any_cast<std::string>(speed->current_value) == "Normal");

    REQUIRE(b.execute_device_action("speed_mode", std::string("Sport")).success());
    CHECK(b.sent().back() == "MODE_sport");
    CHECK_FALSE(b.execute_device_action("speed_mode", std::string("Race")).success());
    CHECK_FALSE(b.execute_device_action("speed_mode", std::string("Warp")).success());
    CHECK(b.sent().size() == 1);
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: calibrations are INDX's own guided steps",
                 "[ams][indx][suite][device]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    // No tool on the head and a hot nozzle: INDX's guided step fetches its
    // own tool and settles the heater, so only its hint gates it.
    b.feed(suite_frame(suite_actions(), 2, -1));
    b.target_c = 210.0;

    auto device = b.get_device_actions();
    for (const char* id : {"calibrate_heater", "calibrate_fan", "cycle_all", "seat_by_hand"}) {
        const auto* a = find_action(device, id);
        REQUIRE(a != nullptr);
        CHECK(a->enabled);
    }
    // INDX's dialogs say what its step moves and run it, so the screen has
    // no guided flow of its own and sends the line that asks.
    CHECK(find_action(device, "calibrate_heater")->guided_flow.empty());
    CHECK(find_action(device, "calibrate_fan")->guided_flow.empty());
    CHECK(find_action(device, "cycle_all")->guided_flow == "indx_cycle_all");
    REQUIRE(b.execute_device_action("calibrate_heater", {}).success());
    REQUIRE(b.execute_device_action("calibrate_fan", {}).success());
    REQUIRE(b.execute_device_action("seat_by_hand", std::any(2)).success());
    CHECK(b.sent() == std::vector<std::string>{"INDX_CAL_HEATER", "INDX_CAL_FAN",
                                               "INDX_SEAT_TOOL_BY_HAND TOOL=2"});

    // An action this install can't run is left out, and so is its button.
    json actions = suite_actions();
    actions.erase("fan_cal");
    actions["heater_cal"]["allowed"] = false;
    actions["heater_cal"]["why"] = "Not while printing";
    b.feed(screen_frame({{"actions", actions}}));
    device = b.get_device_actions();
    CHECK(find_action(device, "calibrate_fan") == nullptr);
    const auto* heater = find_action(device, "calibrate_heater");
    REQUIRE(heater != nullptr);
    CHECK_FALSE(heater->enabled);
    CHECK(heater->disable_reason == "Not while printing");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: the seat fault's buttons send INDX's lines",
                 "[ams][indx][suite][recovery]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    b.feed(screen_frame({{"seat_suspect", 2}}));

    const auto err = b.current_error();
    REQUIRE(err.has_value());
    CHECK_THAT(err->detail, Catch::Matchers::ContainsSubstring("half seated"));
    REQUIRE(err->recovery_actions.size() == 2);
    CHECK(err->recovery_actions[0].gcode == "INDX_SEAT_TOOL_BY_HAND TOOL=2");
    // The button asks first, so the release skips INDX's own question.
    CHECK(err->recovery_actions[1].gcode == "INDX_RELEASE_TOOL_BY_HAND CONFIRM=1");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: the heat gate is INDX's hint, then the tool rule",
                 "[ams][indx][suite][heat]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    b.feed(suite_frame(actions, 2, 1));
    CHECK(b.nozzle_heat_blocked_reason().empty());

    actions["heat"]["allowed"] = false;
    actions["heat"]["why"] = "A tool change is running";
    b.feed(screen_frame({{"actions", actions}}));
    CHECK(b.nozzle_heat_blocked_reason() == "A tool change is running");

    // INDX's hint is silent while it doesn't know what is on the head (a
    // change a restart cut off), and HelixScreen's heating never meets INDX's
    // own heat rules: a no-hotend tool still refuses.
    actions["heat"]["allowed"] = true;
    actions["heat"]["why"] = nullptr;
    b.feed(screen_frame({{"actions", actions}}));
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", json::array({1})}}}});
    CHECK_THAT(b.nozzle_heat_blocked_reason(), Catch::Matchers::ContainsSubstring("no hotend"));
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: an older api_minor keeps the macro contract",
                 "[ams][indx][suite]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame(suite_actions(), /*api_minor=*/1));
    REQUIRE(b.change_tool(2).success());
    CHECK(b.sent().back() == "T2");
    CHECK(b.unload_is_manual());
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX Suite: a template with a placeholder we can't fill sends nothing",
                 "[ams][indx][suite]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["change"]["cmd"] = "_INDX_CHANGE_TOOL TOOL={tool} LANE={lane}";
    b.feed(suite_frame(actions));
    CHECK_FALSE(b.change_tool(2).success());
    CHECK(b.sent().empty());
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: each tool's spool is INDX_SET_SPOOL's record",
                 "[ams][indx][suite][lane_truth]") {
    test::RegisteredBackend<SuiteIndx> harness;
    SuiteIndx& b = *harness;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    b.feed(json{{"save_variables", {{"variables", {{"t0_spool", 7}, {"t1_spool", 0}}}}}});
    CHECK(b.get_slot_info(0).spoolman_id == 7);
    CHECK(b.get_slot_info(1).spoolman_id == 0);

    SlotInfo linked = b.get_slot_info(0);
    linked.spoolman_id = 42;
    test::edit_slot_as_user(b, 0, linked);
    REQUIRE_FALSE(b.sent().empty());
    CHECK(b.sent().back() == "INDX_SET_SPOOL TOOL=0 ID=42");

    // A tool INDX was never told about holds no spool, so a first link is written too.
    SlotInfo fresh = b.get_slot_info(2);
    fresh.spoolman_id = 9;
    test::edit_slot_as_user(b, 2, fresh);
    CHECK(b.sent().back() == "INDX_SET_SPOOL TOOL=2 ID=9");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: a nozzle target is INDX's heat line",
                 "[ams][indx][suite][heat]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    b.feed(suite_frame(actions, 2, /*active_tool=*/1));
    CHECK(b.nozzle_target_gcode("extruder", 214.6) == "INDX_SET_TEMP TARGET=215");

    // Off is never refused, and no other heater is INDX's.
    CHECK_FALSE(b.nozzle_target_gcode("extruder", 0.0).has_value());
    CHECK_FALSE(b.nozzle_target_gcode("heater_bed", 60.0).has_value());
    CHECK_FALSE(b.nozzle_target_gcode("extruder1", 210.0).has_value());

    // A template that names the tool gets the mounted one.
    actions["heat"]["cmd"] = "INDX_SET_TEMP TARGET={temp} TOOL={tool}";
    actions["heat"]["confirmed"] = "INDX_SET_TEMP TARGET={temp} TOOL={tool}";
    b.feed(screen_frame({{"actions", actions}}));
    CHECK(b.nozzle_target_gcode("extruder", 230.0) == "INDX_SET_TEMP TARGET=230 TOOL=1");

    // With the head empty there is no tool to fill in: an empty line sends nothing.
    b.feed(json{{"save_variables", {{"variables", {{"active_tool", -1}}}}}});
    CHECK(b.nozzle_target_gcode("extruder", 230.0) == std::string());

    // An install without the heat action heats with the plain heater command.
    actions.erase("heat");
    b.feed(screen_frame({{"actions", actions}}));
    CHECK_FALSE(b.nozzle_target_gcode("extruder", 230.0).has_value());
    CHECK(b.sent().empty());
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: an older api_minor heats with the heater command",
                 "[ams][indx][suite][heat]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame(suite_actions(), /*api_minor=*/1));
    CHECK_FALSE(b.nozzle_target_gcode("extruder", 210.0).has_value());
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: the heat gate reads INDX's hint for the mounted tool",
                 "[ams][indx][suite][heat]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["heat"]["tools"] = {{"2", {{"allowed", false}, {"why", "T2 has no heating"}}}};
    b.feed(suite_frame(actions, 2, /*active_tool=*/1));
    CHECK(b.nozzle_heat_blocked_reason().empty());
    b.feed(json{{"save_variables", {{"variables", {{"active_tool", 2}}}}}});
    CHECK(b.nozzle_heat_blocked_reason() == "T2 has no heating");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: up to 64 tools, the last one changed by number",
                 "[ams][indx][suite]") {
    test::RegisteredBackend<SuiteIndx> harness;
    SuiteIndx& b = *harness;
    b.set_discovery(discover(suite_objects(64), /*config_tools=*/64));
    b.feed(suite_frame());
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"tool_count", 64}}},
                {"save_variables", {{"variables", {{"t63_spool", 12}}}}}});
    REQUIRE(b.get_system_info().total_slots == 64);
    CHECK(b.get_slot_info(63).spoolman_id == 12);
    REQUIRE(b.change_tool(63).success());
    CHECK(b.sent().back() == "_INDX_CHANGE_TOOL TOOL=63");

    // A count past what the Suite counts is held at 64.
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"tool_count", 65}}}});
    CHECK(b.get_system_info().total_slots == 64);
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: setup, support bundle and status send INDX's lines",
                 "[ams][indx][suite][device]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["setup"] = action("INDX_SETUP");
    actions["support_bundle"] = action("INDX_BUNDLE", "INDX_BUNDLE");
    actions["status"] = action("INDX_STATE", "INDX_STATE");
    b.feed(suite_frame(actions));

    auto device = b.get_device_actions();
    const auto* setup = find_action(device, "indx_setup");
    REQUIRE(setup != nullptr);
    CHECK(setup->section == "setup");
    CHECK(setup->moves_machine);
    CHECK(setup->enabled);
    REQUIRE(find_action(device, "support_bundle") != nullptr);
    REQUIRE(find_action(device, "indx_status") != nullptr);
    REQUIRE(b.execute_device_action("indx_setup", {}).success());
    REQUIRE(b.execute_device_action("support_bundle", {}).success());
    REQUIRE(b.execute_device_action("indx_status", {}).success());
    CHECK(b.sent() == std::vector<std::string>{"INDX_SETUP", "INDX_BUNDLE", "INDX_STATE"});

    // INDX's hint greys the button and refuses it; a missing action has no
    // button, and nothing is sent for either.
    actions["setup"]["allowed"] = false;
    actions["setup"]["why"] = "Park the tool first";
    actions.erase("status");
    b.feed(screen_frame({{"actions", actions}}));
    device = b.get_device_actions();
    setup = find_action(device, "indx_setup");
    REQUIRE(setup != nullptr);
    CHECK_FALSE(setup->enabled);
    CHECK(setup->disable_reason == "Park the tool first");
    CHECK(find_action(device, "indx_status") == nullptr);
    CHECK_FALSE(b.execute_device_action("indx_setup", {}).success());
    CHECK_FALSE(b.execute_device_action("indx_status", {}).success());
    CHECK(b.sent().size() == 3);
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX Suite: a heat line without {temp}, or a target under a degree, "
                 "heats with the heater command",
                 "[ams][indx][suite][heat]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["heat"] = action("INDX_HEAT_ON", "INDX_HEAT_ON");
    b.feed(suite_frame(actions, 2, /*active_tool=*/1));
    CHECK_FALSE(b.nozzle_target_gcode("extruder", 215.0).has_value());

    // Only the line that is sent counts: here the confirmed one carries {temp}.
    actions["heat"] = action("INDX_HEAT_ON", "INDX_SET_TEMP TARGET={temp}");
    b.feed(screen_frame({{"actions", actions}}));
    CHECK(b.nozzle_target_gcode("extruder", 215.0) == "INDX_SET_TEMP TARGET=215");

    CHECK_FALSE(b.nozzle_target_gcode("extruder", 0.4).has_value());
    CHECK(b.nozzle_target_gcode("extruder", 0.6) == "INDX_SET_TEMP TARGET=1");
}

namespace {

class PrintingSuiteIndx : public SuiteIndx {
  public:
    bool printing = false;

  protected:
    [[nodiscard]] bool print_holds_printer() const override {
        return printing;
    }
};

} // namespace

TEST_CASE_METHOD(IndxFixture, "INDX Suite: no support bundle while a print holds the printer",
                 "[ams][indx][suite][device]") {
    PrintingSuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["support_bundle"] = action("INDX_BUNDLE", "INDX_BUNDLE");
    actions["status"] = action("INDX_STATE", "INDX_STATE");
    b.feed(suite_frame(actions));
    b.printing = true;

    const auto device = b.get_device_actions();
    const auto* bundle = find_action(device, "support_bundle");
    REQUIRE(bundle != nullptr);
    CHECK_FALSE(bundle->enabled);
    CHECK_FALSE(b.execute_device_action("support_bundle", {}).success());
    // The status report reads only; it runs mid-print.
    CHECK(find_action(device, "indx_status")->enabled);
    REQUIRE(b.execute_device_action("indx_status", {}).success());
    CHECK(b.sent() == std::vector<std::string>{"INDX_STATE"});
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: an offset INDX clears leaves the offsets list",
                 "[ams][indx][suite]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    const json saved = json::array(
        {{{"x", 0.0}, {"y", 0.0}, {"z", 0.0}}, {{"x", 0.12}, {"y", -0.05}, {"z", 0.03}}});
    b.feed(screen_frame({{"offsets", saved}, {"global_z_offset", 0.1}}));
    auto row = [&b]() {
        for (const auto& a : b.get_device_actions()) {
            if (a.id == "tool_offset" && a.tool_index == 1) {
                return std::any_cast<std::string>(a.current_value);
            }
        }
        return std::string("missing");
    };
    CHECK(row() == "X 0.120  Y -0.050  Z 0.030 mm");

    // A frame stating an api this module does not read is not read.
    const json cleared = json::array({{{"x", 0.0}, {"y", 0.0}, {"z", 0.0}}, nullptr});
    b.feed(json{{"indx_api", {{"api", 2}, {"screen", {{"offsets", cleared}}}}}});
    CHECK(row() == "X 0.120  Y -0.050  Z 0.030 mm");

    b.feed(json{{"indx_api",
                 {{"api", 1}, {"screen", {{"offsets", cleared}, {"global_z_offset", nullptr}}}}}});
    CHECK(row() == "-");
    const auto device = b.get_device_actions();
    const auto* global = find_action(device, "global_z_offset");
    REQUIRE(global != nullptr);
    CHECK(std::any_cast<std::string>(global->current_value) == "-");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: each tool shows the material and color INDX records",
                 "[ams][indx][suite][lane_truth]") {
    test::RegisteredBackend<SuiteIndx> harness;
    SuiteIndx& b = *harness;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    json tools = tool_records();
    tools[1]["material"] = "PETG";
    tools[1]["color"] = "1e88e5";
    b.feed(json{{"indx_api", {{"tools", tools}}},
                {"save_variables", {{"variables", {{"t1_spool", 7}}}}}});
    CHECK(b.get_slot_info(1).material == "PETG");
    CHECK((b.get_slot_info(1).color_rgb & 0xFFFFFFu) == 0x1E88E5u);
    CHECK(b.get_slot_info(1).spoolman_id == 7);

    // A later record keeps the spool INDX links, and the reverse.
    tools[1]["material"] = "ABS";
    b.feed(json{{"indx_api", {{"tools", tools}}}});
    CHECK(b.get_slot_info(1).material == "ABS");
    CHECK(b.get_slot_info(1).spoolman_id == 7);
    b.feed(json{{"save_variables", {{"variables", {{"t1_spool", 9}}}}}});
    CHECK(b.get_slot_info(1).spoolman_id == 9);
    CHECK(b.get_slot_info(1).material == "ABS");
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: a material or color edit is recorded in INDX",
                 "[ams][indx][suite][commands]") {
    test::RegisteredBackend<SuiteIndx> harness;
    SuiteIndx& b = *harness;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    json tools = tool_records();
    tools[0]["material"] = "PLA";
    b.feed(json{
        {"indx_api", {{"tools", tools}}},
        {"gcode_macro LOAD_FILAMENT",
         {{"filament_presets", {{"PETG", {{"temp", 240}, {"density", 1.27}, {"hc", 1.3}}}}}}}});

    // A preset INDX knows: its own spelling, no temperature.
    SlotInfo petg = b.get_slot_info(1);
    petg.material = "petg";
    petg.color_rgb = 0x1E88E5u;
    test::edit_slot_as_user(b, 1, petg);
    REQUIRE_FALSE(b.sent().empty());
    CHECK(b.sent().back() == "INDX_SET_MATERIAL TOOL=1 TYPE=PETG COLOR=1e88e5");

    // Any other material goes upper-cased, with the spool's temperature.
    SlotInfo pvb = b.get_slot_info(2);
    pvb.material = "Pvb";
    pvb.color_rgb = 0x00FF00u;
    pvb.nozzle_temp_min = 200;
    pvb.nozzle_temp_max = 220;
    test::edit_slot_as_user(b, 2, pvb);
    CHECK(b.sent().back() == "INDX_SET_MATERIAL TOOL=2 TYPE=PVB COLOR=00ff00 TEMP=210");

    // A material INDX cannot take on one line: the edit is saved, INDX's
    // record of the tool is not written, and the result says so.
    const size_t before = b.sent().size();
    SlotInfo spaced = b.get_slot_info(3);
    spaced.material = "Wood Fill";
    spaced.brand = "Polymaker";
    const AmsError partial = test::apply_edit(b, 3, spaced);
    CHECK_FALSE(partial.success());
    CHECK(partial.partially_applied);
    // The same partial save the other backends report for a material they
    // cannot send, so the QR and edit paths say the rest was saved.
    const AmsError not_sendable =
        AmsErrorHelper::material_not_sendable(spaced.material, /*rest_saved=*/true);
    CHECK(partial.result == not_sendable.result);
    CHECK(partial.user_msg == not_sendable.user_msg);
    CHECK(b.get_slot_info(3).brand == "Polymaker");
    CHECK(b.sent().size() == before);

    // An edit that leaves material and color as they were, or clears the
    // material, records nothing in INDX.
    SlotInfo same = b.get_slot_info(1);
    same.brand = "Polymaker";
    REQUIRE(test::apply_edit(b, 1, same).success());
    SlotInfo cleared = b.get_slot_info(0);
    REQUIRE(cleared.material == "PLA");
    cleared.material.clear();
    REQUIRE(test::apply_edit(b, 0, cleared).success());
    CHECK(b.sent().size() == before);
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX Suite: INDX_SET_MATERIAL only with the screen API and the macro",
                 "[ams][indx][suite][commands]") {
    // INDX Macros: no screen API, so the edit stays HelixScreen's.
    SuiteIndx macros;
    macros.set_discovery(discover(suite_objects()));
    macros.feed(suite_frame(suite_actions(), /*api_minor=*/1));
    SlotInfo edit = macros.get_slot_info(1);
    edit.material = "PLA";
    edit.color_rgb = 0xFF0000u;
    REQUIRE(test::apply_edit(macros, 1, edit).success());
    for (const auto& line : macros.sent()) {
        CHECK_THAT(line, !Catch::Matchers::StartsWith("INDX_SET_MATERIAL"));
    }

    // A Suite without the macro.
    json objects = suite_objects();
    objects.erase(std::find(objects.begin(), objects.end(), "gcode_macro INDX_SET_MATERIAL"));
    SuiteIndx bare;
    bare.set_discovery(discover(objects));
    bare.feed(suite_frame());
    REQUIRE(test::apply_edit(bare, 1, edit).success());
    for (const auto& line : bare.sent()) {
        CHECK_THAT(line, !Catch::Matchers::StartsWith("INDX_SET_MATERIAL"));
    }
}

TEST_CASE_METHOD(IndxFixture, "INDX Suite: a tool INDX marks for attention is a fault in its words",
                 "[ams][indx][suite][fault]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    json actions = suite_actions();
    actions["change"]["allowed"] = false;
    actions["change"]["why"] = "A tool change was cut off: check the head first.";
    b.feed(suite_frame(actions, 2, /*active_tool=*/2));
    CHECK_FALSE(b.current_error().has_value());

    json tools = tool_records();
    tools[2]["state"] = "attention";
    b.feed(json{{"indx_api", {{"tools", tools}}}});
    CHECK(b.get_current_action() == AmsAction::ERROR);
    const auto err = b.current_error();
    REQUIRE(err.has_value());
    CHECK(err->detail == "A tool change was cut off: check the head first.");
    // Seat it or release it: the same two buttons as a half-seated tool, for this one.
    REQUIRE(err->recovery_actions.size() == 2);
    CHECK(err->recovery_actions[0].gcode == "INDX_SEAT_TOOL_BY_HAND TOOL=2");
    CHECK(err->recovery_actions[1].gcode == "INDX_RELEASE_TOOL_BY_HAND CONFIRM=1");

    // A frozen tool is normal after a cold pickup, never a fault.
    tools[2]["state"] = "frozen";
    b.feed(json{{"indx_api", {{"tools", tools}}}});
    CHECK_FALSE(b.current_error().has_value());
    CHECK(b.get_current_action() != AmsAction::ERROR);
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX Suite: a stop stands as a fault in INDX's words until it is past",
                 "[ams][indx][suite][fault]") {
    SuiteIndx b;
    b.set_discovery(discover(suite_objects()));
    b.feed(suite_frame());
    b.feed(json{{"indx_api", {{"stop", nullptr}}}});
    CHECK_FALSE(b.current_error().has_value());

    b.feed(json{{"indx_api", {{"stop", stop_record("T1 did not seat", 100.0)}}}});
    auto err = b.current_error();
    REQUIRE(err.has_value());
    CHECK(err->detail == "T1 did not seat");
    CHECK(err->raw_detail == "T1 did not seat");
    // Not a tool fault: no ERROR action of its own, the pause presents it.
    CHECK(b.get_current_action() != AmsAction::ERROR);

    SECTION("the tool on the head changes") {
        b.feed(json{{"save_variables", {{"variables", {{"active_tool", 2}}}}}});
        CHECK_FALSE(b.current_error().has_value());
    }
    SECTION("a later pickup passes its check") {
        b.feed(json{{"indx_api", {{"last_pickup", {{"tool", 1}, {"ok", false}}}}}});
        CHECK(b.current_error().has_value());
        b.feed(json{{"indx_api", {{"last_pickup", {{"tool", 1}, {"ok", true}}}}}});
        CHECK_FALSE(b.current_error().has_value());
    }
    SECTION("a print starts or ends") {
        b.feed(json{{"indx_api", {{"screen", {{"printing", false}}}}}});
        CHECK(b.current_error().has_value());
        b.feed(json{{"indx_api", {{"screen", {{"printing", true}}}}}});
        CHECK_FALSE(b.current_error().has_value());
    }
    SECTION("an extension's stop names it") {
        b.feed(json{{"indx_api", {{"stop", stop_record("lane jammed", 200.0, "AFC")}}}});
        err = b.current_error();
        REQUIRE(err.has_value());
        CHECK(err->detail == "AFC: lane jammed");
    }
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX Suite: a stop already recorded on connect stands only while paused",
                 "[ams][indx][suite][fault]") {
    SuiteIndx idle;
    idle.set_discovery(discover(suite_objects()));
    idle.feed(suite_frame());
    idle.feed(json{{"indx_api", {{"stop", stop_record("T1 did not seat", 100.0)}}}});
    CHECK_FALSE(idle.current_error().has_value());

    SECTION("the pause read after the frame that carried it") {
        idle.paused = true;
        const auto err = idle.current_error();
        REQUIRE(err.has_value());
        CHECK(err->detail == "T1 did not seat");
    }
    SECTION("a later frame read while not paused retires it") {
        idle.feed(screen_frame({{"latch", "locked"}}));
        idle.paused = true;
        CHECK_FALSE(idle.current_error().has_value());
    }

    SuiteIndx held;
    held.paused = true;
    held.set_discovery(discover(suite_objects()));
    held.feed(suite_frame());
    held.feed(json{{"indx_api", {{"stop", stop_record("T1 did not seat", 100.0)}}}});
    const auto err = held.current_error();
    REQUIRE(err.has_value());
    CHECK(err->detail == "T1 did not seat");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "INDX Suite: a stop that lands after the pause raises its dialog",
                 "[ams][indx][suite][fault][ams-bridge]") {
    IndxFixture cache_reset;
    fault_surface_correlation::clear_for_test();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    ams.set_action(AmsAction::IDLE);
    test::set_wire_state(state(), PrintJobState::PRINTING);
    state().print_state().set_print_stop_reason("");
    auto owned = std::make_unique<SuiteIndx>();
    SuiteIndx* b = owned.get();
    ams.set_backend(std::move(owned));
    b->set_discovery(discover(suite_objects()));
    b->feed(suite_frame());
    b->feed(json{{"indx_api", {{"stop", nullptr}}}});
    const auto pump = [this] {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    };
    pump();

    helix::ui::RecoveryModalPresenter presenter(nullptr);
    AmsErrorBridge bridge(presenter);
    bridge.start();

    // The pause and its reason reach the screen before INDX's stop record.
    b->paused = true;
    test::set_wire_state(state(), PrintJobState::PAUSED);
    pump();
    state().print_state().set_print_stop_reason("T1 did not seat");
    pump();
    REQUIRE_FALSE(presenter.is_visible());

    b->feed(json{{"indx_api", {{"stop", stop_record("T1 did not seat", 100.0)}}}});
    pump();
    CHECK(presenter.is_visible());
    CHECK(RecoveryModalPresenterTestAccess::shown_detail(presenter) == "T1 did not seat");

    presenter.dismiss();
    ams.set_backend(nullptr);
    test::set_wire_state(state(), PrintJobState::STANDBY);
    state().print_state().set_print_stop_reason("");
    pump();
}
