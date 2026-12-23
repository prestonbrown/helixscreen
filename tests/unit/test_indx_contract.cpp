// SPDX-License-Identifier: GPL-3.0-or-later

// Synthetic fixtures built from the shapes in Bondtech's upstream macros
// (BondtechAB/INDX macros/indx.cfg, indx-tc-macros.cfg, indx-cal.cfg).

#include "ams_types.h" // ams_type_from_string, is_tool_changer
#include "display_numbering.h"
#include "indx_contract.h"
#include "macro_param_cache.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

/// The objects a stock INDX printer lists, with @p tools T<n> macros.
json indx_objects(int tools = 4) {
    json objects = json::array(
        {"indx", "save_variables", "extruder", "heater_bed", "toolhead", "gcode_move", "configfile",
         "load_cell_probe", "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
         "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL", "gcode_macro LOAD_FILAMENT",
         "gcode_macro SET_TOOL_FILAMENT", "gcode_macro TOOL_STATUS"});
    for (int i = 0; i < tools; ++i) {
        objects.push_back("gcode_macro T" + std::to_string(i));
    }
    return objects;
}

json without(json objects, const std::string& name) {
    json out = json::array();
    for (const auto& o : objects) {
        if (o.get<std::string>() != name) {
            out.push_back(o);
        }
    }
    return out;
}

PrinterDiscovery discover(const json& objects, const json& config = json::object()) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    if (!config.empty()) {
        hw.parse_config_keys(config);
        MacroParamCache::instance().populate_from_configfile(config, hw.macros());
    }
    return hw;
}

/// MacroParamCache is process-wide: a case that fills it empties it again.
struct CacheReset {
    ~CacheReset() {
        MacroParamCache::instance().clear();
    }
};

} // namespace

// Detection

TEST_CASE("INDX: which printers get the INDX backend", "[ams][indx][detect]") {
    CacheReset reset;
    json with_mmu = indx_objects();
    with_mmu.push_back("mmu");
    const struct {
        const char* name;
        json objects;
        json config;
        AmsType type;
    } rows[] = {
        {"the indx object alone", indx_objects(), json::object(), AmsType::INDX},
        // Kalico's [indx] may not list as an object; the configfile section is the only
        // signal then, and it arrives after parse_objects() registered.
        {"a config section after objects found nothing", without(indx_objects(), "indx"),
         json{{"indx", {{"mcu", "indxmcu"}}}}, AmsType::INDX},
        {"the macros without the [indx] module", without(indx_objects(), "indx"),
         json{{"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", "4"}}}}, AmsType::NONE},
        {"a real MMU keeps its backend", with_mmu, json::object(), AmsType::HAPPY_HARE},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto hw = discover(row.objects, row.config);
        CHECK(hw.mmu_type() == row.type);
        if (row.type == AmsType::NONE) {
            CHECK_FALSE(indx::present(hw));
            CHECK(hw.detected_ams_systems().empty());
        } else if (row.type == AmsType::INDX) {
            CHECK(indx::present(hw));
            REQUIRE(hw.detected_ams_systems().size() == 1);
            CHECK(hw.detected_ams_systems()[0].type == AmsType::INDX);
        }
    }

    // A rediscovery forgets an INDX that is gone.
    auto hw = discover(indx_objects());
    REQUIRE(indx::present(hw));
    REQUIRE(hw.has_save_variables());
    hw.parse_objects(json::array({"extruder", "heater_bed"}));
    CHECK_FALSE(indx::present(hw));
    CHECK_FALSE(hw.has_save_variables());
    CHECK(hw.mmu_type() == AmsType::NONE);
}

// Contract

TEST_CASE("INDX: each missing required object is named", "[ams][indx][contract]") {
    const std::vector<std::string> required = {"save_variables", "gcode_macro TOOL_POSITIONS",
                                               "gcode_macro _TOOLCHANGE_VARS",
                                               "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"};
    for (const auto& name : required) {
        DYNAMIC_SECTION("missing " << name) {
            auto contract = indx::check_contract(discover(without(indx_objects(), name)));
            CHECK_FALSE(contract.recognized);
            REQUIRE(contract.missing.size() == 1);
            CHECK(contract.missing[0] == name);
        }
    }
}

