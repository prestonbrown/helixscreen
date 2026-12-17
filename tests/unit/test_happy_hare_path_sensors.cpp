// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Happy Hare's path sensors: every spelling of a sensor name read onto the path, the `sensors`
// dict and the filament_switch_sensor objects merged into one list, what filament_pos expects
// of each, the 4.3 homing target, and the MMU_SENSORS command a toggle sends.

#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_backend_happy_hare.h"
#include "ams_path_sensors.h"
#include "happy_hare_status_parse.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackendHappyHareTestHelper;
using helix::PathSensor;
using helix::PathSensorPlace;
using helix::PathSensorState;
using json = nlohmann::json;

namespace {

const PathSensor* sensor_with_id(const std::vector<PathSensor>& all, const std::string& id) {
    const auto it =
        std::find_if(all.begin(), all.end(), [&](const PathSensor& s) { return s.id == id; });
    return it == all.end() ? nullptr : &*it;
}

std::vector<std::string> ids_of(const std::vector<PathSensor>& all) {
    std::vector<std::string> ids;
    for (const auto& s : all) {
        ids.push_back(s.id);
    }
    return ids;
}

/// A v4 frame with gate 1 selected at @p pos and the selected gate's sensors dict, aliases
/// included as Happy Hare 4 publishes them.
json v4_frame(int pos, bool toolhead) {
    return json{{"gate", 1},
                {"filament_pos", pos},
                {"tangle_prevention", nullptr},
                {"sensors",
                 {{"mmu_entry", true},
                  {"mmu_exit", true},
                  {"mmu_shared_exit", true},
                  {"mmu_pre_gate", true},
                  {"mmu_gear", true},
                  {"mmu_gate", true},
                  {"filament_compression", false},
                  {"encoder", true},
                  {"extruder", true},
                  {"toolhead", toolhead}}}};
}

void feed_objects(AmsBackendHappyHareTestHelper& b, const json& objects) {
    json notification;
    notification["params"] = json::array({objects, 0.0});
    helix::HappyHareTestAccess::handle_status_update(b, notification);
}

} // namespace

