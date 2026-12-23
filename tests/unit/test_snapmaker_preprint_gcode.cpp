// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for AmsBackendSnapmaker::build_preprint_gcode — the pure builder
// that produces the firmware-native print_task_config command sequence
// (SET_PRINT_EXTRUDER_MAP / SET_PRINT_USED_EXTRUDERS) emitted before
// PRINT_START on the Snapmaker U1.
//
// The U1 is a true toolchanger with 4 identical physical heads (0-3); logical
// gcode tools span 0-31. Firmware's default map is [0,1,2,3,0,0,...], so any
// extended tool (4-31) without an explicit user remap falls to physical head 0.
//
// The function is intentionally network-free, so it runs against SnapmakerProbe
// from tests/test_helpers/ams_backend_probes.h — a real backend with no
// connection behind it.

#include "../test_helpers/ams_backend_probes.h"
#include "ams_backend_snapmaker.h"
#include "filament_mapper.h"

#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// The command sets one entry and resets nothing, so every used tool is written, identity
// ones included: an unwritten entry keeps whatever the previous print routed.
TEST_CASE("Snapmaker build_preprint_gcode writes the map and used heads", "[snapmaker][preprint]") {
    struct Row {
        std::set<int> tools;
        std::map<int, int> remap;
        const char* script;
    };
    const Row rows[] = {
        {{0, 1, 2, 3},
         {},
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=0\n"
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=1\n"
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=2 MAP_EXTRUDER=2\n"
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=3 MAP_EXTRUDER=3\n"
         "SET_PRINT_USED_EXTRUDERS EXTRUDERS=0,1,2,3"},
        {{0, 2},
         {{0, 1}, {2, 3}},
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=1\n"
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=2 MAP_EXTRUDER=3\n"
         "SET_PRINT_USED_EXTRUDERS EXTRUDERS=1,3"},
        // Colliding heads are named once.
        {{0, 1},
         {{1, 0}},
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=0\n"
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=0\n"
         "SET_PRINT_USED_EXTRUDERS EXTRUDERS=0"},
        // Tools 4-31 fall to head 0 by firmware default.
        {{4, 31},
         {},
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=4 MAP_EXTRUDER=0\n"
         "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=31 MAP_EXTRUDER=0\n"
         "SET_PRINT_USED_EXTRUDERS EXTRUDERS=0"},
        {{}, {}, ""},
        {{-1}, {}, ""},
    };
    SnapmakerProbe sm;
    for (const Row& r : rows) {
        CAPTURE(r.script);
        CHECK(sm.build_preprint_gcode(r.tools, r.remap) == r.script);
    }
}

namespace {

/// get_effective_remap()'s identity filter under the U1's own four-head routing.
std::map<int, int> u1_effective_remap(const std::vector<helix::ToolMapping>& mappings) {
    return helix::FilamentMapper::identity_filtered_remap(
        mappings, helix::FirmwareRouting::fixed_heads(4, 0));
}

} // namespace

TEST_CASE("get_effective_remap identity-filter drops identity + auto entries",
          "[snapmaker][remap]") {
    const auto mk = [](int tool, int slot) {
        helix::ToolMapping m;
        m.tool_index = tool;
        m.mapped_slot = slot;
        return m;
    };
    const std::vector<helix::ToolMapping> mappings = {
        mk(0, 1),  // true remap
        mk(1, 1),  // identity
        mk(2, -1), // auto/unmapped
        mk(3, 0),  // true remap
        mk(5, 2),  // extended tool off head 0: a remap
        mk(6, 0),  // extended tool on head 0: its firmware identity
    };
    CHECK(u1_effective_remap(mappings) == std::map<int, int>{{0, 1}, {3, 0}, {5, 2}});
}

