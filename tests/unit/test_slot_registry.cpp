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

TEST_CASE("SlotRegistry reorganize moves, drops and adds slots", "[slot_registry][reorganize]") {
    SlotRegistry reg;
    reg.initialize("Unit_A", {"s0", "s1", "s2"});
    reg.get_mut(1)->info.color_rgb = 0xFF0000;
    reg.get_mut(1)->info.material = "PLA";
    reg.get_mut(1)->info.status = helix::SlotStatus::AVAILABLE;
    reg.get_mut(1)->endless_spool_backup = 2;

    reg.reorganize({{"Unit_B", {"s1"}}, {"Unit_Z", {"s0", "s3"}}});

    REQUIRE(reg.slot_count() == 3);
    const auto* s1 = reg.find_by_name("s1"); // moved from 1 to 0
    REQUIRE(s1 != nullptr);
    CHECK(s1->global_index == 0);
    CHECK(s1->unit_index == 0);
    CHECK(s1->info.slot_index == 0);
    CHECK(s1->info.color_rgb == 0xFF0000);
    CHECK(s1->info.material == "PLA");
    CHECK(s1->info.status == helix::SlotStatus::AVAILABLE);
    CHECK(s1->endless_spool_backup == 2);

    const auto* s0 = reg.find_by_name("s0");
    REQUIRE(s0 != nullptr);
    CHECK(s0->global_index == 1);
    CHECK(s0->unit_index == 1);
    CHECK(s0->info.slot_index == 0);

    CHECK(reg.index_of("s2") == -1);
    const auto* s3 = reg.find_by_name("s3");
    REQUIRE(s3 != nullptr);
    CHECK(s3->info.status == helix::SlotStatus::UNKNOWN);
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

TEST_CASE("SlotRegistry build_system_info keeps the base's own fields",
          "[slot_registry][snapshot]") {
    SlotRegistry reg;
    reg.initialize_units({{"Unit_A", {"s0", "s1"}}, {"Unit_B", {"s2"}}});
    reg.get_mut(0)->info.material = "PLA";
    reg.set_tool_mapping(2, 0);
    reg.set_tool_mapping(0, 1);

    helix::AmsSystemInfo base;
    base.version = "1.2.3";
    base.filament_runout = true;
    base.action = helix::AmsAction::ERROR;
    base.total_slots = 99;
    base.tool_to_slot_map = {7, 7, 7};
    helix::AmsUnit stale;
    stale.name = "Pretty A";
    stale.display_name = "Box A";
    stale.connected = true;
    stale.slot_count = 9;
    stale.first_slot_global_index = 40;
    stale.slots.resize(9);
    base.units.push_back(stale);

    auto info = reg.build_system_info(base);

    // Everything the registry does not own passes through.
    CHECK(info.version == "1.2.3");
    CHECK(info.filament_runout);
    CHECK(info.action == helix::AmsAction::ERROR);
    REQUIRE(info.units.size() == 2);
    CHECK(info.units[0].name == "Pretty A");
    CHECK(info.units[0].display_name == "Box A");
    CHECK(info.units[0].connected);

    // Slot-owned fields come from the registry.
    CHECK(info.total_slots == 3);
    CHECK(info.tool_to_slot_map == std::vector<int>{2, 0});
    CHECK(info.units[0].unit_index == 0);
    CHECK(info.units[0].slot_count == 2);
    CHECK(info.units[0].first_slot_global_index == 0);
    REQUIRE(info.units[0].slots.size() == 2);
    CHECK(info.units[0].slots[0].material == "PLA");

    // A unit the base lacks is built from the registry alone.
    CHECK(info.units[1].name == "Unit_B");
    CHECK(info.units[1].unit_index == 1);
    CHECK(info.units[1].first_slot_global_index == 2);
    CHECK(info.units[1].slots.size() == 1);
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

// AFC's discovery order need not be the order units are shown in.
TEST_CASE("SlotRegistry mixed topology slot index correctness", "[slot_registry][regression]") {
    const std::vector<std::string> turtle{"lane0", "lane1", "lane2", "lane3"};
    const std::vector<std::string> ams1{"lane4", "lane5", "lane6", "lane7"};
    const std::vector<std::string> ams2{"lane8", "lane9", "lane10", "lane11"};
    SlotRegistry reg;
    reg.initialize_units(
        {{"OpenAMS AMS_1", ams1}, {"OpenAMS AMS_2", ams2}, {"Box_Turtle Turtle_1", turtle}});
    reg.reorganize(
        {{"Box_Turtle Turtle_1", turtle}, {"OpenAMS AMS_1", ams1}, {"OpenAMS AMS_2", ams2}});

    const char* units[] = {"Box_Turtle Turtle_1", "OpenAMS AMS_1", "OpenAMS AMS_2"};
    for (int i = 0; i < 12; ++i) {
        CAPTURE(i);
        const std::string name = "lane" + std::to_string(i);
        CHECK(reg.name_of(i) == name);
        CHECK(reg.index_of(name) == i);
        CHECK(reg.unit(i / 4).name == units[i / 4]);
        CHECK(reg.unit(i / 4).first_slot == i / 4 * 4);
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