TEST_CASE("INDX: subscriptions name the contract objects in their configured case",
          "[ams][indx][contract]") {
    json objects = without(indx_objects(2), "gcode_macro TOOL_POSITIONS");
    objects.push_back("gcode_macro Tool_Positions");
    auto subs = indx::required_status_objects(discover(objects));
    CHECK(subs["save_variables"] == json::array({"variables"}));
    REQUIRE(subs.contains("gcode_macro Tool_Positions"));
    CHECK(subs.contains("gcode_macro _TOOLCHANGE_VARS"));
    CHECK(subs.contains("gcode_macro LOAD_FILAMENT"));
    CHECK(subs.contains("gcode_macro T0"));
    CHECK(subs.contains("gcode_macro T1"));

    CHECK(indx::required_status_objects(discover(json::array({"extruder", "save_variables"})))
              .empty());
}

// Commands

TEST_CASE("INDX: change sends T<n> when the macro exists, else CHANGE_TOOL",
          "[ams][indx][commands]") {
    const auto change = [](const helix::PrinterDiscovery& hw, int tool) {
        return indx::change_tool_gcode(indx::has_tool_macro(hw, tool), tool);
    };
    auto with_t = discover(indx_objects(4));
    CHECK(change(with_t, 2) == "T2");

    auto no_t = discover(without(indx_objects(4), "gcode_macro T2"));
    CHECK(change(no_t, 2) == "CHANGE_TOOL TOOL=2");
    CHECK(change(no_t, 1) == "T1");
    CHECK(indx::park_gcode() == "PARK_TOOL");
}

// Phase-3 device actions

TEST_CASE("INDX contract: recovery and calibration commands", "[ams][indx][contract]") {
    CHECK(indx::manual_seat_gcode(3) == "MANUAL_TOOL_SEAT TOOL=3");
    CHECK(indx::manual_remove_gcode() == "MANUAL_TOOL_REMOVE");
    CHECK(indx::cycle_all_gcode() == "TC_CYCLE_ALL");
    CHECK(indx::calibration_gcode(indx::HeaterCalibration::Heater) == "INDX_CALIBRATE");
    CHECK(indx::calibration_gcode(indx::HeaterCalibration::Fan) == "INDX_FAN_CALIBRATE");
}

TEST_CASE("INDX contract: tools are named the app's way", "[ams][indx][contract]") {
    CHECK(indx::tool_text(2) == "Tool 3 (T2)");
    CHECK(indx::tool_text(2) == helix::ui::tool_label_in_form(
                                    helix::ui::LaneNoun::Tool, helix::ui::ToolNumberStyle::Physical,
                                    helix::ui::tool_label(2), 2, helix::ui::ToolLabelForm::Full));
    CHECK_THAT(indx::seat_confirm_message(2), Catch::Matchers::ContainsSubstring("Tool 3 (T2)"));
    CHECK_THAT(indx::remove_confirm_message(2), Catch::Matchers::ContainsSubstring("Tool 3 (T2)"));

    json seat = indx_objects();
    seat.push_back("gcode_macro MANUAL_TOOL_SEAT");
    CHECK(indx::supports_seat_by_hand(discover(seat)));
    CHECK_FALSE(indx::supports_seat_by_hand(discover(indx_objects())));

    json toolchanger = json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1",
                                    "save_variables", "gcode_macro MANUAL_TOOL_SEAT"});
    CHECK_FALSE(indx::supports_seat_by_hand(discover(toolchanger)));
}

// The INDX Suite's screen API (indx_api.screen, API 1.2)

namespace {

json screen_status(const json& screen, int api = 1, int api_minor = 2) {
    return {{"indx_api", {{"api", api}, {"api_minor", api_minor}, {"screen", screen}}}};
}

} // namespace

