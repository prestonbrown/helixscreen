// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "printer_fan_state.h"
#include "printer_motion_state.h"
#include "printer_state.h"

#include <algorithm>
#include <map>
#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;
using helix::FanType;

namespace {

/// The process-wide PrinterState, reset and with its subjects initialised
/// without XML registration.
PrinterState& fresh_state() {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    return state;
}

} // namespace

TEST_CASE("Fan characterization: each fan keeps its own speed, and the part fan turns off",
          "[characterization][fan][update][per-fan]") {
    PrinterState& state = fresh_state();
    auto& fans = state.fan_state();
    fans.init_fans({"fan", "heater_fan hotend_fan", "output_pin fan0", "output_pin fan1"});

    state.update_from_status(json{{"fan", {{"speed", 0.9}}}});
    state.update_from_status(
        json{{"heater_fan hotend_fan", {{"speed", 0.3}}}, {"output_pin fan0", {{"value", 0.75}}}});
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject("fan")) == 90);
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject("heater_fan hotend_fan")) == 30);
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject("output_pin fan0")) == 75);
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject("output_pin fan1")) == 0);

    state.update_from_status(json{{"fan", {{"speed", 0.0}}}});
    CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 0);
}

TEST_CASE("The active tool's part fan drives the main fan speed", "[fan][fan_state][tool_state]") {
    // T1's tool fan against T0's: the bare [fan], a configured fan_generic, an
    // output_pin (which reports "value"). The frames arrive in either order.
    struct Row {
        const char* t0;
        const char* t1;
        const char* active;
        const char* field;
        const char* order;
    };
    const Row rows[] = {
        {"fan", "fan_generic T1_part_fan", "T1_part_fan", "speed", "tool first"},
        {"fan", "fan_generic T1_part_fan", "T1_part_fan", "speed", "bare first"},
        {"fan", "fan_generic T1_part_fan", "T1_part_fan", "speed", "one frame"},
        {"fan_generic T0_part_fan", "fan_generic T1_part_fan", "fan_generic T1_part_fan", "speed",
         "tool first"},
        {"output_pin fan0", "output_pin fan1", "output_pin fan1", "value", "tool first"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.t0, row.order);
        PrinterState& state = fresh_state();
        auto& fans = state.fan_state();
        FanRoleConfig roles;
        roles.part_fan = row.t0;
        fans.init_fans({row.t0, row.t1}, roles);
        fans.set_active_tool_fans("extruder1", row.active);

        json tool = {{row.t1, {{row.field, 0.8}}}};
        json bare = {{row.t0, {{row.field, 0.3}}}};
        if (std::string(row.order) == "one frame") {
            tool.update(bare);
            state.update_from_status(tool);
        } else {
            const bool tool_first = std::string(row.order) == "tool first";
            state.update_from_status(tool_first ? tool : bare);
            state.update_from_status(tool_first ? bare : tool);
        }
        REQUIRE(lv_subject_get_int(fans.get_fan_speed_subject(row.t0)) == 30);
        CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 80);

        // T0 names no fan of its own, and neither fan reports again.
        fans.set_active_tool_fans("extruder", "");
        CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 30);
        fans.set_active_tool_fans("", "");
        fans.init_fans({});
    }
}