TEST_CASE("Happy Hare sensor names read onto the path across v3 and v4",
          "[ams][happy_hare][path-sensors]") {
    using helix::happy_hare::classify_sensor_name;
    struct Row {
        const char* name;
        PathSensorPlace place;
        int gate;
        const char* prefix;
    };
    const Row rows[] = {
        {"mmu_entry_3", PathSensorPlace::LaneEntry, 3, ""},
        {"mmu_pre_gate_11", PathSensorPlace::LaneEntry, 11, ""},
        {"mmu_entry", PathSensorPlace::LaneEntry, -1, ""},
        {"mmu_exit_0", PathSensorPlace::LaneExit, 0, ""},
        {"mmu_gear_2", PathSensorPlace::LaneExit, 2, ""},
        {"unit1:mmu_shared_exit", PathSensorPlace::HubOutput, -1, "unit1"},
        {"mmu_gate", PathSensorPlace::HubOutput, -1, ""},
        {"extruder", PathSensorPlace::ExtruderEntry, -1, ""},
        {"th0:toolhead", PathSensorPlace::Toolhead, -1, "th0"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto parsed = classify_sensor_name(row.name);
        REQUIRE(parsed.has_value());
        CHECK(parsed->place == row.place);
        CHECK(parsed->gate == row.gate);
        CHECK(parsed->prefix == row.prefix);
    }
    for (const char* other : {"filament_compression", "filament_tension", "encoder",
                              "mmu_gear_touch", "mmu_entry_x", "mmu_shared_exit_2", "fsensor"}) {
        INFO(other);
        CHECK_FALSE(classify_sensor_name(other).has_value());
    }
}

TEST_CASE("The sensors dict and the sensor objects make one list, each sensor once",
          "[ams][happy_hare][path-sensors]") {
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates(4);
    b.feed_mmu_status(v4_frame(10, false));
    feed_objects(
        b,
        {{"filament_switch_sensor mmu_entry_0", {{"filament_detected", true}, {"enabled", true}}},
         {"filament_switch_sensor mmu_entry_2", {{"filament_detected", false}, {"enabled", false}}},
         {"filament_switch_sensor fsensor", {{"filament_detected", true}}}});

    const auto all = b.path_sensors();
    CHECK(ids_of(all) == std::vector<std::string>{"mmu_entry_0", "mmu_entry_1", "mmu_exit_1",
                                                  "mmu_entry_2", "mmu_shared_exit", "extruder",
                                                  "toolhead"});
    REQUIRE(sensor_with_id(all, "mmu_entry_2"));
    CHECK(sensor_with_id(all, "mmu_entry_2")->state == PathSensorState::Disabled);
    REQUIRE(sensor_with_id(all, "toolhead"));
    CHECK(sensor_with_id(all, "toolhead")->state == PathSensorState::Empty);
    CHECK(sensor_with_id(all, "mmu_exit_1")->slot == 1);
    CHECK(sensor_with_id(all, "mmu_shared_exit")->unit == 0);
}

TEST_CASE("filament_pos sets what each shared sensor should read",
          "[ams][happy_hare][path-sensors]") {
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates(4);

    struct Row {
        int pos;
        std::optional<bool> gate, extruder, toolhead;
    };
    // Happy Hare's own table: shared exit from HOMED_GATE (1), extruder from HOMED_ENTRY (5),
    // toolhead from HOMED_TS (8); an unknown position expects nothing.
    const Row rows[] = {{-1, std::nullopt, std::nullopt, std::nullopt},
                        {0, false, false, false},
                        {1, true, false, false},
                        {4, true, false, false},
                        {5, true, true, false},
                        {7, true, true, false},
                        {8, true, true, true},
                        {10, true, true, true}};
    for (const Row& row : rows) {
        INFO("filament_pos " << row.pos);
        b.feed_mmu_status(v4_frame(row.pos, true));
        const auto all = b.path_sensors();
        CHECK(sensor_with_id(all, "mmu_shared_exit")->expected == row.gate);
        CHECK(sensor_with_id(all, "extruder")->expected == row.extruder);
        CHECK(sensor_with_id(all, "toolhead")->expected == row.toolhead);
        CHECK_FALSE(sensor_with_id(all, "mmu_entry_1")->expected.has_value());
    }
}

TEST_CASE("A null in the sensors dict is a disabled sensor", "[ams][happy_hare][path-sensors]") {
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates(4);
    json frame = v4_frame(10, true);
    frame["sensors"]["toolhead"] = nullptr;
    b.feed_mmu_status(frame);
    CHECK(sensor_with_id(b.path_sensors(), "toolhead")->state == PathSensorState::Disabled);
}

TEST_CASE("A sensor object's fields arrive apart and combine", "[ams][happy_hare][path-sensors]") {
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates(4);
    feed_objects(b, {{"filament_switch_sensor mmu_exit_3", {{"enabled", false}}}});
    CHECK(sensor_with_id(b.path_sensors(), "mmu_exit_3")->state == PathSensorState::Disabled);
    feed_objects(b, {{"filament_switch_sensor mmu_exit_3", {{"filament_detected", true}}}});
    CHECK(sensor_with_id(b.path_sensors(), "mmu_exit_3")->state == PathSensorState::Disabled);
    feed_objects(b, {{"filament_switch_sensor mmu_exit_3", {{"enabled", true}}}});
    CHECK(sensor_with_id(b.path_sensors(), "mmu_exit_3")->state == PathSensorState::Triggered);
}

TEST_CASE("v3 names land on the same sensors and cannot be toggled",
          "[ams][happy_hare][path-sensors]") {
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates(4);
    b.feed_mmu_status({{"gate", 0},
                       {"filament_pos", 0},
                       {"sensors",
                        {{"mmu_pre_gate_0", true},
                         {"mmu_pre_gate_1", false},
                         {"mmu_gate", false},
                         {"extruder", false},
                         {"toolhead", false}}}});
    const auto all = b.path_sensors();
    CHECK(ids_of(all) == std::vector<std::string>{"mmu_entry_0", "mmu_entry_1", "mmu_shared_exit",
                                                  "extruder", "toolhead"});
    CHECK(std::none_of(all.begin(), all.end(), [](const PathSensor& s) { return s.can_toggle; }));
}

TEST_CASE("The homing move's endstop marks its sensor", "[ams][happy_hare][path-sensors]") {
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates(4);
    b.feed_mmu_status(v4_frame(4, false));
    b.feed_mmu_status({{"homing", {{"endstops", {"tool0:toolhead"}}, {"triggered", true}}}});
    auto all = b.path_sensors();
    CHECK(sensor_with_id(all, "toolhead")->homing_target);
    CHECK_FALSE(sensor_with_id(all, "extruder")->homing_target);

    b.feed_mmu_status({{"homing", nullptr}});
    all = b.path_sensors();
    CHECK(
        std::none_of(all.begin(), all.end(), [](const PathSensor& s) { return s.homing_target; }));
}

TEST_CASE("A toggle names the sensor the way MMU_SENSORS resolves it",
          "[ams][happy_hare][path-sensors]") {
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates(4);
    b.feed_mmu_status(v4_frame(10, true));

    REQUIRE(b.set_path_sensor_enabled("mmu_exit_1", false).success());
    REQUIRE(b.set_path_sensor_enabled("mmu_shared_exit", true).success());
    REQUIRE(b.set_path_sensor_enabled("toolhead", false).success());
    CHECK(b.captured_gcodes == std::vector<std::string>{
                                   "MMU_SENSORS SENSOR=mmu_exit_1 ENABLE=0",
                                   "MMU_SENSORS SENSOR=mmu_shared_exit UNIT=0 ENABLE=1",
                                   "MMU_SENSORS SENSOR=toolhead UNIT=0 ENABLE=0",
                               });
    CHECK_FALSE(b.set_path_sensor_enabled("mmu_entry_9", false).success());
}

namespace {

/// Two units of two gates each, named as their [mmu_unit <name>] sections are.
void name_units(AmsBackendHappyHareTestHelper& b, const char* first, const char* second) {
    b.initialize_test_gates_multi({2, 2});
    helix::HappyHareTestAccess::apply_selector_type_config(
        b, json::object(),
        json{{"num_units", 2},
             {"unit_0", {{"name", first}, {"num_gates", 2}, {"first_gate", 0}}},
             {"unit_1", {{"name", second}, {"num_gates", 2}, {"first_gate", 2}}}});
}

const PathSensor* hub_of_unit(const std::vector<PathSensor>& all, int unit) {
    const auto it = std::find_if(all.begin(), all.end(), [&](const PathSensor& s) {
        return s.place == PathSensorPlace::HubOutput && s.unit == unit;
    });
    return it == all.end() ? nullptr : &*it;
}

} // namespace

TEST_CASE("A unit's shared exit belongs to the unit its prefix names",
          "[ams][happy_hare][path-sensors]") {
    struct Names {
        const char* first;
        const char* second;
    };
    // Names that read as indexes, off by one, and names that read as nothing.
    const Names cases[] = {{"unit1", "unit2"}, {"ercf", "Tradrack"}};
    for (const auto& names : cases) {
        CAPTURE(names.first, names.second);
        AmsBackendHappyHareTestHelper b;
        name_units(b, names.first, names.second);
        b.feed_mmu_status(v4_frame(10, true));
        feed_objects(b, {{fmt::format("filament_switch_sensor {}:mmu_shared_exit", names.first),
                          {{"filament_detected", true}, {"enabled", true}}},
                         {fmt::format("filament_switch_sensor {}:mmu_shared_exit", names.second),
                          {{"filament_detected", false}, {"enabled", false}}}});

        const auto all = b.path_sensors();
        const auto hubs = std::count_if(all.begin(), all.end(), [](const PathSensor& s) {
            return s.place == PathSensorPlace::HubOutput;
        });
        CHECK(hubs == 2);
        REQUIRE(hub_of_unit(all, 0));
        REQUIRE(hub_of_unit(all, 1));
        CHECK(hub_of_unit(all, 0)->state == PathSensorState::Triggered);
        CHECK(hub_of_unit(all, 1)->state == PathSensorState::Disabled);

        // The qualified name reaches exactly that unit's sensor, whatever the unit is called.
        b.captured_gcodes.clear();
        REQUIRE(b.set_path_sensor_enabled(hub_of_unit(all, 1)->id, true).success());
        CHECK(b.captured_gcodes ==
              std::vector<std::string>{
                  fmt::format("MMU_SENSORS SENSOR={}:mmu_shared_exit ENABLE=1", names.second)});
    }
}

TEST_CASE("Sensor objects read before the unit list land on their units once it arrives",
          "[ams][happy_hare][path-sensors]") {
    // Moonraker sends an object again only when it changes, so the first frames are all the
    // backend gets of a sensor that holds still.
    AmsBackendHappyHareTestHelper b;
    b.initialize_test_gates_multi({2, 2});
    b.feed_mmu_status(v4_frame(10, true));
    feed_objects(b, {{"filament_switch_sensor ercf:mmu_shared_exit",
                      {{"filament_detected", true}, {"enabled", true}}},
                     {"filament_switch_sensor tradrack:mmu_shared_exit",
                      {{"filament_detected", false}, {"enabled", true}}}});

    helix::HappyHareTestAccess::apply_selector_type_config(
        b, json::object(),
        json{{"num_units", 2},
             {"unit_0", {{"name", "ercf"}, {"num_gates", 2}, {"first_gate", 0}}},
             {"unit_1", {{"name", "tradrack"}, {"num_gates", 2}, {"first_gate", 2}}}});

    const auto all = b.path_sensors();
    REQUIRE(hub_of_unit(all, 0));
    REQUIRE(hub_of_unit(all, 1));
    CHECK(hub_of_unit(all, 0)->state == PathSensorState::Triggered);
    CHECK(hub_of_unit(all, 1)->state == PathSensorState::Empty);
}
