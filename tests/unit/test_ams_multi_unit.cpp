// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_types.h"
#include "test_helpers/afc_test_fixtures.h"
#include "test_helpers/happy_hare_test_fixtures.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Units of the given sizes, slots numbered across them.
static helix::AmsSystemInfo make_multi_unit_info(const std::vector<int>& slots_per_unit) {
    helix::AmsSystemInfo info;
    int global_offset = 0;
    for (int size : slots_per_unit) {
        helix::AmsUnit unit;
        unit.unit_index = static_cast<int>(info.units.size());
        unit.name = "Box Turtle " + std::to_string(unit.unit_index + 1);
        unit.slot_count = size;
        unit.first_slot_global_index = global_offset;
        for (int s = 0; s < size; ++s) {
            helix::SlotInfo slot;
            slot.slot_index = s;
            slot.global_index = global_offset + s;
            unit.slots.push_back(slot);
        }
        info.units.push_back(unit);
        global_offset += size;
    }
    info.total_slots = global_offset;
    return info;
}

TEST_CASE("AmsSystemInfo finds units and slots at every unit boundary", "[ams][multi-unit]") {
    const helix::AmsSystemInfo empty;
    CHECK_FALSE(empty.is_multi_unit());
    CHECK(empty.unit_count() == 0);
    CHECK_FALSE(make_multi_unit_info({4}).is_multi_unit());

    auto info = make_multi_unit_info({4, 6});
    CHECK(info.is_multi_unit());
    CHECK(info.unit_count() == 2);

    for (auto [slot, unit] : {std::pair{0, 0}, {3, 0}, {4, 1}, {9, 1}}) {
        CAPTURE(slot);
        const auto* found = info.get_unit_for_slot(slot);
        REQUIRE(found != nullptr);
        CHECK(found->unit_index == unit);
        info.current_slot = slot;
        CHECK(info.get_active_unit_index() == unit);
    }
    for (int slot : {-1, 10}) {
        CAPTURE(slot);
        CHECK(info.get_unit_for_slot(slot) == nullptr);
        CHECK(info.get_slot_global(slot) == nullptr);
        info.current_slot = slot;
        CHECK(info.get_active_unit_index() == -1);
    }

    REQUIRE(info.get_unit(1) != nullptr);
    CHECK(info.get_unit(1)->name == "Box Turtle 2");
    CHECK(info.get_unit(-1) == nullptr);
    CHECK(info.get_unit(2) == nullptr);

    REQUIRE(info.get_slot_global(9) != nullptr);
    CHECK(info.get_slot_global(9)->slot_index == 5);
    CHECK(info.get_slot_global(9)->global_index == 9);
}

TEST_CASE("AFC builds one AmsUnit per reported unit", "[ams][multi-unit][afc]") {
    struct Row {
        const char* name;
        bool units_array; // false: lanes only, no AFC.units
        std::vector<int> sizes;
        std::vector<int> firsts;
        int total;
    };
    const Row rows[] = {
        {"no units array", false, {4}, {0}, 4},          {"one unit", true, {4}, {0}, 4},
        {"two equal units", true, {4, 4}, {0, 4}, 8},    {"4 + 6", true, {4, 6}, {0, 4}, 10},
        {"three units", true, {4, 4, 4}, {0, 4, 8}, 12},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        helix::AmsBackendAfcTestHelper helper;
        if (row.units_array) {
            std::vector<std::string> lanes;
            std::vector<std::string> hubs;
            nlohmann::json units = nlohmann::json::array();
            for (int size : row.sizes) {
                hubs.push_back("Turtle_" + std::to_string(hubs.size() + 1));
                std::vector<std::string> own;
                for (int i = 0; i < size; ++i) {
                    own.push_back("lane" + std::to_string(lanes.size() + 1));
                    lanes.push_back(own.back());
                }
                units.push_back({{"name", hubs.back()}, {"lanes", own}});
            }
            helper.set_discovered_lanes(lanes, hubs);
            helper.feed_afc_state({{"units", units}});
        } else {
            helper.initialize_test_lanes(row.total);
        }

        const auto info = helper.get_system_info();
        REQUIRE(info.units.size() == row.sizes.size());
        CHECK(info.total_slots == row.total);
        CHECK(info.is_multi_unit() == (row.sizes.size() > 1));
        for (size_t u = 0; u < row.sizes.size(); ++u) {
            const auto& unit = info.units[u];
            CHECK(unit.unit_index == static_cast<int>(u));
            CHECK(unit.slot_count == row.sizes[u]);
            CHECK(unit.first_slot_global_index == row.firsts[u]);
            if (row.units_array) {
                CHECK(unit.name.find("Turtle_" + std::to_string(u + 1)) != std::string::npos);
            }
            for (int local = 0; local < row.sizes[u]; ++local) {
                const auto* slot = info.get_slot_global(row.firsts[u] + local);
                REQUIRE(slot != nullptr);
                CHECK(slot->global_index == row.firsts[u] + local);
                CHECK(slot->slot_index == local);
            }
        }
    }
}

TEST_CASE("Happy Hare splits comma-separated num_gates into units, data with each gate",
          "[ams][multi-unit][happy-hare]") {
    helix::AmsBackendHappyHareTestHelper helper;
    helper.test_parse_mmu_state(
        {{"num_units", 2},
         {"num_gates", "4,4"},
         {"gate_status", {1, 1, 0, -1, 1, 1, 1, 0}},
         {"gate_color_rgb",
          {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF, 0xFFA500, 0x800080}},
         {"gate_material", {"PLA", "PETG", "ABS", "PLA", "TPU", "PLA", "PETG", "ABS"}},
         {"gate", -1},
         {"tool", -1},
         {"filament", "Unloaded"},
         {"action", "Idle"}});

    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    CHECK(info.total_slots == 8);
    CHECK(info.units[0].slot_count == 4);
    CHECK(info.units[0].first_slot_global_index == 0);
    CHECK(info.units[1].unit_index == 1);
    CHECK(info.units[1].slot_count == 4);
    CHECK(info.units[1].first_slot_global_index == 4);

    const auto* first = info.get_slot_global(0);
    REQUIRE(first != nullptr);
    CHECK(first->status == helix::SlotStatus::AVAILABLE);
    CHECK(first->color_rgb == 0xFF0000);
    CHECK(first->material == "PLA");

    const auto* fifth = info.get_slot_global(4);
    REQUIRE(fifth != nullptr);
    CHECK(fifth->slot_index == 0);
    CHECK(fifth->color_rgb == 0xFF00FF);
    CHECK(fifth->material == "TPU");
}

TEST_CASE("Happy Hare without per-unit gate counts gives the last unit the remainder",
          "[ams][multi-unit][happy-hare]") {
    helix::AmsBackendHappyHareTestHelper helper;
    helper.test_parse_mmu_state({{"num_units", 3},
                                 {"gate_status", {1, 1, 0, -1, 1, 1, 1, 0, 1, -1}},
                                 {"gate", -1},
                                 {"tool", -1},
                                 {"filament", "Unloaded"},
                                 {"action", "Idle"}});

    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 3);
    CHECK(info.units[0].slot_count == 3);
    CHECK(info.units[1].slot_count == 3);
    CHECK(info.units[2].slot_count == 4);
    CHECK(info.units[1].first_slot_global_index == 3);
    CHECK(info.units[2].first_slot_global_index == 6);
    CHECK(info.total_slots == 10);
}