TEST_CASE("INDX screen: actions, their hints and the screen fields are read",
          "[ams][indx][suite][status]") {
    const json screen = {
        {"seat_suspect", 2},
        {"latch", "open"},
        {"speed_mode", "Sport"},
        {"speed_modes", {"stealth", "Race"}},
        {"toolchange_count", 41},
        {"actions",
         {{"change",
           {{"cmd", "T{tool}"},
            {"confirmed", "T{tool}"},
            {"allowed", true},
            {"why", nullptr},
            {"per_tool", true},
            {"tools", {{"3", {{"allowed", false}, {"why", "Dock 4 is not measured"}}}}}}},
          {"seat_by_hand", {{"cmd", "INDX_SEAT_TOOL_BY_HAND TOOL={tool}"}, {"confirmed", nullptr}}},
          {"speed", {{"cmd", "MODE_{mode}"}, {"modes", {{"Race", {{"allowed", false}}}}}}},
          {"broken", {{"confirmed", "X"}}}}}};
    // save_variables says otherwise in the same frame: the screen wins.
    json status = screen_status(screen);
    status["save_variables"] = {{"variables", {{"seat_suspect", -1}, {"toolchange_count", 7}}}};
    const auto r = indx::read_status(status);
    REQUIRE(r.has_value());
    CHECK(r->api == 1);
    CHECK(r->api_minor == 2);
    CHECK(r->seat_suspect == 2);
    CHECK(r->toolchange_count == 41);
    CHECK(r->toolhead_state == 2);
    CHECK(r->speed_mode == "Sport");
    CHECK(r->speed_modes == std::vector<std::string>{"stealth", "race"});
    REQUIRE(r->actions.has_value());
    CHECK(r->actions->count("broken") == 0); // no cmd, nothing to send

    REQUIRE(indx::screen_api(*r));
    const auto* change = indx::screen_action(*r, indx::Op::Change);
    REQUIRE(change != nullptr);
    CHECK(indx::hint_for_tool(*change, 3) == indx::ActionHint{false, "Dock 4 is not measured"});
    CHECK(indx::hint_for_tool(*change, 1).allowed);
    const auto* seat = indx::screen_action(*r, indx::Op::SeatByHand);
    REQUIRE(seat != nullptr);
    CHECK_FALSE(seat->confirmed.has_value());
    const auto* speed = indx::screen_action(*r, indx::Op::Speed);
    REQUIRE(speed != nullptr);
    CHECK_FALSE(indx::hint_for_mode(*speed, "RACE").allowed);
    CHECK(indx::hint_reason(indx::hint_for_mode(*speed, "race")) == "Not available now");
    CHECK(indx::screen_action(*r, indx::Op::Unload) == nullptr);
    CHECK_FALSE(indx::offers(*r, indx::Op::Unload, true));
}

TEST_CASE("INDX: a tool's spool is read from save_variables t<n>_spool",
          "[ams][indx][status][spool]") {
    const json vars = {{"t0_spool", 12}, {"t3_spool", 0}, {"t1__spool_id", 5}, {"tx_spool", 4}};
    const auto r = indx::read_status(json{{"save_variables", {{"variables", vars}}}});
    REQUIRE(r.has_value());
    CHECK(r->tool_spool_ids == std::map<int, int>{{0, 12}, {3, 0}});
    CHECK(indx::set_spool_gcode(2, 42) == "INDX_SET_SPOOL TOOL=2 ID=42");
    CHECK(indx::set_spool_gcode(2, -1) == "INDX_SET_SPOOL TOOL=2 ID=0");
}

