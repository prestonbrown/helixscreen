// SPDX-License-Identifier: GPL-3.0-or-later

// The JSON the CFS daemon sync builds and the members the INDX and multiACE
// status readers walk, pinned member by member so the walks and builders can
// change shape without changing what crosses the wire or what is read.

#include "cfs_daemon_sync.h"
#include "indx_contract.h"
#include "multiace_status.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::multiace;

TEST_CASE("CFS modifyMaterial frame is byte-for-byte the daemon's shape", "[json_wire][j7a]") {
    cfs::DaemonMaterial m;
    m.box_id = 2;
    m.slot_id = 3;
    m.rfid = "04001";
    m.type = "PETG";
    m.vendor = "Creality";
    m.name = "CR-PETG";
    m.color_rgb = 0x123456;
    m.min_temp_c = 190;
    m.max_temp_c = 240;

    CHECK(cfs::encode_modify_material(m) ==
          "{\"method\":\"set\",\"params\":{\"modifyMaterial\":{\"boxId\":2,\"color\":"
          "\"#0123456\",\"id\":3,\"maxTemp\":240.0,\"minTemp\":190.0,\"name\":\"CR-PETG\","
          "\"pressure\":\"0.04\",\"rfid\":\"04001\",\"type\":\"PETG\",\"vendor\":\"Creality\"}}}");

    SECTION("a malformed UTF-8 label is replaced, not thrown") {
        m.name = std::string("bad\xff") + "x";
        const json frame = json::parse(cfs::encode_modify_material(m), nullptr, false);
        REQUIRE_FALSE(frame.is_discarded());
        CHECK(frame["params"]["modifyMaterial"]["name"].is_string());
    }
}

TEST_CASE("INDX read: list and map members keep only what they can use", "[json_wire][j7a]") {
    const json status = {
        {"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", {1, "x", 2.5, 3, 1, nullptr}}}},
        {"gcode_macro LOAD_FILAMENT",
         {{"filament_presets",
           {{"PLA", {{"temp", 210}, {"density", 1.24}, {"hc", 1.8}}},
            {"broken", 5},
            {"ABS", {{"temp", 250}}}}}}},
        {"save_variables",
         {{"variables",
           {{"t0_spool", 12},
            {"t1_spool", 1.5},
            {"t2_spool", -4},
            {"t99_spool", 3},
            {"t_spool", 3},
            {"t12x_spool", 3},
            {"active_tool", 2}}}}},
        {"gcode_macro T1", {{"spool_id", nullptr}}},
        {"gcode_macro T2", {{"spool_id", "str"}}},
        {"gcode_macro T3", {{"spool_id", 7}}},
        {"toolhead", 5}};
    const auto r = indx::read_status(status);
    REQUIRE(r.has_value());

    REQUIRE(r->no_heat_tools.has_value());
    CHECK(*r->no_heat_tools == std::set<int>{1, 3});

    REQUIRE(r->presets.has_value());
    CHECK(r->presets->size() == 2);
    CHECK(r->presets->at("PLA").temp_c == Catch::Approx(210.0f));
    CHECK(r->presets->at("PLA").density == Catch::Approx(1.24f));
    CHECK(r->presets->at("PLA").heat_capacity == Catch::Approx(1.8f));
    CHECK(r->presets->count("broken") == 0);
    CHECK(r->presets->count("ABS") == 1);

    CHECK(r->active_tool == 2);
    // t2_spool is negative (clamped to none); t1_spool and the odd keys are no spool.
    CHECK(r->tool_spool_ids == std::map<int, int>{{0, 12}, {1, 0}, {2, 0}, {3, 7}});
}

