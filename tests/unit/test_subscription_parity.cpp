// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Pins the whole subscription map MoonrakerDiscoverySequence::build_subscription_objects
// produces for each filament system, keys and field lists, against files under
// tests/fixtures/subscription_parity/. A narrowed field list that silently becomes
// `null` makes Klipper serialize every internal field on every tick, so values are
// compared, not just keys.
//
// HELIX_WRITE_GOLDENS=1 rewrites the files from the current builder output.

#include "../helix_test_fixture.h"
#include "../test_helpers/golden_json.h"
#include "ams_backend.h"
#include "hardware_object_table.h"
#include "moonraker_client_mock.h"
#include "moonraker_discovery_sequence.h"
#include "printer_discovery.h"

#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::MoonrakerDiscoverySequence;
using helix::PrinterDiscovery;
using helix::test::check_against_golden;
using nlohmann::json;

namespace {

/// One printer's object list.
struct Printer {
    json all_objects = json::array({"extruder", "heater_bed", "fan"});
    json status_claim;

    Printer& obj(const std::string& name) {
        all_objects.push_back(name);
        return *this;
    }

    json build() const {
        PrinterDiscovery hw;
        hw.parse_objects(all_objects);
        if (!status_claim.is_null()) {
            hw.settle_status_claims(status_claim);
        }
        return MoonrakerDiscoverySequence::build_subscription_objects(hw);
    }
};

} // namespace

TEST_CASE("subscription objects are unchanged for every backend fixture", "[subscription_parity]") {
    struct Row {
        const char* golden;
        std::vector<std::string> objects;
        json status_claim;
    };
    const Row rows[] = {
        {"plain", {}, {}},
        {"happy_hare", {"mmu"}, {}},
        {"afc_boxturtle",
         {"AFC", "AFC_BoxTurtle Turtle_1", "AFC_stepper lane1", "AFC_stepper lane2",
          "AFC_hub Turtle_1", "AFC_extruder extruder", "AFC_buffer Turtle_1"},
         {}},
        {"ace_named", {"ace_instance_0", "ace_instance_1"}, {}},
        {"ace_plain", {"ace"}, {}},
        {"ace_filament_hub", {"filament_hub"}, {}},
        {"cfs", {"box"}, {}},
        {"snapmaker_batch",
         {"filament_detect", "extruder1", "gcode_macro Auto_Feeding_Batch",
          "gcode_macro _FILAMENT_FEED_VARIABLE"},
         {}},
        {"snapmaker_no_batch", {"filament_detect"}, {}},
        {"qidi_box", {"box_stepper slot0", "box_stepper slot1", "box_extras"}, {}},
#if HELIX_HAS_IFS
        {"ad5x_ifs_module",
         {"ifs", "ifs_materials", "save_variables", "filament_switch_sensor lane1"},
         {}},
        {"ad5x_ifs_zmod",
         {"filament_motion_sensor ifs_motion_sensor", "zmod_ifs_switch_sensor head_switch_sensor",
          "zmod_ifs_motion_sensor ifs_motion_sensor", "zmod_ifs", "zmod_color",
          "gcode_macro END_CHANGE_FILAMENT", "save_variables"},
         {}},
#endif // HELIX_HAS_IFS
        {"openams",
         {"oams_manager"},
         {{"oams_manager", {{"api_version", 1}, {"schema", "openams.manager"}}}}},
        {"toolchanger", {"toolchanger", "tool T0", "tool T1", "extruder1"}, {}},
        {"indx",
         {"indx", "save_variables", "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
          "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL", "gcode_macro LOAD_FILAMENT",
          "gcode_macro T0", "gcode_macro T1"},
         {}},
    };
    for (const Row& row : rows) {
        INFO(row.golden);
        Printer p;
        for (const auto& name : row.objects) {
            p.obj(name);
        }
        p.status_claim = row.status_claim;
        check_against_golden("subscription_parity", row.golden, p.build());
    }

    // Until its status claim settles, an oams_manager may be someone else's object: no
    // backend subscribes it.
    PrinterDiscovery unclaimed;
    unclaimed.parse_objects(Printer{}.obj("oams_manager").all_objects);
    CHECK(helix::AmsBackend::required_status_objects(unclaimed).empty());
}

