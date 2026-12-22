// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_system_tool_layout.cpp
 * @brief compute_system_tool_layout(): which physical nozzle each unit and tool lands on
 *
 * A HUB unit's lanes carry tool numbers of their own but share one nozzle.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_wire.h"
#include "ams_backend_mock.h"
#include "ams_types.h"
#include "display_numbering.h"
#include "ui/ams_drawing_utils.h"

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsSystemInfo;
using helix::AmsType;
using helix::AmsUnit;
using helix::PathTopology;
using helix::SlotInfo;
using namespace ams_draw;

namespace {

const std::vector<std::string> kHeads{"extruder", "extruder1", "extruder2", "extruder3"};

// One lane per entry of @p tools; @p extruders names each lane's, or is empty.
AmsUnit unit(PathTopology topology, const std::vector<int>& tools,
             const std::vector<std::string>& extruders = {}, int hub_tool_label = -1) {
    AmsUnit u;
    u.topology = topology;
    u.hub_tool_label = hub_tool_label;
    u.slot_count = static_cast<int>(tools.size());
    for (int s = 0; s < u.slot_count; ++s) {
        SlotInfo slot;
        slot.slot_index = s;
        slot.mapped_tool = tools[s];
        if (!extruders.empty())
            slot.extruder_name = extruders[s];
        u.slots.push_back(slot);
    }
    return u;
}

// The units in order, indexed and with slots numbered across them.
AmsSystemInfo system_of(AmsType type, std::vector<AmsUnit> units) {
    AmsSystemInfo info;
    info.type = type;
    for (auto& u : units) {
        u.unit_index = static_cast<int>(info.units.size());
        u.first_slot_global_index = info.total_slots;
        for (auto& slot : u.slots) {
            slot.global_index = info.total_slots++;
        }
        info.units.push_back(u);
    }
    return info;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "SystemToolLayout: the mixed AFC rig puts every tool on one of six nozzles",
                 "[ams][tool_layout]") {
    // A Box Turtle with four heads and two hub units, every lane mapped to a tool of its own.
    helix::test::StartedAfc<> backend(helix::test::afc_rig("mixed"));
    const auto layout = compute_system_tool_layout(backend.get_system_info(), &backend);

    CHECK(layout.total_physical_tools == 6);
    REQUIRE(layout.units.size() == 3);
    for (auto [u, first, count] : {std::tuple{0, 0, 4}, {1, 4, 1}, {2, 5, 1}}) {
        CAPTURE(u);
        CHECK(layout.units[u].first_physical_tool == first);
        CHECK(layout.units[u].tool_count == count);
    }
    for (int v = 0; v < 12; ++v) {
        CAPTURE(v);
        REQUIRE(layout.virtual_to_physical.count(v) == 1);
        CHECK(layout.virtual_to_physical.at(v) == (v < 4 ? v : (v < 8 ? 4 : 5)));
    }
}

TEST_CASE("SystemToolLayout: nozzles per unit and tool", "[ams][tool_layout][mixed][edge]") {
    constexpr auto kHub = PathTopology::HUB;
    constexpr auto kParallel = PathTopology::PARALLEL;
    AmsUnit all_direct = unit(PathTopology::MIXED, {0, 1, 2, 3});
    all_direct.lane_is_hub_routed = {false, false, false, false};
    AmsUnit all_hub = unit(PathTopology::MIXED, {0, 1, 2, 3});
    all_hub.lane_is_hub_routed = {true, true, true, true};

    struct Row {
        const char* name;
        std::vector<AmsUnit> units;
        int nozzles;
        std::vector<int> firsts;
        std::vector<int> counts;
        // nullopt: not part of this row's rule.
        std::optional<std::unordered_map<int, int>> tool_to_nozzle;
        std::optional<std::vector<int>> labels;
    };
    const Row rows[] = {
        {"no units", {}, 0, {}, {}, std::unordered_map<int, int>{}, std::vector<int>{}},
        {"parallel with no tool data", {unit(kParallel, {-1, -1, -1, -1})}, 4, {0}, {4}, {}, {}},
        // An unwired hub places no nozzle, never a phantom toolhead.
        {"hub with no tool data", {unit(kHub, {-1, -1, -1, -1})}, 0, {0}, {0}, {}, {}},
        // The hub label names the badge but is no virtual tool: it could collide
        // with another unit's range.
        {"hub tool label",
         {unit(kHub, {8, 9, 10, 11}, {}, 5)},
         1,
         {0},
         {1},
         std::unordered_map<int, int>{{8, 0}, {9, 0}, {10, 0}, {11, 0}},
         std::vector<int>{5}},
        {"three hubs sharing a label",
         {unit(kHub, {0, 0, 0, 0}, {}, 0), unit(kHub, {0, 0, 0, 0}, {}, 0),
          unit(kHub, {0, 0, 0, 0}, {}, 0)},
         1,
         {0, 0, 0},
         {1, 1, 1},
         std::unordered_map<int, int>{{0, 0}},
         std::vector<int>{0}},
        {"two hubs with their own labels",
         {unit(kHub, {0, 0, 0, 0}, {}, 0), unit(kHub, {1, 1, 1, 1}, {}, 1)},
         2,
         {0, 1},
         {1, 1},
         {},
         std::vector<int>{0, 1}},
        {"parallel lanes sharing a tool",
         {unit(kParallel, {0, 1, 2, 2})},
         3,
         {0},
         {3},
         std::unordered_map<int, int>{{0, 0}, {1, 1}, {2, 2}},
         std::vector<int>{0, 1, 2}},
        // #364: two tools on one extruder are one nozzle, labeled by the lower.
        {"parallel lanes sharing an extruder",
         {unit(kParallel, {0, 2, 1, 3}, {"extruder", "extruder1", "extruder2", "extruder2"})},
         3,
         {0},
         {3},
         std::unordered_map<int, int>{{0, 0}, {2, 1}, {1, 2}, {3, 2}},
         std::vector<int>{0, 2, 1}},
        // #363: a lane remapped to T11 ranks within its unit and adds no nozzles.
        {"parallel units with remapped lanes",
         {unit(kParallel, {1, 0, 2, 3, 4, 11}), unit(kParallel, {5, 6, 7, 8, 9, 10})},
         12,
         {0, 6},
         {6, 6},
         std::unordered_map<int, int>{{0, 0},
                                      {1, 1},
                                      {2, 2},
                                      {3, 3},
                                      {4, 4},
                                      {11, 5},
                                      {5, 6},
                                      {6, 7},
                                      {7, 8},
                                      {8, 9},
                                      {9, 10},
                                      {10, 11}},
         {}},
        {"mixed, every lane direct", {all_direct}, 4, {0}, {4}, {}, {}},
        {"mixed, every lane through the hub", {all_hub}, 1, {0}, {1}, {}, {}},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        const auto layout = compute_system_tool_layout(system_of(AmsType::AFC, row.units), nullptr);
        CHECK(layout.total_physical_tools == row.nozzles);
        REQUIRE(layout.units.size() == row.counts.size());
        for (size_t u = 0; u < row.counts.size(); ++u) {
            CAPTURE(u);
            CHECK(layout.units[u].first_physical_tool == row.firsts[u]);
            CHECK(layout.units[u].tool_count == row.counts[u]);
            if (row.counts[u] == 0)
                CHECK(layout.units[u].hub_group == -1);
        }
        if (row.tool_to_nozzle)
            CHECK(layout.virtual_to_physical == *row.tool_to_nozzle);
        if (row.labels)
            CHECK(layout.physical_to_virtual_label == *row.labels);
    }
}

TEST_CASE("SystemToolLayout: a unit feeding one nozzle stands left of one fanning out from it",
          "[ams][tool_layout]") {
    // multiACE: the feeders go to their own heads and an ACE feeds the first head too. On the
    // left, the ACE's line drops straight to that head; on the right it crosses every feeder's.
    const auto layout = compute_system_tool_layout(
        system_of(AmsType::SNAPMAKER,
                  {unit(PathTopology::PARALLEL, {0, 1, 2, 3}, kHeads),
                   unit(PathTopology::HUB, {0, 0, 0, 0}, std::vector<std::string>(4, "extruder"))}),
        nullptr);
    REQUIRE(layout.units.size() == 2);
    REQUIRE(layout.units[1].first_physical_tool == layout.units[0].first_physical_tool);
    CHECK(layout.display_order == std::vector<int>{1, 0});
}

TEST_CASE_METHOD(LVGLTestFixture, "SystemToolLayout: HTLF MIXED + Toolchanger PARALLEL total tools",
                 "[ams][tool_layout][mixed][htlf]") {
    helix::test::StartedAfc<> backend(helix::test::afc_rig("htlf"));

    auto info = backend.get_system_info();

    auto layout = compute_system_tool_layout(info, &backend);

    // HTLF: 2 direct + 1 hub group = 3, Toolchanger: 3 parallel = 3, total = 6
    CHECK(layout.total_physical_tools == 6);
    REQUIRE(layout.units.size() == 2);
    CHECK(layout.units[0].tool_count == 3); // HTLF MIXED
    CHECK(layout.units[1].tool_count == 3); // Toolchanger PARALLEL

    // Virtual→physical mapping:
    // HTLF direct lanes sorted: T0→phys0, T2→phys1, hub group (T1)→phys2
    CHECK(layout.virtual_to_physical.at(0) == 0); // T0 direct → phys 0
    CHECK(layout.virtual_to_physical.at(2) == 1); // T2 direct → phys 1
    CHECK(layout.virtual_to_physical.at(1) == 2); // T1 hub → phys 2

    // Toolchanger: T4→phys3, T5→phys4, T6→phys5
    CHECK(layout.virtual_to_physical.at(4) == 3);
    CHECK(layout.virtual_to_physical.at(5) == 4);
    CHECK(layout.virtual_to_physical.at(6) == 5);
}

// The multi AFC rig: a single toolhead must produce 1 nozzle

TEST_CASE_METHOD(LVGLTestFixture, "SystemToolLayout: the multi AFC rig produces 1 physical tool",
                 "[ams][tool_layout]") {
    // A Box Turtle and a Night Owl both feed the one extruder through their
    // hubs, so both units share one physical nozzle position.
    helix::test::StartedAfc<> backend(helix::test::afc_rig("multi"));

    auto info = backend.get_system_info();

    auto layout = compute_system_tool_layout(info, &backend);

    // Single toolhead — must be exactly 1 physical tool
    CHECK(layout.total_physical_tools == 1);

    // Both units should share the same physical nozzle
    REQUIRE(layout.units.size() == 2);
    CHECK(layout.units[0].tool_count == 1);
    CHECK(layout.units[1].tool_count == 1);
    CHECK(layout.units[0].first_physical_tool == 0);
    CHECK(layout.units[1].first_physical_tool == 0);

    // Label should be T0
    REQUIRE(layout.physical_to_virtual_label.size() == 1);
    CHECK(layout.physical_to_virtual_label[0] == 0);
}

TEST_CASE("SystemToolLayout: an absent unit feeds no nozzle and moves no other unit",
          "[ams][tool_layout][ams_draw][1464]") {
    // Two CFS-style HUB boxes, with the box between them held absent.
    AmsUnit held = unit(PathTopology::HUB, {-1, -1, -1, -1});
    held.absent = true;
    const AmsSystemInfo with_gap =
        system_of(AmsType::CFS, {unit(PathTopology::HUB, {0, 1, 2, 3}), held,
                                 unit(PathTopology::HUB, {8, 9, 10, 11})});
    AmsSystemInfo without_gap = with_gap;
    without_gap.units.erase(without_gap.units.begin() + 1);

    const auto gap = compute_system_tool_layout(with_gap, nullptr);
    const auto plain = compute_system_tool_layout(without_gap, nullptr);

    REQUIRE(gap.units.size() == 3);
    CHECK(gap.units[1].tool_count == 0);
    CHECK(gap.total_physical_tools == plain.total_physical_tools);
    CHECK(gap.physical_to_virtual_label == plain.physical_to_virtual_label);
    CHECK(gap.virtual_to_physical == plain.virtual_to_physical);
    for (auto [g, p] : {std::pair{0, 0}, std::pair{2, 1}}) {
        INFO("unit " << g);
        CHECK(gap.units[g].first_physical_tool == plain.units[p].first_physical_tool);
        CHECK(gap.units[g].tool_count == plain.units[p].tool_count);
    }
}

// Hub groups: units whose lanes join one hub on the way to a toolhead

namespace {

// A HUB unit of @p slots lanes on hub @p hub_id and extruder @p extruder, its lanes
// carrying filament groups starting at @p first_group (groups are not toolheads).
AmsUnit hub_unit(int index, int first_slot, int slots, const std::string& hub_id,
                 const std::string& extruder, int first_group) {
    AmsUnit unit;
    unit.unit_index = index;
    unit.slot_count = slots;
    unit.first_slot_global_index = first_slot;
    unit.topology = PathTopology::HUB;
    unit.hub_id = hub_id;
    for (int s = 0; s < slots; ++s) {
        SlotInfo slot;
        slot.slot_index = s;
        slot.global_index = first_slot + s;
        slot.mapped_tool = first_group + s;
        slot.extruder_name = extruder;
        unit.slots.push_back(slot);
    }
    return unit;
}

// Two lanes of two units each: fps (extruder) and fps2 (extruder1).
AmsSystemInfo two_lane_system(const std::string& e0 = "extruder",
                              const std::string& e1 = "extruder1") {
    AmsSystemInfo info;
    info.type = AmsType::OPENAMS;
    info.units = {hub_unit(0, 0, 1, "fps", e0, 5), hub_unit(1, 1, 4, "fps", e0, 6),
                  hub_unit(2, 5, 4, "fps2", e1, 41), hub_unit(3, 9, 4, "fps2", e1, 45)};
    info.total_slots = 13;
    return info;
}

} // namespace

TEST_CASE("SystemToolLayout: units on one lane form one hub group, one per toolhead",
          "[ams][tool_layout][hub_groups]") {
    const auto layout = compute_system_tool_layout(two_lane_system(), nullptr);

    CHECK(layout.total_physical_tools == 2);
    REQUIRE(layout.hub_groups.size() == 2);
    CHECK(layout.hub_groups[0].hub_id == "fps");
    CHECK(layout.hub_groups[0].units == std::vector<int>{0, 1});
    CHECK(layout.hub_groups[0].physical_tool == 0);
    CHECK(layout.hub_groups[1].hub_id == "fps2");
    CHECK(layout.hub_groups[1].units == std::vector<int>{2, 3});
    CHECK(layout.hub_groups[1].physical_tool == 1);

    CHECK(layout.units[0].hub_group == 0);
    CHECK(layout.units[1].hub_group == 0);
    CHECK(layout.units[2].hub_group == 1);
    CHECK(layout.units[3].hub_group == 1);
    CHECK(helix::ui::hub_groups_of_tool(layout, 0) == std::vector<int>{0});
    CHECK(helix::ui::hub_groups_of_tool(layout, 1) == std::vector<int>{1});

    // The canvas tag: 0 is a hub of one unit, a shared hub is its group + 1.
    CHECK(helix::ui::overview_hub_group(layout, 0) == 1);
    CHECK(helix::ui::overview_hub_group(layout, 3) == 2);
    // Every unit of a hub reads the buffer of the hub's first unit.
    CHECK(helix::ui::overview_buffer_unit(layout, 1) == 0);
    CHECK(helix::ui::overview_buffer_unit(layout, 3) == 2);
}

TEST_CASE("SystemToolLayout: a unit with no hub_id is a hub of its own",
          "[ams][tool_layout][hub_groups]") {
    // Two units on one extruder and no hub_id: one toolhead, two hubs.
    AmsSystemInfo info;
    info.type = AmsType::AFC;
    info.units = {hub_unit(0, 0, 4, "", "extruder", 0), hub_unit(1, 4, 4, "", "extruder", 4)};
    info.total_slots = 8;
    auto layout = compute_system_tool_layout(info, nullptr);

    CHECK(layout.total_physical_tools == 1);
    REQUIRE(layout.hub_groups.size() == 2);
    CHECK(layout.hub_groups[0].units == std::vector<int>{0});
    CHECK(layout.hub_groups[1].units == std::vector<int>{1});
    CHECK(helix::ui::hub_groups_of_tool(layout, 0) == std::vector<int>{0, 1});
    CHECK(helix::ui::overview_hub_group(layout, 0) == 0);
    CHECK(helix::ui::overview_hub_group(layout, 1) == 0);
    CHECK(helix::ui::overview_buffer_unit(layout, 1) == 1);

    // A named hub on the same toolhead stays apart from them.
    info.units.push_back(hub_unit(2, 8, 1, "fps", "extruder", 8));
    info.total_slots = 9;
    layout = compute_system_tool_layout(info, nullptr);
    CHECK(layout.total_physical_tools == 1);
    CHECK(layout.hub_groups.size() == 3);
    CHECK(helix::ui::hub_groups_of_tool(layout, 0).size() == 3);
}

TEST_CASE("SystemToolLayout: absent and parallel units have no hub group",
          "[ams][tool_layout][hub_groups]") {
    AmsSystemInfo info = two_lane_system();
    info.units[1].absent = true;
    auto layout = compute_system_tool_layout(info, nullptr);
    CHECK(layout.units[1].hub_group == -1);
    CHECK(layout.hub_groups[0].units == std::vector<int>{0});
    CHECK(helix::ui::overview_hub_group(layout, 1) == 0);
    CHECK(helix::ui::overview_buffer_unit(layout, 1) == -1);

    AmsSystemInfo parallel;
    parallel.type = AmsType::TOOL_CHANGER;
    AmsUnit unit = hub_unit(0, 0, 2, "", "", 0);
    unit.topology = PathTopology::PARALLEL;
    parallel.units = {unit};
    parallel.total_slots = 2;
    layout = compute_system_tool_layout(parallel, nullptr);
    CHECK(layout.hub_groups.empty());
    CHECK(layout.units[0].hub_group == -1);
}

TEST_CASE("Toolhead badges: several toolheads are named by extruder, never by a filament group",
          "[ams][tool_layout][hub_groups]") {
    SECTION("with the extruder identity each lane's toolhead is badged as that head") {
        const AmsSystemInfo info = two_lane_system();
        const auto layout = compute_system_tool_layout(info, nullptr);
        const auto badges = compute_tool_badge_labels(layout, info, -1, -1);
        REQUIRE(badges.labels.size() == layout.physical_to_extruder_name.size());
        for (size_t p = 0; p < badges.labels.size(); ++p) {
            CAPTURE(p);
            CHECK(badges.labels[p] ==
                  helix::ui::active_extruder_head_badge_label(layout.physical_to_extruder_name[p]));
        }
    }

    SECTION("with none the toolhead is its position, not the lane's group") {
        // The lanes carry filament groups 5 and 41, which are not toolheads.
        const AmsSystemInfo info = two_lane_system("", "");
        const auto layout = compute_system_tool_layout(info, nullptr);
        REQUIRE(layout.total_physical_tools == 2);
        const auto badges = compute_tool_badge_labels(layout, info, 5, 0);
        CHECK(badges.labels ==
              std::vector<std::string>{helix::ui::active_toolhead_badge_label_for_tool(0),
                                       helix::ui::active_toolhead_badge_label_for_tool(1)});
    }

    SECTION("one toolhead keeps the lane alias of the active slot") {
        AmsSystemInfo info = two_lane_system("", "");
        info.units.resize(2);
        info.total_slots = 5;
        const auto layout = compute_system_tool_layout(info, nullptr);
        REQUIRE(layout.total_physical_tools == 1);
        const auto badges = compute_tool_badge_labels(layout, info, 2, 0);
        REQUIRE(badges.labels.size() == 1);
        CHECK(badges.labels[0] == helix::ui::tool_label(info.get_slot_global(2)->mapped_tool));
    }
}

TEST_CASE("SystemToolLayout: a PARALLEL unit shares every placed nozzle it names",
          "[ams][tool_layout]") {
    // Head units feed four heads; each of four storage units names all four again.
    const std::vector<AmsUnit> units(5, unit(PathTopology::PARALLEL, {0, 1, 2, 3}, kHeads));
    const auto layout = compute_system_tool_layout(system_of(AmsType::SNAPMAKER, units), nullptr);

    CHECK(layout.total_physical_tools == 4);
    REQUIRE(layout.units.size() == 5);
    for (int u = 1; u <= 4; ++u) {
        CHECK(layout.units[static_cast<size_t>(u)].tool_count == 4);
        CHECK(layout.units[static_cast<size_t>(u)].first_physical_tool == 0);
    }
}

TEST_CASE("SystemToolLayout: a shared unit labels only the nozzles it feeds",
          "[ams][tool_layout]") {
    // Three hubs place nozzles 0-2, then a PARALLEL unit (T7, T9) shares the outer two. The
    // middle nozzle keeps its hub's label.
    const auto layout = compute_system_tool_layout(
        system_of(AmsType::AFC, {unit(PathTopology::HUB, {0}, {"extruder"}),
                                 unit(PathTopology::HUB, {1}, {"extruder1"}),
                                 unit(PathTopology::HUB, {2}, {"extruder2"}),
                                 unit(PathTopology::PARALLEL, {7, 9}, {"extruder", "extruder2"})}),
        nullptr);

    CHECK(layout.total_physical_tools == 3);
    REQUIRE(layout.units.size() == 4);
    CHECK(layout.units[3].tool_count == 2);
    CHECK(layout.units[3].first_physical_tool == 0);
    CHECK(layout.virtual_to_physical.at(7) == 0);
    CHECK(layout.virtual_to_physical.at(9) == 2);
    REQUIRE(layout.physical_to_virtual_label.size() == 3);
    CHECK(layout.physical_to_virtual_label[1] == 1);
}

namespace {

/// A backend that answers per-lane extruder identities for a hand-built MIXED
/// unit: the MIXED branch reads lanes through get_slot_info(), unlike the
/// PARALLEL branch, which reads the unit's own slots.
class NamedLanesMock : public helix::AmsBackendMock {
  public:
    std::map<int, std::pair<int, std::string>> lanes; // global index -> (tool, extruder)