TEST_CASE("INDX read: screen actions, tool and mode hints, speed modes", "[json_wire][j7a]") {
    const json screen = {
        {"speed_modes", {"Stealth", 3, "RACE", nullptr}},
        {"actions",
         {{"change",
           {{"cmd", "T{tool}"},
            {"tools",
             {{"0", {{"allowed", false}, {"why", "no"}}},
              {"x", {{"allowed", false}}},
              {"-1", {{"allowed", false}}},
              {"2", 5},
              {"3", {{"allowed", true}}}}}}},
          {"speed",
           {{"cmd", "MODE_{mode}"},
            {"modes", {{"Race", {{"allowed", false}, {"why", "hot"}}}, {"Eco", 1}}}}},
          {"scalar", 4},
          {"nocmd", {{"confirmed", "X"}}}}}};
    const auto r =
        indx::read_status(json{{"indx_api", {{"api", 1}, {"api_minor", 2}, {"screen", screen}}}});
    REQUIRE(r.has_value());
    CHECK(r->speed_modes == std::vector<std::string>{"stealth", "race"});
    REQUIRE(r->actions.has_value());
    CHECK(r->actions->size() == 2);

    const auto& change = r->actions->at("change");
    CHECK(change.tools.size() == 2);
    CHECK(change.tools.at(0) == indx::ActionHint{false, "no"});
    CHECK(change.tools.at(3) == indx::ActionHint{true, ""});
    CHECK(change.modes.empty());

    const auto& speed = r->actions->at("speed");
    CHECK(speed.tools.empty());
    REQUIRE(speed.modes.size() == 1);
    CHECK(speed.modes.at("race") == indx::ActionHint{false, "hot"});
}

TEST_CASE("INDX read: a status frame with non-object members reads the rest", "[json_wire][j7a]") {
    const auto r =
        indx::read_status(json{{"a_scalar", 1},
                               {"save_variables", {{"variables", {{"toolchange_count", 5}}}}},
                               {"list", json::array({1, 2})}});
    REQUIRE(r.has_value());
    CHECK(r->toolchange_count == 5);
}

TEST_CASE("multiACE read: arrays keep position, dicts keep their head keys", "[json_wire][j7a]") {
    const json ace = {{"ace_heads", {0, "x", 2, 1.5, 3, nullptr}},
                      {"head_ace", {{"0", 3}, {"1", "bad"}, {"9", 2}, {"x", 1}, {"3", 0}}},
                      {"aces",
                       {{{"idx", 0},
                         {"gate_status", {1, "x", 0, nullptr, 2}},
                         {"slots",
                          {{{"status", "empty"}},
                           7,
                           {{"index", 5}, {"status", "available"}},
                           {{"status", "empty"}}}}},
                        5,
                        {{"unit_present", false}, {"unit_key", ""}},
                        {{"gate_status", json::array()}, {"slots", {{{"material", "PLA"}}}}}}}};
    const StatusDelta d = parse_ace_status(ace);

    REQUIRE(d.ace_heads.has_value());
    CHECK(*d.ace_heads == std::vector<int>{0, 2, 3});

    REQUIRE(d.head_ace.has_value());
    CHECK(*d.head_ace == std::array<int, 4>{3, 1, 2, 0});

    REQUIRE(d.aces.has_value());
    REQUIRE(d.aces->size() == 2);
    const auto& u0 = (*d.aces)[0];
    CHECK(u0.idx == 0);
    CHECK(u0.gate_status == std::vector<int>{1, -1, 0, -1, 2});
    REQUIRE(u0.bays.size() == 3);
    CHECK(u0.bays[0].index == 0);
    CHECK(u0.bays[1].index == 5);
    CHECK(u0.bays[2].index == 3); // a bay without an index takes its position past the 7
    CHECK(u0.bays[1].status == SlotStatus::AVAILABLE);

    // The non-object and the emptied place still count a position.
    const auto& u1 = (*d.aces)[1];
    CHECK(u1.idx == 3);
    CHECK(u1.place == 3);
    REQUIRE(u1.bays.size() == 1);
    CHECK(u1.bays[0].index == 0);
}