TEST_CASE("Fan role config: the roles choose which fans are kept and which drives the main speed",
          "[fan][role_config][roles]") {
    struct Kept {
        const char* object;
        const char* name;
        FanType type;
    };
    struct Row {
        const char* label;
        FanRoleConfig roles;
        std::vector<std::string> discovered;
        std::vector<Kept> kept;
        const char* main_fan;
    };
    FanRoleConfig every_role;
    every_role.part_fan = "fan_generic Fanm106";
    every_role.hotend_fan = "heater_fan heat_fan";
    every_role.chamber_fan = "fan_generic chamber_fan";
    every_role.exhaust_fan = "fan_generic external_fan";
    every_role.aux_fan = "fan_generic internal_fan";
    FanRoleConfig bare_part;
    bare_part.part_fan = "fan";
    FanRoleConfig aux_only;
    aux_only.aux_fan = "fan_generic nevermore";

    const Row rows[] = {
        {"another part fan shadows the bare [fan]",
         every_role,
         {"fan", "fan_generic Fanm106", "heater_fan heat_fan", "fan_generic chamber_fan",
          "fan_generic external_fan", "fan_generic internal_fan", "controller_fan driver_fan"},
         {{"fan_generic Fanm106", "Part Fan", FanType::PART_COOLING},
          {"heater_fan heat_fan", "Hotend Fan", FanType::HEATER_FAN},
          {"fan_generic chamber_fan", "Chamber Fan", FanType::GENERIC_FAN},
          {"fan_generic external_fan", "Exhaust Fan", FanType::GENERIC_FAN},
          {"fan_generic internal_fan", "Aux Fan", FanType::GENERIC_FAN},
          {"controller_fan driver_fan", "Driver Fan", FanType::CONTROLLER_FAN}},
         "fan_generic Fanm106"},
        {"[fan] as the part fan keeps its own name",
         bare_part,
         {"fan", "heater_fan heat_fan"},
         {{"fan", "Part Cooling Fan", FanType::PART_COOLING},
          {"heater_fan heat_fan", "Heat Fan", FanType::HEATER_FAN}},
         "fan"},
        {"no part role",
         aux_only,
         {"fan", "fan_generic nevermore"},
         {{"fan", "Part Cooling Fan", FanType::PART_COOLING},
          {"fan_generic nevermore", "Aux Fan", FanType::GENERIC_FAN}},
         "fan"},
    };
    for (const auto& row : rows) {
        INFO(row.label);
        PrinterState& state = fresh_state();
        auto& fans = state.fan_state();
        fans.init_fans(row.discovered, row.roles);

        REQUIRE(fans.get_fans().size() == row.kept.size());
        for (size_t i = 0; i < row.kept.size(); ++i) {
            const auto& fan = fans.get_fans()[i];
            CHECK(fan.object_name == row.kept[i].object);
            CHECK(fan.display_name == row.kept[i].name);
            CHECK(fan.type == row.kept[i].type);
        }
        CHECK((fans.get_fan_speed_subject("fan") != nullptr) ==
              (std::string(row.kept[0].object) == "fan"));

        state.update_from_status(json{{row.main_fan, {{"speed", 0.69}}}});
        CHECK(lv_subject_get_int(fans.get_fan_speed_subject()) == 69);
        CHECK(lv_subject_get_int(fans.get_fan_speed_subject(row.main_fan)) == 69);
    }
}

TEST_CASE("Fan display names: roles, saved names and chamber fans never read alike by accident",
          "[fan][role_config][display_name][names][chamber]") {
    struct Row {
        const char* label;
        FanRoleConfig roles;
        std::map<std::string, std::string> saved;
        std::vector<std::pair<std::string, std::string>> shown; ///< object, name
    };
    auto role = [](std::string FanRoleConfig::*field, const char* object) {
        FanRoleConfig roles;
        roles.*field = object;
        return roles;
    };
    const Row rows[] = {
        // The exhaust role sits on bento_mini while a fan named exhaust_fan has no role (#2245).
        {"a role name another fan shows also names the role fan's hardware",
         role(&FanRoleConfig::exhaust_fan, "fan_generic bento_mini"),
         {},
         {{"fan_generic exhaust_fan", "Exhaust Fan"},
          {"fan_generic bento_mini", "Exhaust Fan (Bento Mini Fan)"}}},
        {"compared with the refined name the other fan shows",
         role(&FanRoleConfig::chamber_fan, "fan_generic nevermore"),
         {},
         {{"temperature_fan chamber_fan", "Chamber Cooling Fan"},
          {"fan_generic nevermore", "Chamber Fan"}}},
        {"no suffix that only repeats the name",
         role(&FanRoleConfig::exhaust_fan, "fan_generic exhaust_fan"),
         {{"fan_generic bento_mini", "Exhaust Fan"}},
         {{"fan_generic exhaust_fan", "Exhaust Fan"}, {"fan_generic bento_mini", "Exhaust Fan"}}},
        // A K2 Plus has two objects ending in "chamber_fan".
        {"two chamber fans",
         {},
         {},
         {{"heater_fan chamber_fan", "Chamber Heater Fan"},
          {"temperature_fan chamber_fan", "Chamber Cooling Fan"}}},
        {"a lone temperature chamber fan",
         {},
         {},
         {{"temperature_fan chamber_fan", "Chamber Cooling Fan"}}},
        {"a saved name wins",
         {},
         {{"heater_fan chamber_fan", "My Fan"}},
         {{"heater_fan chamber_fan", "My Fan"},
          {"heater_fan_throttled chamber_heat_fan", "Chamber Heat Fan"}}},
    };

    auto name_of = [](PrinterFanState& fans, const std::string& object) {
        for (const auto& fan : fans.get_fans()) {
            if (fan.object_name == object) {
                return fan.display_name;
            }
        }
        return std::string("<missing>");
    };

    for (const auto& row : rows) {
        INFO(row.label);
        PrinterState& state = fresh_state();
        auto* config = Config::get_instance();
        std::map<std::string, std::string> before;
        for (const auto& [object, name] : row.saved) {
            const std::string key = config->df() + "fans/names/" + object;
            before[key] = config->get<std::string>(key, "");
            config->set(key, name);
        }
        std::vector<std::string> objects;
        for (const auto& [object, name] : row.shown) {
            objects.push_back(object);
        }
        state.fan_state().init_fans(objects, row.roles);
        for (const auto& [object, name] : row.shown) {
            CHECK(name_of(state.fan_state(), object) == name);
        }
        for (const auto& [key, name] : before) {
            config->set(key, name);
        }
    }

    // Renaming the other fan gives the role fan its plain role name back.
    PrinterState& state = fresh_state();
    auto& fans = state.fan_state();
    fans.init_fans({"fan_generic exhaust_fan", "fan_generic bento_mini"}, rows[0].roles);
    fans.rename_fan("fan_generic exhaust_fan", "Rear Exhaust");
    CHECK(name_of(fans, "fan_generic exhaust_fan") == "Rear Exhaust");
    CHECK(name_of(fans, "fan_generic bento_mini") == "Exhaust Fan");
    fans.rename_fan("fan_generic exhaust_fan", "");
    CHECK(name_of(fans, "fan_generic bento_mini") == "Exhaust Fan (Bento Mini Fan)");
}