    helix::PathTopology get_unit_topology(int u) const override {
        // The layout prefers the backend's answer over unit.topology, so the
        // stub speaks for every unit: PARALLEL heads, then the MIXED unit.
        return u == 1 ? helix::PathTopology::MIXED : helix::PathTopology::PARALLEL;
    }
    helix::SlotInfo get_slot_info(int gi) const override {
        if (auto it = lanes.find(gi); it != lanes.end()) {
            helix::SlotInfo slot;
            slot.slot_index = gi;
            slot.global_index = gi;
            slot.mapped_tool = it->second.first;
            slot.extruder_name = it->second.second;
            return slot;
        }
        return AmsBackendMock::get_slot_info(gi);
    }
};

} // namespace

TEST_CASE("SystemToolLayout: a MIXED unit shares placed nozzles too", "[ams][tool_layout]") {
    NamedLanesMock backend;
    AmsUnit mixed = unit(PathTopology::MIXED, {4, 5, 6, 7});
    mixed.lane_is_hub_routed = {false, false, true, true};
    const AmsSystemInfo info =
        system_of(AmsType::SNAPMAKER, {unit(PathTopology::PARALLEL, {0, 1, 2, 3}, kHeads), mixed});
    // Direct lanes: one names head 2's placed extruder, one is new. The hub
    // lanes agree on head 1's placed extruder.
    backend.lanes = {
        {4, {4, "extruder1"}}, {5, {5, "extruder9"}}, {6, {6, "extruder"}}, {7, {7, "extruder"}}};

    const auto layout = compute_system_tool_layout(info, &backend);

    // Four placed nozzles plus the one new extruder: five, not seven.
    CHECK(layout.total_physical_tools == 5);
    REQUIRE(layout.units.size() == 2);
    CHECK(layout.units[1].tool_count == 3); // two direct lanes + the hub group
    CHECK(layout.units[1].first_physical_tool == 0);
    CHECK(layout.virtual_to_physical.at(4) == 1); // direct, shared with head 2
    CHECK(layout.virtual_to_physical.at(5) == 4); // direct, new
    CHECK(layout.virtual_to_physical.at(6) == 0); // hub group on head 1's nozzle
}

TEST_CASE("SystemToolLayout: an unwired hub unit feeds no toolhead and a wired one does",
          "[ams][tool_layout]") {
    // A hub naming no tool, extruder or label; a hub on extruder1; a box off the bus.
    const AmsUnit unwired = unit(PathTopology::HUB, {-1, -1, -1, -1});
    const AmsUnit wired =
        unit(PathTopology::HUB, {1, 1, 1, 1}, std::vector<std::string>(4, "extruder1"));
    AmsUnit absent = wired;
    absent.absent = true;

    SECTION("one nozzle: the overview joins every present unit to it") {
        const auto info = system_of(AmsType::ACE, {unwired, wired, absent});
        const auto layout = compute_system_tool_layout(info, nullptr);
        REQUIRE(layout.total_physical_tools == 1);
        REQUIRE(layout.units[0].tool_count == 0);

        CHECK(helix::ui::unit_feeds_toolhead(info, nullptr, 0));
        CHECK(helix::ui::unit_feeds_toolhead(info, nullptr, 1));
        CHECK_FALSE(helix::ui::unit_feeds_toolhead(info, nullptr, 2));
        // The all-units view, and an index past the system, always end at a toolhead.
        CHECK(helix::ui::unit_feeds_toolhead(info, nullptr, -1));
        CHECK(helix::ui::unit_feeds_toolhead(info, nullptr, 99));
    }

    SECTION("several nozzles: the unwired hub joins none") {
        const auto info = system_of(AmsType::ACE, {unwired, wired, absent,
                                                   unit(PathTopology::HUB, {2, 2, 2, 2},
                                                        std::vector<std::string>(4, "extruder2"))});
        const auto layout = compute_system_tool_layout(info, nullptr);
        REQUIRE(layout.total_physical_tools == 2);
        CHECK(layout.units[0].tool_count == 0);
        CHECK(layout.units[1].tool_count == 1);

        CHECK_FALSE(helix::ui::unit_feeds_toolhead(info, nullptr, 0));
        CHECK(helix::ui::unit_feeds_toolhead(info, nullptr, 1));
        CHECK_FALSE(helix::ui::unit_feeds_toolhead(info, nullptr, 2));
        CHECK(helix::ui::unit_feeds_toolhead(info, nullptr, 3));
    }
}