TEST_CASE("INDX Suite: indx_api.tools is INDX's record of each tool",
          "[ams][indx][suite][status]") {
    const json frame = {{"indx_api",
                         {{"tools",
                           {{{"state", "on_head"}, {"material", "PETG"}, {"color", "1e88e5"}},
                            {{"state", "docked"}, {"material", nullptr}, {"color", nullptr}},
                            {{"state", "attention"}, {"material", "PLA"}, {"color", "#ff0000"}},
                            {{"state", "frozen"}, {"material", "ABS"}, {"color", "fff"}}}}}}};
    const auto r = indx::read_status(frame);
    REQUIRE(r.has_value());
    REQUIRE(r->tools.has_value());
    REQUIRE(r->tools->size() == 4);
    CHECK((*r->tools)[0].state == "on_head");
    CHECK((*r->tools)[0].material == "PETG");
    CHECK((*r->tools)[0].color_rgb == 0x1E88E5u);
    // Null is a tool INDX records empty.
    CHECK((*r->tools)[1].material.empty());
    CHECK_FALSE((*r->tools)[1].color_rgb.has_value());
    // INDX keeps six hex digits and nothing else: any other shape records no color.
    CHECK_FALSE((*r->tools)[2].color_rgb.has_value());
    CHECK_FALSE((*r->tools)[3].color_rgb.has_value());
    CHECK((*r->tools)[3].state == "frozen");

    // A frame without the key is no news; one with it replaces the list.
    indx::Reading held = *r;
    indx::merge(held, *indx::read_status(json{{"indx_api", {{"api", 1}}}}));
    CHECK(held.tools == r->tools);
    indx::merge(held, *indx::read_status(json{{"indx_api", {{"tools", json::array()}}}}));
    REQUIRE(held.tools.has_value());
    CHECK(held.tools->empty());
}

TEST_CASE("INDX Suite: indx_api.stop, last_pickup and last_park", "[ams][indx][suite][status]") {
    const json frame = {
        {"indx_api",
         {{"stop",
           {{"reason", "T2 did not seat"},
            {"source", "indx"},
            {"check", "seat"},
            {"tool", nullptr},
            {"time", 1765000123.5}}},
          {"last_pickup", {{"tool", 2}, {"ok", false}, {"seat_g", 212.0}, {"reason", "seat low"}}},
          {"last_park", {{"tool", 1}, {"change_g", 512.3}, {"ok", true}}}}}};
    const auto r = indx::read_status(frame);
    REQUIRE(r.has_value());
    REQUIRE(r->stop.has_value());
    CHECK(r->stop->reason == "T2 did not seat");
    CHECK(r->stop->source == "indx");
    CHECK(r->stop->check == "seat");
    CHECK(r->stop->tool == -1); // INDX did not know the tool on the head
    CHECK(r->stop->time == 1765000123.5);
    CHECK_FALSE(r->stop->none());
    REQUIRE(r->last_pickup.has_value());
    CHECK(r->last_pickup->tool == 2);
    CHECK_FALSE(r->last_pickup->ok);
    CHECK(r->last_pickup->reason == "seat low");
    REQUIRE(r->last_park.has_value());
    CHECK(r->last_park->tool == 1);
    CHECK(r->last_park->ok);

    // Null: no stop since Klipper started, no check yet.
    const auto none =
        indx::read_status(json{{"indx_api", {{"stop", nullptr}, {"last_pickup", nullptr}}}});
    REQUIRE(none.has_value());
    REQUIRE(none->stop.has_value());
    CHECK(none->stop->none());
    REQUIRE(none->last_pickup.has_value());
    CHECK(none->last_pickup->tool == -1);
}

TEST_CASE("INDX Suite: a partial update carries speed modes, last pickup and printing",
          "[ams][indx][suite][status]") {
    indx::Reading held;
    indx::Reading update;
    update.speed_modes = std::vector<std::string>{"race"};
    update.last_pickup.emplace().tool = 2;
    update.printing = true;
    indx::merge(held, update);
    CHECK(held.speed_modes == std::vector<std::string>{"race"});
    REQUIRE(held.last_pickup.has_value());
    CHECK(held.last_pickup->tool == 2);
    CHECK(held.printing == true);
}