// End-to-end of the U1 routing emit: an AUTO color match (what
// PrintSelectDetailView::get_effective_remap sources from effective_mappings on
// the U1, where the inline card is hidden and the user has left auto-color on)
// → identity-filter → build_preprint_gcode.
// Proves the emitted SET_PRINT_EXTRUDER_MAP / SET_PRINT_USED_EXTRUDERS route each
// logical tool to the physical head holding its matched filament — not identity.
//
// Inputs are the EXACT live values captured from the reporter's U1
// (192.168.30.103, 2026-07-16) for 4_COLOR_RING_PLA_10m59s.gcode:
//   sliced filament_colour = #E2DEDB;#080A0D;#F4C032;#E72F1D  (T0..T3)
//   print_task_config: filament_exist=[T,F,T,T],
//     filament_color_rgba=[080A0D, E2DEDB, E72F1D, F4C032] (heads 0..3), all PLA.
// i.e. black/red/yellow loaded in heads 0/2/3; head 1 (white) is EMPTY (stale).
TEST_CASE("Snapmaker routing: real U1 4-color-ring auto match drives the extruder map",
          "[snapmaker][preprint][remap]") {
    // Sliced per-tool colors (T0=white, T1=black, T2=yellow, T3=red), all PLA.
    std::vector<helix::GcodeToolInfo> tools = {
        {0, 0xE2DEDB, "PLA"}, {1, 0x080A0D, "PLA"}, {2, 0xF4C032, "PLA"}, {3, 0xE72F1D, "PLA"}};

    // Physical heads as the firmware reports them: 0=black, 2=red, 3=yellow LOADED;
    // 1=white EMPTY (still reports its stale 0xE2DEDB color).
    std::vector<helix::AvailableSlot> slots = {
        {0, 0, 0x080A0D, "PLA", false, -1}, // head 0: black loaded
        {1, 0, 0xE2DEDB, "PLA", true, -1},  // head 1: EMPTY (stale white)
        {2, 0, 0xE72F1D, "PLA", false, -1}, // head 2: red loaded
        {3, 0, 0xF4C032, "PLA", false, -1}, // head 3: yellow loaded
    };

    // Auto match: what effective_mappings() runs when the auto-color toggle is
    // on. It is passed explicitly here — AmsState::effective_auto_match() decides
    // it in production, and this case is about the emit, not that decision.
    auto mappings = helix::FilamentMapper::effective_mappings(tools, slots, /*auto=*/true);
    auto remap = u1_effective_remap(mappings);

    // T1(black)->head0, T2(yellow)->head3, T3(red)->head2 are true remaps.
    // T0(white) has no loaded white lane; it substitutes to head0 (its identity
    // head, black), so it is NOT a remap entry. The empty white head 1 must never
    // be matched.
    std::map<int, int> expected_remap = {{1, 0}, {2, 3}, {3, 2}};
    REQUIRE(remap == expected_remap);

    SnapmakerProbe sm;
    std::string gcode = sm.build_preprint_gcode({0, 1, 2, 3}, remap);
    REQUIRE(gcode == "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=0\n"
                     "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=0\n"
                     "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=2 MAP_EXTRUDER=3\n"
                     "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=3 MAP_EXTRUDER=2\n"
                     "SET_PRINT_USED_EXTRUDERS EXTRUDERS=0,2,3");
}

// reprint_remap — where a REPRINT's routing comes from
//
// A reprint has no detail view, no swatch card and no picker, so nothing on
// that path can recompute a colour match. Handing build_preprint_gcode an
// EMPTY remap is wrong: an absent tool resolves to its firmware-default head,
// so "we do not know how this job was routed" is emitted as
// "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=n MAP_EXTRUDER=n", which actively
// erases the crossover the original print installed. Same shape as the
// attachment-map-as-routing bug in effective_routing(): an empty container
// standing in for a confident identity answer.

TEST_CASE("reprint_remap answers from the recorded routing or not at all",
          "[snapmaker][preprint][reprint]") {
    // A 32-entry table as the U1 reports it, with the named entries set.
    const auto table = [](std::initializer_list<std::pair<int, int>> entries) {
        std::vector<int> routing(32, 0);
        for (const auto& [tool, head] : entries) {
            routing[tool] = head;
        }
        return routing;
    };
    struct Row {
        const char* name;
        std::vector<int> routing;
        std::set<int> tools;
        std::optional<std::map<int, int>> remap;
    };
    const Row rows[] = {
        {"never observed", {}, {0, 2}, std::nullopt},
        {"crossover", table({{0, 2}, {1, 1}, {2, 0}, {3, 3}}), {0, 2}, {{{0, 2}, {2, 0}}}},
        // Known identity still has to be sendable: the firmware needs the used heads.
        {"identity", table({{1, 1}, {3, 3}}), {1, 3}, {{{1, 1}, {3, 3}}}},
        // Runout auto-replenish rewrites the table; a reprint follows it.
        {"extended tool", table({{5, 3}}), {5}, {{{5, 3}}}},
        {"an unreadable entry", table({{0, 2}, {2, -1}}), {0, 2}, std::nullopt},
        {"same table, covered tools", table({{0, 2}, {2, -1}}), {0}, {{{0, 2}}}},
        {"tool past the table", {0, 1, 2, 3}, {0, 7}, std::nullopt},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(helix::FilamentMapper::reprint_remap(r.routing, r.tools) == r.remap);
    }
}

// One source for "which head does this tool default to"
//
// FilamentMapper::identity_filtered_remap() decides which mappings are genuine
// remaps worth emitting by asking FirmwareRouting::head(). preprint_gcode()
// decides which head each emitted tool lands on. They must answer from the same
// table: if they ever disagree, a tool is filtered out as "identity" by one and
// resolved to a different head by the other, and the print silently runs from
// the wrong head.

TEST_CASE("Snapmaker preprint skips a tool the routing gives no head", "[snapmaker][preprint]") {
    // routing.head(-1) is -1, "this tool has no head". Emitting it would write
    // MAP_EXTRUDER=-1, which the firmware's bounds check (>= PHYSICAL_EXTRUDER_NUM)
    // lets through and Python then applies to extruder_map_table[-1] — the LAST
    // entry. Dropping it is the only safe answer.
    const std::string g = helix::AmsBackendSnapmaker::preprint_gcode({-1, 2}, {});
    CHECK(g.find("MAP_EXTRUDER=-1") == std::string::npos);
    CHECK(g.find("CONFIG_EXTRUDER=-1") == std::string::npos);
    CHECK(g.find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=2 MAP_EXTRUDER=2") != std::string::npos);
    CHECK(g.find("SET_PRINT_USED_EXTRUDERS EXTRUDERS=2") != std::string::npos);
}
