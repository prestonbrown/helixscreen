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

TEST_CASE("INDX: the indx object alone registers the backend", "[ams][indx][detect]") {
    auto hw = discover(indx_objects());
    CHECK(indx::present(hw));
    CHECK(hw.mmu_type() == AmsType::INDX);
    REQUIRE(hw.detected_ams_systems().size() == 1);
    CHECK(hw.detected_ams_systems()[0].type == AmsType::INDX);
}

TEST_CASE("INDX: an [indx] config section registers the backend after objects found nothing",
          "[ams][indx][detect]") {
    // Kalico's [indx] may not list as an object; the configfile section is
    // the only signal then, and it arrives after parse_objects() registered.
    PrinterDiscovery hw;
    hw.parse_objects(without(indx_objects(), "indx"));
    REQUIRE(hw.mmu_type() == AmsType::NONE);
    hw.parse_config_keys(json{{"indx", {{"mcu", "indxmcu"}}}});
    CHECK(indx::present(hw));
    CHECK(hw.mmu_type() == AmsType::INDX);
    REQUIRE(hw.detected_ams_systems().size() == 1);
    CHECK(hw.detected_ams_systems()[0].type == AmsType::INDX);
}

TEST_CASE("INDX: the tool count is read from the config section in any case",
          "[ams][indx][detect]") {
    CacheReset reset;
    CHECK(indx::config_tool_count() == 0);
    auto hw = discover(indx_objects(),
                       json{{"gcode_macro tool_positions", {{"variable_tool_count", "3"}}}});
    CHECK(indx::config_tool_count() == 3);
    discover(indx_objects(), json{{"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", "12"}}}});
    CHECK(indx::config_tool_count() == 12);
    discover(indx_objects(), json{{"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", "64"}}}});
    CHECK(indx::config_tool_count() == 64);
    discover(indx_objects(), json{{"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", "65"}}}});
    CHECK(indx::config_tool_count() == 64);
}

TEST_CASE("INDX: the macros without the [indx] module are someone else's", "[ams][indx][detect]") {
    auto hw = discover(without(indx_objects(), "indx"),
                       json{{"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", "4"}}}});
    CHECK_FALSE(indx::present(hw));
    CHECK(hw.mmu_type() == AmsType::NONE);
    CHECK(hw.detected_ams_systems().empty());
}

TEST_CASE("INDX: rediscovery forgets an INDX that is gone", "[ams][indx][detect]") {
    PrinterDiscovery hw;
    hw.parse_objects(indx_objects());
    REQUIRE(indx::present(hw));
    REQUIRE(hw.has_save_variables());
    hw.parse_objects(json::array({"extruder", "heater_bed"}));
    CHECK_FALSE(indx::present(hw));
    CHECK_FALSE(hw.has_save_variables());
    CHECK(hw.mmu_type() == AmsType::NONE);
}

TEST_CASE("INDX: a real MMU keeps its backend", "[ams][indx][detect]") {
    json objects = indx_objects();
    objects.push_back("mmu");
    auto hw = discover(objects);
    CHECK(hw.mmu_type() == AmsType::HAPPY_HARE);
}

TEST_CASE("INDX: one extruder and T<n> macros never also register a tool changer",
          "[ams][indx][detect]") {
    auto hw = discover(indx_objects(6));
    for (const auto& system : hw.detected_ams_systems()) {
        CHECK(system.type != AmsType::TOOL_CHANGER);
    }
}

// Contract

TEST_CASE("INDX: the stock macro set is recognized", "[ams][indx][contract]") {
    auto contract = indx::check_contract(discover(indx_objects()));
    CHECK(contract.recognized);
    CHECK(contract.missing.empty());
    CHECK(contract.has_load_filament);
}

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

TEST_CASE("INDX: the INDX Suite is recognized without a CHANGE_TOOL macro",
          "[ams][indx][contract]") {
    // The Suite registers CHANGE_TOOL from Python (indx_api), so the objects
    // list has no gcode_macro for it.
    json suite = without(indx_objects(), "gcode_macro CHANGE_TOOL");
    suite.push_back("indx_api");
    auto contract = indx::check_contract(discover(suite));
    CHECK(contract.recognized);
    CHECK(contract.missing.empty());
}