TEST_CASE("Fan characterization: RPM from Klipper and from fan_feedback (#2071)",
          "[characterization][fan][update][rpm][fan_feedback]") {
    // output_pin fan0 and the chamber heater fan read the board's tachometers;
    // the rest publish rpm themselves. Indices into the list below.
    enum { Part, Hotend, Aux, Board, Chamber, Pin0, Pin1, Heater };
    struct Row {
        const char* name;
        std::vector<const char*> frames;
        std::vector<std::pair<int, std::optional<int>>> rpm;
    };
    const Row rows[] = {
        {"every speed-reporting type, rounded",
         {R"({"fan":{"rpm":4200.4},"heater_fan hotend_fan":{"rpm":7800.6},
              "fan_generic aux":{"rpm":1500},"controller_fan board_fan":{"rpm":3000},
              "temperature_fan chamber":{"rpm":900}})"},
         {{Part, 4200}, {Hotend, 7801}, {Aux, 1500}, {Board, 3000}, {Chamber, 900}}},
        {"null is no reading", {R"({"fan":{"speed":0.5,"rpm":null}})"}, {{Part, std::nullopt}}},
        {"stopped reads 0", {R"({"fan":{"speed":0,"rpm":0}})"}, {{Part, 0}}},
        {"a frame without rpm keeps it",
         {R"({"fan":{"rpm":4200}})", R"({"fan":{"speed":0.6}})"},
         {{Part, 4200}}},
        {"null after a reading clears it",
         {R"({"fan":{"rpm":4200}})", R"({"fan":{"rpm":null}})"},
         {{Part, std::nullopt}}},
        {"a non-number is ignored",
         {R"({"fan":{"rpm":4200}})", R"({"fan":{"rpm":"fast"}})"},
         {{Part, 4200}}},
        {"fan_feedback fields land on the mapped fans",
         {R"({"fan_feedback":{"fan0_speed":2400,"fan1_speed":3692,"fan2_speed":0,
              "fan5_speed":1000}})"},
         {{Pin0, 0}, {Heater, 2400}, {Pin1, std::nullopt}}},
        {"a null fan_feedback field is ignored",
         {R"({"fan_feedback":{"fan2_speed":null}})"},
         {{Pin0, std::nullopt}}},
        {"neither source overwrites the other",
         {R"({"fan_feedback":{"fan2_speed":16000,"fan0_speed":2400},
              "output_pin fan0":{"value":1.0,"rpm":5},
              "heater_fan hotend_fan":{"speed":1.0,"rpm":7000}})",
          // Klipper publishes rpm null for a heater_fan without a tachometer_pin.
          R"({"heater_fan chamber_fan":{"speed":1.0,"rpm":null}})"},
         {{Pin0, 16000}, {Hotend, 7000}, {Heater, 2400}}},
    };
    auto init = []() -> PrinterState& {
        PrinterState& state = fresh_state();
        state.fan_state().init_fans({"fan", "heater_fan hotend_fan", "fan_generic aux",
                                     "controller_fan board_fan", "temperature_fan chamber",
                                     "output_pin fan0", "output_pin fan1",
                                     "heater_fan chamber_fan"});
        // The slot-to-fan map comes from the printer's config (test_fan_tachometers.cpp).
        state.fan_state().set_tachometers(
            {{"fan_feedback", "fan2_speed", "output_pin fan0"},
             {"fan_feedback", "fan0_speed", "heater_fan chamber_fan"}});
        return state;
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterState& state = init();
        for (const char* frame : row.frames) {
            state.update_from_status(json::parse(frame, nullptr, false));
        }
        for (const auto& [index, rpm] : row.rpm) {
            CAPTURE(index);
            CHECK(state.fan_state().get_fans()[index].rpm == rpm);
        }
    }

    // fan_rpm_version ticks only when a reading changes.
    PrinterState& state = init();
    lv_subject_t* version = state.fan_state().get_fan_rpm_version_subject();
    const int before = lv_subject_get_int(version);
    state.update_from_status({{"fan", {{"rpm", 4200.0}}}});
    state.update_from_status({{"fan", {{"rpm", 4200.0}}}});
    CHECK(lv_subject_get_int(version) == before + 1);
    state.update_from_status({{"fan", {{"rpm", nullptr}}}});
    CHECK(lv_subject_get_int(version) == before + 2);
}

