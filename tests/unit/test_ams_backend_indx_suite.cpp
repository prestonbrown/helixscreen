// SPDX-License-Identifier: GPL-3.0-or-later

// AmsBackendIndx on the INDX Suite: printer.indx_api.screen (API 1.2) names
// the command for each action and hints whether it would run. Shapes from
// Bondtech's extension API notes (docs/extension-api-changes.md, beta 12.1).
// Gcode is captured, never sent.

#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/seeded_override.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "filament_op_dispatch.h"
#include "macro_param_cache.h"
#include "printer_discovery.h"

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

  protected:
    [[nodiscard]] double nozzle_target_c() const override {
        return target_c;
    }
};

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

TEST_CASE_METHOD(IndxFixture, "INDX Suite: up to 12 tools, the last one changed by number",
                 "[ams][indx][suite]") {
    test::RegisteredBackend<SuiteIndx> harness;
    SuiteIndx& b = *harness;
    b.set_discovery(discover(suite_objects(12), /*config_tools=*/12));
    b.feed(suite_frame());
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"tool_count", 12}}},
                {"save_variables", {{"variables", {{"t11_spool", 12}}}}}});
    REQUIRE(b.get_system_info().total_slots == 12);
    CHECK(b.get_slot_info(11).spoolman_id == 12);
    REQUIRE(b.change_tool(11).success());
    CHECK(b.sent().back() == "_INDX_CHANGE_TOOL TOOL=11");

    // A count past what the panel shows readably is held at 12.
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"tool_count", 64}}}});
    CHECK(b.get_system_info().total_slots == 12);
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
