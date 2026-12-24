// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "slot_registry.h"

#include "../catch_amalgamated.hpp"

using namespace helix::printer;

TEST_CASE("SlotRegistry indexes slots across units", "[slot_registry][init]") {
    SlotRegistry reg;
    REQUIRE_FALSE(reg.is_initialized());
    REQUIRE(reg.slot_count() == 0);
    reg.initialize_units({
        {"Turtle_1", {"lane0", "lane1", "lane2", "lane3"}},
        {"AMS_1", {"lane4", "lane5", "lane6", "lane7"}},
    });

    REQUIRE(reg.is_initialized());
    REQUIRE(reg.slot_count() == 8);
    REQUIRE(reg.unit_count() == 2);
    for (int i = 0; i < 8; ++i) {
        CAPTURE(i);
        const auto* entry = reg.get(i);
        REQUIRE(entry != nullptr);
        const std::string name = "lane" + std::to_string(i);
        CHECK(entry->global_index == i);
        CHECK(entry->info.global_index == i);
        CHECK(entry->info.slot_index == i % 4); // unit-local
        CHECK(entry->unit_index == i / 4);
        CHECK(reg.unit_for_slot(i) == i / 4);
        CHECK(entry->backend_name == name);
        CHECK(reg.name_of(i) == name);
        CHECK(reg.index_of(name) == i);
        CHECK(reg.find_by_name(name) == entry);
        CHECK(reg.is_valid_index(i));
        CHECK(entry->info.mapped_tool == -1);
        CHECK(entry->info.status == helix::SlotStatus::UNKNOWN);
    }
    CHECK(reg.unit(1).name == "AMS_1");
    CHECK(reg.unit(1).first_slot == 4);
    CHECK(reg.unit(1).slot_count == 4);
    CHECK(reg.unit_slot_range(1) == std::make_pair(4, 8));

    for (int bad : {-1, 8}) {
        CAPTURE(bad);
        CHECK_FALSE(reg.is_valid_index(bad));
        CHECK(reg.unit_for_slot(bad) == -1);
        CHECK(reg.name_of(bad) == "");
    }
    CHECK(reg.index_of("nope") == -1);
    CHECK(reg.find_by_name("nope") == nullptr);
}

TEST_CASE("SlotRegistry tool mapping", "[slot_registry][tool_mapping]") {
    SlotRegistry reg;
    reg.initialize("Unit", {"s0", "s1", "s2", "s3"});
    CHECK(reg.tool_for_slot(0) == -1);
    CHECK(reg.slot_for_tool(0) == -1);

    reg.set_tool_mapping(0, 3);
    CHECK(reg.get(0)->info.mapped_tool == 3);
    reg.set_tool_mapping(1, 3); // T3 moves from slot 0 to slot 1
    CHECK(reg.slot_for_tool(3) == 1);
    CHECK(reg.tool_for_slot(0) == -1);
    CHECK(reg.tool_for_slot(1) == 3);

    // TTG-style bulk map: tool -> slot
    reg.set_tool_map({2, 0, 3, 1});
    for (const auto& [tool, slot] : {std::pair{0, 2}, {1, 0}, {2, 3}, {3, 1}}) {
        CAPTURE(tool);
        CHECK(reg.slot_for_tool(tool) == slot);
        CHECK(reg.tool_for_slot(slot) == tool);
    }

    reg.set_tool_mapping(1, 7);
    reg.reorganize({{"A", {"s1"}}, {"B", {"s0", "s2", "s3"}}});
    CHECK(reg.find_by_name("s1")->info.mapped_tool == 7);
    CHECK(reg.slot_for_tool(7) == 0);

    for (int bad : {-1, 99}) {
        CHECK(reg.tool_for_slot(bad) == -1);
        CHECK(reg.slot_for_tool(bad) == -1);
    }
}

TEST_CASE("SlotRegistry endless spool", "[slot_registry][endless_spool]") {
    SlotRegistry reg;
    reg.initialize("Unit", {"s0", "s1", "s2"});

    REQUIRE(reg.backup_for_slot(0) == -1); // default

    reg.set_backup(0, 2);
    REQUIRE(reg.backup_for_slot(0) == 2);

    reg.set_backup(0, -1); // clear
    REQUIRE(reg.backup_for_slot(0) == -1);

    SECTION("invalid index") {
        REQUIRE(reg.backup_for_slot(-1) == -1);
        REQUIRE(reg.backup_for_slot(99) == -1);
    }
}

TEST_CASE("SlotRegistry write_edit reports a field or a mapping change", "[slot_registry]") {
    SlotRegistry reg;
    reg.initialize("Unit", {"s0", "s1"});
    helix::SlotInfo info = reg.get(0)->info;
    CHECK_FALSE(reg.write_edit(0, info));
    info.material = "PETG";
    CHECK(reg.write_edit(0, info));
    info.mapped_tool = 1;
    CHECK(reg.write_edit(0, info));
    CHECK(reg.slot_for_tool(1) == 0);
}