TEST_CASE("INDX: the missing objects read as one line", "[ams][indx][contract]") {
    indx::Contract c;
    CHECK(indx::missing_text(c).empty());
    c.missing = {"save_variables", "gcode_macro PARK_TOOL"};
    CHECK(indx::missing_text(c) == "save_variables, gcode_macro PARK_TOOL");
}

TEST_CASE("INDX: LOAD_FILAMENT is optional", "[ams][indx][contract]") {
    auto contract =
        indx::check_contract(discover(without(indx_objects(), "gcode_macro LOAD_FILAMENT")));
    CHECK(contract.recognized);
    CHECK_FALSE(contract.has_load_filament);
}

TEST_CASE("INDX: a T<n> wrapper calling SET_ACTIVE_SPOOL manages the active spool",
          "[ams][indx][contract][spool]") {
    CacheReset reset;
    auto hw = discover(indx_objects(2));
    json config = {
        {"gcode_macro T0",
         {{"gcode", "SET_ACTIVE_SPOOL ID={printer['gcode_macro T0'].spool_id}\nCHANGE_TOOL TOOL=0"},
          {"variable_spool_id", "12"}}},
        {"gcode_macro T1", {{"gcode", "CHANGE_TOOL TOOL=1"}}},
    };
    MacroParamCache::instance().populate_from_configfile(config, hw.macros());
    CHECK(indx::macros_set_active_spool(hw));

    json stock = {{"gcode_macro T0", {{"gcode", "CHANGE_TOOL TOOL=0"}}},
                  {"gcode_macro T1", {{"gcode", "CHANGE_TOOL TOOL=1"}}}};
    MacroParamCache::instance().populate_from_configfile(stock, hw.macros());
    CHECK_FALSE(indx::macros_set_active_spool(hw));
    MacroParamCache::instance().clear();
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

TEST_CASE("INDX: docks_calibrated comes from indx_api.screen, never TOOL_POSITIONS",
          "[ams][indx][discovery][indx_api]") {
    // indx_api is asked for whether or not it is listed: Klipper answers only
    // for objects that exist.
    auto subs = indx::required_status_objects(discover(indx_objects(2)));
    CHECK(subs["indx_api"] ==
          json::array({"api", "api_minor", "screen", "tools", "stop", "last_pickup", "last_park"}));
    CHECK(subs["gcode_macro TOOL_POSITIONS"] == json::array({"tool_count", "no_heat_tools"}));
}

// Status

TEST_CASE("INDX: active_tool -1 and n", "[ams][indx][status]") {
    auto empty =
        indx::read_status(json{{"save_variables", {{"variables", {{"active_tool", -1}}}}}});
    REQUIRE(empty.has_value());
    CHECK(empty->active_tool == -1);

    auto mounted = indx::read_status(
        json{{"save_variables", {{"variables", {{"active_tool", 2}, {"toolchange_count", 41}}}}}});
    REQUIRE(mounted.has_value());
    CHECK(mounted->active_tool == 2);
    CHECK(mounted->toolchange_count == 41);
}

TEST_CASE("INDX: a frame without active_tool is no news", "[ams][indx][status]") {
    indx::Reading held;
    held.active_tool = 3;
    auto update =
        indx::read_status(json{{"save_variables", {{"variables", {{"global_z_offset", 0.12}}}}}});
    if (update) {
        CHECK_FALSE(update->active_tool.has_value());
        indx::merge(held, *update);
    }
    CHECK(held.active_tool == 3);
}

TEST_CASE("INDX: seat_suspect, latch and mode", "[ams][indx][status]") {
    auto r = indx::read_status(
        json{{"save_variables", {{"variables", {{"seat_suspect", 1}}}}},
             {"gcode_macro _TOOLCHANGE_VARS", {{"toolhead_state", 2}, {"mode", "sport"}}}});
    REQUIRE(r.has_value());
    CHECK(r->seat_suspect == 1);
    CHECK(r->toolhead_state == 2);
    CHECK(r->speed_mode == "sport");
}

TEST_CASE("INDX: TOOL_POSITIONS fields, in any key case", "[ams][indx][status]") {
    auto r = indx::read_status(json{{"gcode_macro tool_positions",
                                     {{"tool_count", 6},
                                      {"tools", json::array()},
                                      {"no_heat_tools", json::array({5})},
                                      {"docks_calibrated", false}}}});
    REQUIRE(r.has_value());
    CHECK(r->tool_count == 6);
    CHECK(r->no_heat_tools == std::set<int>{5});
    // On the INDX Suite this is a trust-the-config option, not "docks measured".
    CHECK_FALSE(r->docks_calibrated.has_value());
}

TEST_CASE("INDX: indx_api.screen.docks_calibrated is read and merged",
          "[ams][indx][status][indx_api]") {
    auto r = indx::read_status(
        json{{"indx_api", {{"screen", {{"docks_calibrated", true}, {"seat_suspect", -1}}}}}});
    REQUIRE(r.has_value());
    CHECK(r->docks_calibrated == true);

    indx::Reading held = *r;
    auto later = indx::read_status(json{{"indx_api", {{"screen", {{"docks_calibrated", false}}}}}});
    REQUIRE(later.has_value());
    indx::merge(held, *later);
    CHECK(held.docks_calibrated == false);

    // A screen object without the key, or with null, is no news.
    CHECK_FALSE(indx::read_status(json{{"indx_api", {{"screen", {{"docks_calibrated", nullptr}}}}}})
                    .has_value());
    CHECK_FALSE(indx::read_status(json{{"indx_api", {{"active_tool", 1}}}}).has_value());
}

TEST_CASE("INDX: non-int values are ignored", "[ams][indx][status]") {
    auto r = indx::read_status(
        json{{"save_variables", {{"variables", {{"active_tool", "two"}, {"seat_suspect", 1.5}}}}},
             {"gcode_macro TOOL_POSITIONS", {{"tool_count", "many"}}}});
    CHECK_FALSE(r.has_value());
}

TEST_CASE("INDX: filament presets keep the printer's own keys", "[ams][indx][status]") {
    auto r =
        indx::read_status(json{{"gcode_macro LOAD_FILAMENT",
                                {{"filament_presets",
                                  {{"PLA", {{"temp", 210}, {"density", 1.24}, {"hc", 1.8}}},
                                   {"petg", {{"temp", 240}, {"density", 1.27}, {"hc", 1.3}}}}}}}});
    REQUIRE(r.has_value());
    REQUIRE(r->presets.has_value());
    REQUIRE(r->presets->count("petg") == 1);
    CHECK(r->presets->at("petg").temp_c == Catch::Approx(240.0f));
    CHECK(r->presets->at("PLA").heat_capacity == Catch::Approx(1.8f));
}

TEST_CASE("INDX: a T<n> spool_id is read where declared", "[ams][indx][status][spool]") {
    auto r = indx::read_status(
        json{{"gcode_macro T3", {{"spool_id", 17}}}, {"gcode_macro T1", {{"active", true}}}});
    REQUIRE(r.has_value());
    CHECK(r->tool_spool_ids == std::map<int, int>{{3, 17}});
}

TEST_CASE("INDX: a frame with nothing INDX in it reads as nothing", "[ams][indx][status]") {
    CHECK_FALSE(indx::read_status(json{{"extruder", {{"temperature", 200.0}}}}).has_value());
    CHECK_FALSE(indx::read_status(json::array()).has_value());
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

TEST_CASE("INDX: load names a preset, else a temperature", "[ams][indx][commands]") {
    std::map<std::string, indx::FilamentPreset> presets = {{"PLA", {210, 1.24f, 1.8f}},
                                                           {"PETG", {240, 1.27f, 1.3f}}};
    CHECK(indx::load_gcode(1, "petg", 230, presets) == "LOAD_FILAMENT TOOL=1 TYPE=PETG");
    CHECK(indx::load_gcode(0, "Xenomat-9", 215, presets) == "LOAD_FILAMENT TOOL=0 TEMP=215");
    CHECK(indx::load_gcode(0, "", 220, presets) == "LOAD_FILAMENT TOOL=0 TEMP=220");
    // Unsafe on a gcode line: never sent as a TYPE, loaded by temperature.
    CHECK(indx::load_gcode(0, "PLA\nM112", 220, presets) == "LOAD_FILAMENT TOOL=0 TEMP=220");
    // The preset is sent as the printer spells it.
    std::map<std::string, indx::FilamentPreset> mixed = {{"Petg", {240, 1.27f, 1.3f}}};
    CHECK(indx::load_gcode(2, "PETG", 230, mixed) == "LOAD_FILAMENT TOOL=2 TYPE=Petg");
    // A family member loads as its family's preset.
    CHECK(indx::load_gcode(0, "PLA+", 215, presets) == "LOAD_FILAMENT TOOL=0 TYPE=PLA");
}

TEST_CASE("INDX: motion refused on an unrecognized contract, seat fault, uncalibrated docks",
          "[ams][indx][commands]") {
    indx::Contract ok;
    ok.recognized = true;
    indx::Reading state;
    CHECK(indx::motion_blocked_reason(ok, state).empty());

    indx::Contract bad;
    bad.missing = {"gcode_macro CHANGE_TOOL"};
    CHECK_FALSE(indx::motion_blocked_reason(bad, state).empty());

    state.seat_suspect = 2;
    CHECK_FALSE(indx::motion_blocked_reason(ok, state).empty());
    state.seat_suspect = -1;
    CHECK(indx::motion_blocked_reason(ok, state).empty());

    state.docks_calibrated = false;
    CHECK_FALSE(indx::motion_blocked_reason(ok, state).empty());
}

TEST_CASE("INDX: unknown dock calibration never refuses motion",
          "[ams][indx][commands][indx_api]") {
    indx::Contract ok;
    ok.recognized = true;
    indx::Reading state;
    CHECK(indx::motion_blocked_reason(ok, state).empty());
    state.docks_calibrated = true;
    CHECK(indx::motion_blocked_reason(ok, state).empty());
}

// Heat

TEST_CASE("INDX: heating needs a mounted tool with a hotend", "[ams][indx][heat]") {
    CHECK_FALSE(indx::heat_blocked_reason(-1, {}).empty());
    CHECK_FALSE(indx::heat_blocked_reason(3, {3}).empty());
    CHECK(indx::heat_blocked_reason(2, {3}).empty());
    CHECK(indx::heat_blocked_reason(0, {}).empty());
}

// Phase-3 device actions

namespace {

json with_phase3_macros(json objects) {
    for (const char* m : {"MODE_STEALTH", "MODE_NORMAL", "MODE_SPORT", "TC_CYCLE_ALL",
                          "MANUAL_TOOL_REMOVE", "MANUAL_TOOL_SEAT"}) {
        objects.push_back(std::string("gcode_macro ") + m);
    }
    return objects;
}

} // namespace

TEST_CASE("INDX contract: optional phase-3 macros are found", "[ams][indx][contract]") {
    auto all = indx::check_contract(discover(with_phase3_macros(indx_objects())));
    CHECK(all.recognized);
    CHECK(all.has_speed_modes);
    CHECK(all.has_cycle_all);
    CHECK(all.has_manual_tool_recovery);
    CHECK(all.has_set_tool_filament);

    auto no_sport = indx::check_contract(
        discover(without(with_phase3_macros(indx_objects()), "gcode_macro MODE_SPORT")));
    CHECK(no_sport.recognized);
    CHECK_FALSE(no_sport.has_speed_modes);
    CHECK(no_sport.has_cycle_all);

    auto no_seat = indx::check_contract(
        discover(without(with_phase3_macros(indx_objects()), "gcode_macro MANUAL_TOOL_SEAT")));
    CHECK(no_seat.recognized);
    CHECK_FALSE(no_seat.has_manual_tool_recovery);

    auto stock = indx::check_contract(discover(indx_objects()));
    CHECK_FALSE(stock.has_speed_modes);
    CHECK_FALSE(stock.has_cycle_all);
    CHECK_FALSE(stock.has_manual_tool_recovery);
    CHECK(stock.has_set_tool_filament);
    auto no_stf =
        indx::check_contract(discover(without(indx_objects(), "gcode_macro SET_TOOL_FILAMENT")));
    CHECK_FALSE(no_stf.has_set_tool_filament);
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

TEST_CASE("INDX contract: recovery and calibration commands", "[ams][indx][contract]") {
    CHECK(indx::manual_seat_gcode(3) == "MANUAL_TOOL_SEAT TOOL=3");
    CHECK(indx::manual_remove_gcode() == "MANUAL_TOOL_REMOVE");
    CHECK(indx::cycle_all_gcode() == "TC_CYCLE_ALL");
    CHECK(indx::calibration_gcode(indx::HeaterCalibration::Heater) == "INDX_CALIBRATE");
    CHECK(indx::calibration_gcode(indx::HeaterCalibration::Fan) == "INDX_FAN_CALIBRATE");
}

TEST_CASE("INDX contract: calibration gates", "[ams][indx][contract]") {
    using indx::HeaterCalibration;
    indx::Contract ok;
    ok.recognized = true;
    indx::Reading state;
    state.active_tool = 2;
    state.no_heat_tools = std::set<int>{5};

    CHECK(indx::calibration_blocked_reason(ok, state, HeaterCalibration::Heater, 0.0).empty());
    CHECK_THAT(indx::calibration_blocked_reason(ok, state, HeaterCalibration::Heater, 210.0),
               Catch::Matchers::ContainsSubstring("heater off"));
    CHECK(indx::calibration_blocked_reason(ok, state, HeaterCalibration::Fan, 210.0).empty());

    indx::Reading empty = state;
    empty.active_tool = -1;
    CHECK_THAT(indx::calibration_blocked_reason(ok, empty, HeaterCalibration::Fan, 0.0),
               Catch::Matchers::ContainsSubstring("No tool on the head"));
    indx::Reading unknown = state;
    unknown.active_tool.reset();
    CHECK_THAT(indx::calibration_blocked_reason(ok, unknown, HeaterCalibration::Heater, 0.0),
               Catch::Matchers::ContainsSubstring("No tool on the head"));

    indx::Reading no_heat = state;
    no_heat.active_tool = 5;
    CHECK_THAT(indx::calibration_blocked_reason(ok, no_heat, HeaterCalibration::Heater, 0.0),
               Catch::Matchers::ContainsSubstring("has no hotend"));

    indx::Reading half = state;
    half.seat_suspect = 1;
    CHECK_THAT(indx::calibration_blocked_reason(ok, half, HeaterCalibration::Fan, 0.0),
               Catch::Matchers::ContainsSubstring("half seated"));

    indx::Reading uncalibrated = state;
    uncalibrated.docks_calibrated = false;
    CHECK(
        indx::calibration_blocked_reason(ok, uncalibrated, HeaterCalibration::Heater, 0.0).empty());

    indx::Contract bad;
    CHECK_THAT(indx::calibration_blocked_reason(bad, state, HeaterCalibration::Heater, 0.0),
               Catch::Matchers::ContainsSubstring("not recognized"));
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

// The INDX Suite's screen API (indx_api.screen, API 1.2)

namespace {

json screen_status(const json& screen, int api = 1, int api_minor = 2) {
    return {{"indx_api", {{"api", api}, {"api_minor", api_minor}, {"screen", screen}}}};
}

indx::ScreenAction screen_action_of(const std::string& cmd, std::optional<std::string> confirmed) {
    indx::ScreenAction a;
    a.cmd = cmd;
    a.confirmed = std::move(confirmed);
    return a;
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

TEST_CASE("INDX screen: only api 1 with api_minor 2 or later is read as the screen API",
          "[ams][indx][suite][status]") {
    const json screen = {{"actions", {{"park", {{"cmd", "PARK_TOOL"}}}}}};
    for (auto [api, minor, usable] : {std::tuple{1, 2, true}, std::tuple{1, 3, true},
                                      std::tuple{1, 1, false}, std::tuple{2, 2, false}}) {
        DYNAMIC_SECTION("api " << api << "." << minor) {
            const auto r = indx::read_status(screen_status(screen, api, minor));
            REQUIRE(r.has_value());
            CHECK(indx::screen_api(*r) == usable);
            CHECK((indx::screen_action(*r, indx::Op::Park) != nullptr) == usable);
            CHECK(indx::offers(*r, indx::Op::Park, false) == usable);
        }
    }
    // The macro contract answers without the screen API.
    CHECK(indx::offers(indx::Reading{}, indx::Op::Park, true));
}

TEST_CASE("INDX screen: a template is filled, or nothing is sent", "[ams][indx][suite][commands]") {
    const auto load = screen_action_of("INDX_LOAD TOOL={tool} TYPE={type}",
                                       "LOAD_FILAMENT TOOL={tool} TYPE={type}");
    CHECK(indx::action_line(load, {2, "PETG", {}, {}}, false) == "INDX_LOAD TOOL=2 TYPE=PETG");
    CHECK(indx::action_line(load, {2, "PETG", {}, {}}, true) == "LOAD_FILAMENT TOOL=2 TYPE=PETG");
    // A placeholder without a value, or a value not safe on a G-code line.
    CHECK_FALSE(indx::action_line(load, {2, {}, {}, {}}, false).has_value());
    CHECK_FALSE(indx::action_line(load, {2, "PLA;M112", {}, {}}, false).has_value());

    // No confirmed line: the screen sends cmd and INDX asks.
    const auto seat = screen_action_of("INDX_SEAT_TOOL_BY_HAND TOOL={tool}", std::nullopt);
    CHECK(indx::action_line(seat, {1, {}, {}, {}}, true) == "INDX_SEAT_TOOL_BY_HAND TOOL=1");

    const auto heat = screen_action_of("INDX_SET_TEMP TARGET={temp}", std::nullopt);
    CHECK(indx::action_line(heat, {{}, {}, 215, {}}, false) == "INDX_SET_TEMP TARGET=215");
    const auto speed = screen_action_of("MODE_{mode}", "MODE_{mode} CONFIRM=1");
    CHECK(indx::action_line(speed, {{}, {}, {}, std::string("race")}, true) ==
          "MODE_race CONFIRM=1");

    // A placeholder this module does not know, and a template that never closes.
    CHECK_FALSE(indx::action_line(screen_action_of("X TOOL={tool} LANE={lane}", std::nullopt),
                                  {1, {}, {}, {}}, false)
                    .has_value());
    CHECK_FALSE(
        indx::action_line(screen_action_of("X TOOL={tool", std::nullopt), {1, {}, {}, {}}, false)
            .has_value());
}

TEST_CASE("INDX screen: hints replace the macro contract's motion rules",
          "[ams][indx][suite][commands]") {
    indx::Contract recognized;
    recognized.recognized = true;
    auto r = indx::read_status(
        screen_status({{"seat_suspect", 1},
                       {"docks_calibrated", false},
                       {"actions",
                        {{"change",
                          {{"cmd", "T{tool}"},
                           {"allowed", true},
                           {"tools", {{"2", {{"allowed", false}, {"why", "T2 is frozen"}}}}}}}}}}));
    REQUIRE(r.has_value());
    CHECK(indx::motion_blocked_reason(recognized, *r, indx::Op::Change, 0).empty());
    CHECK(indx::motion_blocked_reason(recognized, *r, indx::Op::Change, 2) == "T2 is frozen");
    // The seat fault itself still reads in the app's words.
    CHECK_THAT(indx::seat_fault_reason(*r), Catch::Matchers::ContainsSubstring("half seated"));
    CHECK_FALSE(indx::motion_blocked_reason(indx::Contract{}, *r, indx::Op::Change, 0).empty());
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