// Each row of the whole-object contributor table, and the set-if-absent block
// beside it, on a printer that triggers it: the map is the base fixture's golden
// with exactly these objects added as null (every field), and nothing else moved.
// The klipper-toolchanger rows pin that a row's null leaves the toolchanger and
// `tool T*` field lists, assigned later in the builder, as they are.
TEST_CASE("whole-object contributors add exactly their objects as null",
          "[subscription_parity][subscription_contributors]") {
    struct Row {
        const char* label;
        const char* base_golden;
        std::vector<std::string> base_objects;
        std::vector<std::string> added_objects;
        std::vector<std::string> expected_null;
    };
    const std::vector<std::string> plain;
    const std::vector<std::string> toolchanger{"toolchanger", "tool T0", "tool T1", "extruder1"};
    const std::vector<Row> rows{
        {"z_offset_persistence",
         "plain",
         plain,
         {"gcode_macro SAVE_ZMOD_DATA", "gcode_macro _TEST_POINT"},
         {"save_variables"}},
        {"motion_envelope",
         "plain",
         plain,
         {"extended_zone_transform"},
         {"extended_zone_transform"}},
        {"firmware_fault_codes", "plain", plain, {"exception_manager"}, {"exception_manager"}},
        {"pre_print_preferences", "plain", plain, {"print_task_config"}, {"print_task_config"}},
        {"tool_offsets",
         "toolchanger",
         toolchanger,
         {"gcode_macro TOOL_OFFSET"},
         {"gcode_macro TOOL_OFFSET"}},
        {"toolchanger_addon", "toolchanger", toolchanger, {"pin_watch"}, {"medusahc", "pin_watch"}},
        {"material_z_offset keeps bed_mesh's fields",
         "plain",
         plain,
         {"gcode_macro HELIX_MATERIAL_OFFSET"},
         {"save_variables", "gcode_macro _HELIX_MATERIAL"}},
    };

    for (const auto& row : rows) {
        INFO(row.label);
        std::ifstream in(helix::test::golden_path("subscription_parity", row.base_golden));
        REQUIRE(in.good());
        json expected = json::parse(in, nullptr, false);
        REQUIRE_FALSE(expected.is_discarded());
        for (const auto& obj : row.expected_null) {
            REQUIRE_FALSE(expected.contains(obj));
            expected[obj] = nullptr;
        }

        Printer p;
        for (const auto& obj : row.base_objects) {
            p.obj(obj);
        }
        for (const auto& obj : row.added_objects) {
            p.obj(obj);
        }
        const json actual = p.build();
        INFO("actual:\n" << actual.dump(2));
        CHECK(actual == expected);
    }
}

// The chamber row reads its objects from the matched chamber-heater backend
// rather than from the object list, so it gets its own printer: a DragonBreath
// heater names a diagnostics object and a filter fan pin that objects/list
// need not report.
TEST_CASE("the chamber-heater contributor subscribes its backend's objects as null",
          "[subscription_parity][subscription_contributors]") {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"extruder", "heater_bed", "fan", "heater_generic dragonbreath"}));
    REQUIRE(hw.chamber_diagnostics_object() == "dragonbreath");
    REQUIRE(hw.chamber_filter_fan_pin() == "output_pin dragonbreath_filter");

    const json subs = MoonrakerDiscoverySequence::build_subscription_objects(hw);
    // An absent key reads as the empty array, so only a subscribed null passes.
    CHECK(subs.value("dragonbreath", json::array()).is_null());
    CHECK(subs.value("output_pin dragonbreath_filter", json::array()).is_null());
}

TEST_CASE_METHOD(HelixTestFixture, "discovery and the hardware snapshot share one heater rule",
                 "[subscription_parity][printer_discovery]") {
    const json objects = json::array(
        {"heater_bed", "extruder", "extruder1", "extruder_stepper belt", "heater_generic chamber",
         "heater_genericx", "heater_fan hotend", "temperature_sensor mcu", "extruderx",
         "extruder_offset_calibration", "heater_bedx", "fan"});
    std::vector<std::string> expected;
    for (const auto& o : objects) {
        if (helix::hw::is_heater(helix::hw::classify_object(o.get<std::string>()).kind)) {
            expected.push_back(o.get<std::string>());
        }
    }
    REQUIRE(expected == std::vector<std::string>{"heater_bed", "extruder", "extruder1",
                                                 "heater_generic chamber"});

    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerDiscoverySequence sequence(mock);
    sequence.parse_objects(objects);
    CHECK(sequence.hardware().heaters() == expected);

    PrinterDiscovery hw;
    hw.parse_objects(objects);
    CHECK(hw.heaters() == expected);
}