TEST_CASE("INDX Suite: the fault tool is the half-seated one, else one INDX marks for attention",
          "[ams][indx][suite][fault]") {
    indx::Reading r;
    CHECK(indx::fault_tool(r) == -1);
    CHECK(indx::fault_reason(r).empty());

    r.tools = std::vector<indx::ToolRecord>(4);
    (*r.tools)[0].state = "frozen"; // normal after a cold pickup: no fault
    (*r.tools)[2].state = "attention";
    CHECK(indx::fault_tool(r) == 2);
    // Without INDX's own sentence, ours names the tool.
    CHECK_THAT(indx::fault_reason(r), Catch::Matchers::ContainsSubstring(indx::tool_text(2)));

    // INDX's refusal of a change is its own words for it.
    r.api = 1;
    r.api_minor = 2;
    indx::ScreenAction change;
    change.cmd = "T{tool}";
    change.hint = {false, "A tool change was cut off: check the head first."};
    r.actions = std::map<std::string, indx::ScreenAction>{{"change", change}};
    CHECK(indx::fault_reason(r) == "A tool change was cut off: check the head first.");

    // A half-seated tool wins, in the seat fault's words.
    r.seat_suspect = 1;
    CHECK(indx::fault_tool(r) == 1);
    CHECK(indx::fault_reason(r) == indx::seat_fault_reason(r));
}

TEST_CASE("INDX Suite: INDX_SET_MATERIAL records a type, a color and a temperature",
          "[ams][indx][suite][commands]") {
    CHECK(indx::set_material_gcode(2, "PETG", 0x1E88E5u, std::nullopt) ==
          "INDX_SET_MATERIAL TOOL=2 TYPE=PETG COLOR=1e88e5");
    CHECK(indx::set_material_gcode(0, "PLA", 0x00000Au, 215) ==
          "INDX_SET_MATERIAL TOOL=0 TYPE=PLA COLOR=00000a TEMP=215");
    CHECK(indx::set_material_gcode(5, "PVB", std::nullopt, std::nullopt) ==
          "INDX_SET_MATERIAL TOOL=5 TYPE=PVB");
}

TEST_CASE("INDX contract: speed modes round-trip", "[ams][indx][contract]") {
    CHECK(indx::parse_speed_mode("normal") == indx::SpeedMode::Normal);
    CHECK(indx::parse_speed_mode("SPORT") == indx::SpeedMode::Sport);
    CHECK(indx::parse_speed_mode("Stealth") == indx::SpeedMode::Stealth);
    CHECK_FALSE(indx::parse_speed_mode("ludicrous").has_value());
    CHECK_FALSE(indx::parse_speed_mode("").has_value());
    for (auto mode : indx::kSpeedModes) {
        CHECK(indx::parse_speed_mode(indx::speed_mode_option(mode)) == mode);
    }
    CHECK(std::string(indx::speed_mode_option(indx::SpeedMode::Stealth)) == "Stealth");
    CHECK(indx::speed_mode_gcode(indx::SpeedMode::Sport) == "MODE_SPORT");
    CHECK(indx::speed_mode_gcode(indx::SpeedMode::Normal) == "MODE_NORMAL");
    CHECK(indx::speed_mode_gcode(indx::SpeedMode::Stealth) == "MODE_STEALTH");
}

TEST_CASE("INDX contract: filament model command", "[ams][indx][contract]") {
    CHECK(indx::set_tool_filament_gcode(2, {240, 1.27f, 1.30f}) ==
          "SET_TOOL_FILAMENT TOOL=2 DENSITY=1.270 HEAT_CAPACITY=1.300");
    std::map<std::string, indx::FilamentPreset> presets = {{"PLA", {210, 1.24f, 1.8f}},
                                                           {"PETG", {240, 1.27f, 1.3f}}};
    CHECK(indx::preset_for_material("petg", presets) == std::optional<std::string>("PETG"));
    CHECK(indx::preset_for_material("PLA+", presets) == std::optional<std::string>("PLA"));
    CHECK_FALSE(indx::preset_for_material("Nylon; G28", presets).has_value());
    CHECK_FALSE(indx::preset_for_material("", presets).has_value());
    CHECK_FALSE(indx::preset_for_material("Xenomat-9", presets).has_value());
}