TEST_CASE("FanRoleConfig::from_config auto-heals stale part fan to live fan",
          "[characterization][fan][role][hwrole]") {
    lv_init_safe();
    Config* cfg = Config::get_instance();
    const std::string key = cfg->df() + "fans/part";
    const std::string orig = cfg->get<std::string>(key, "");
    cfg->set<std::string>(key, std::string("output_pin fan0"));

    FanRoleConfig roles = FanRoleConfig::from_config(
        cfg, {"fan", "heater_fan hotend_fan", "fan_generic Aux_Cooling_Fan"});

    REQUIRE(roles.part_fan == "fan");

    // Restore
    cfg->set<std::string>(key, orig);
}

// reapply_hardware_roles() re-runs init_fans() with the subscription live, and
// Moonraker's feed is differential: a fan at a steady speed reports nothing more.
TEST_CASE("A steady fan keeps its speed and its slot through a role re-apply (#1181)",
          "[fan][reinit][subject_sync][roles][classification]") {
    PrinterState& state = fresh_state();
    auto& fans = state.fan_state();
    // [fan] exists but never reports; the real part cooler is a named generic fan.
    const std::vector<std::string> objects = {"fan", "fan_generic part_cooling"};
    fans.init_fans(objects);
    state.update_from_status({{"fan_generic part_cooling", {{"speed", 0.6}}}});
    REQUIRE(fans.classify_primary_fans().part == "fan_generic part_cooling");

    auto check_kept = [&fans]() {
        CHECK(lv_subject_get_int(fans.get_fan_speed_subject("fan_generic part_cooling")) == 60);
    };
    fans.init_fans(objects);
    check_kept();
    CHECK(fans.classify_primary_fans().part == "fan_generic part_cooling");

    FanRoleConfig roles;
    roles.chamber_fan = "fan_generic part_cooling";
    fans.apply_roles(roles);
    check_kept();

    // The QIDI Q2: an idle part fan while the exhaust, found first, and the aux fan run.
    roles = FanRoleConfig{};
    roles.part_fan = "fan_generic cooling_fan";
    roles.aux_fan = "fan_generic auxiliary_cooling_fan";
    roles.exhaust_fan = "fan_generic chamber_circulation_fan";
    fans.init_fans({roles.exhaust_fan, roles.part_fan, roles.aux_fan}, roles);
    state.update_from_status(
        {{roles.exhaust_fan, {{"speed", 0.5}}}, {roles.aux_fan, {{"speed", 0.5}}}});
    CHECK(fans.classify_primary_fans().part == roles.part_fan);
    CHECK(fans.classify_primary_fans().aux == roles.aux_fan);
}

TEST_CASE("apply_roles re-shadows and un-shadows bare [fan] from the discovered list",
          "[fan][reinit][roles]") {
    PrinterState& state = fresh_state();

    auto names = [&state]() {
        std::vector<std::string> out;
        for (const auto& f : state.fan_state().get_fans())
            out.push_back(f.object_name);
        return out;
    };
    auto has = [&names](const std::string& n) {
        auto v = names();
        return std::find(v.begin(), v.end(), n) != v.end();
    };

    state.fan_state().init_fans({"fan", "fan_generic part_cooling"});
    REQUIRE(has("fan"));

    // Naming the generic fan as part cooling shadows the bare [fan].
    helix::FanRoleConfig roles;
    roles.part_fan = "fan_generic part_cooling";
    state.fan_state().apply_roles(roles);
    REQUIRE_FALSE(has("fan"));
    REQUIRE(has("fan_generic part_cooling"));

    // Handing the role back must bring it home. This is the assertion that needs
    // the retained discovery list: [fan] is no longer in fans_, so nothing else
    // remembers it was ever there.
    helix::FanRoleConfig back;
    back.part_fan = "fan";
    state.fan_state().apply_roles(back);
    REQUIRE(has("fan"));
}
