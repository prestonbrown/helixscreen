// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_settings.h"
#include "ui_callback_helpers.h"
#include "ui_language_refresh.h"
#include "ui_panel_filament.h"
#include "ui_print_select_detail_view.h"
#include "ui_print_start_controller.h"
#include "ui_test_utils.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "../test_helpers/filament_accounting_cases.h"
#include "afc_defaults.h"
#include "ams_backend_afc.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "ams_step_model.h"
#include "ams_tool_topology.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "error_event.h"
#include "filament_mapper.h"
#include "filament_op_execute.h"
#include "filament_op_router.h"
#include "filament_slot_override_store.h"
#include "gcode_footer_summary.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl_ui_test_fixture.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "preflight_validator.h"
#include "print_start_inputs.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/config_dir_guard.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/mock_printer.h"
#include "test_helpers/print_select_detail_view_test_access.h"
#include "test_helpers/print_start_controller_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_cache_dir.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/seeded_override.h"
#include "test_helpers/update_queue_test_access.h"
#include "tools_used_cache.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

using helix::test::AfcEditedLaneFixture;
using helix::test::AfcOpenDetailFixture;
using helix::test::AfcPrintStartHarness;
using helix::test::feed_lane4_stands_in_for_lane2;
using helix::test::set_map_commands;
using helix::test::tool_of_unknown_color;

TEST_CASE("AFC segment follows the furthest triggered sensor", "[ams][afc][segment]") {
    using H = AmsBackendAfcTestHelper;
    struct Row {
        const char* name;
        std::function<void(H&)> setup;
        PathSegment expected;
        bool with_units = false; // the named-hub rows need the unit layout
    };
    const Row rows[] = {
        {"no sensors", [](H&) {}, PathSegment::NONE},
        {"loaded flag, no sensors", [](H& h) { h.set_filament_loaded(true); }, PathSegment::SPOOL},
        {"current slot, no sensors", [](H& h) { h.set_current_slot(0); }, PathSegment::SPOOL},
        {"prep",
         [](H& h) {
             h.set_current_lane("lane1");
             h.set_lane_prep_sensor(0, true);
         },
         PathSegment::PREP},
        {"prep and load",
         [](H& h) {
             h.set_current_lane("lane1");
             h.set_lane_prep_sensor(0, true);
             h.set_lane_load_sensor(0, true);
         },
         PathSegment::LANE},
        {"hub sensor",
         [](H& h) {
             h.set_current_lane("lane1");
             h.set_lane_loaded_to_hub(0, true);
             h.set_hub_sensor(true);
         },
         PathSegment::OUTPUT},
        {"hub beats every lane sensor",
         [](H& h) {
             h.set_current_lane("lane1");
             h.set_lane_prep_sensor(0, true);
             h.set_lane_load_sensor(0, true);
             h.set_lane_loaded_to_hub(0, true);
             h.set_hub_sensor(true);
         },
         PathSegment::OUTPUT},
        {"tool start beats the hub",
         [](H& h) {
             h.set_hub_sensor(true);
             h.set_tool_start_sensor(true);
         },
         PathSegment::TOOLHEAD},
        {"tool end",
         [](H& h) {
             h.set_hub_sensor(true);
             h.set_tool_start_sensor(true);
             h.set_tool_end_sensor(true);
         },
         PathSegment::NOZZLE},
        {"tool end alone", [](H& h) { h.set_tool_end_sensor(true); }, PathSegment::NOZZLE},
        {"scan finds prep", [](H& h) { h.set_lane_prep_sensor(2, true); }, PathSegment::PREP},
        {"scan finds load", [](H& h) { h.set_lane_load_sensor(1, true); }, PathSegment::LANE},
        {"scan reaches the last lane", [](H& h) { h.set_lane_load_sensor(3, true); },
         PathSegment::LANE},
        {"scan stops at the first lane with a sensor",
         [](H& h) {
             h.set_lane_prep_sensor(0, true);
             h.set_lane_load_sensor(1, true);
         },
         PathSegment::PREP},
        {"scan takes load before prep within a lane",
         [](H& h) {
             h.set_lane_load_sensor(0, true);
             h.set_lane_prep_sensor(0, true);
         },
         PathSegment::LANE},
        {"a current lane not in the map scans",
         [](H& h) {
             h.set_current_lane("nonexistent");
             h.set_lane_prep_sensor(0, true);
         },
         PathSegment::PREP},
        {"latched loaded_to_hub with the hub clear",
         [](H& h) {
             h.set_hub_sensor("Turtle_1", false);
             h.set_lane_loaded_to_hub(0, true);
             h.set_lane_load_sensor(0, true);
             h.set_lane_prep_sensor(0, true);
         },
         PathSegment::LANE, true},
        {"named hub sensor triggered",
         [](H& h) {
             h.set_lane_loaded_to_hub(0, false);
             h.set_hub_sensor("Turtle_1", true);
         },
         PathSegment::OUTPUT, true},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            H helper;
            if (r.with_units) {
                helper.initialize_test_lanes_with_slots(4);
            } else {
                helper.initialize_test_lanes(4);
            }
            r.setup(helper);
            CHECK(helper.test_compute_filament_segment() == r.expected);
        }
    }

    SECTION("no lanes initialized") {
        H helper;
        CHECK(helper.test_compute_filament_segment() == PathSegment::NONE);
    }
}

TEST_CASE("AFC get_slot_filament_segment ignores the latched loaded_to_hub field "
          "for a non-active slot",
          "[ams][afc][segment]") {
    // Same defect as compute_filament_segment_unlocked(), in the per-slot accessor
    // that drives per-lane path rendering on the AMS panel: loaded_to_hub is
    // latched at prep and never updated, so a non-active lane that was ever
    // prepped reads "at hub" forever, regardless of where its filament actually
    // is. There is no per-slot hub sensor for a non-active slot, so load/prep
    // remain the furthest this can honestly report.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_hub_sensor("Turtle_1", false);
    helper.set_lane_loaded_to_hub(0, true);
    helper.set_lane_load_sensor(0, true);

    // Slot 0 is not the active slot (current_slot defaults to -1), so this
    // exercises the non-active-slot branch of get_slot_filament_segment().
    REQUIRE(helper.get_slot_filament_segment(0) == PathSegment::LANE);
    // A lane an extruder holds is at that toolhead, the current lane or not.
    helper.set_extruder_lane_loaded("extruder1", "lane1");
    CHECK(helper.get_slot_filament_segment(0) == PathSegment::NOZZLE);
}

// set_discovered_lanes() - Lane Discovery from PrinterCapabilities Tests

TEST_CASE("AFC set_discovered_lanes feeds the lanes and hubs", "[ams][afc][discovery][segment]") {
    AmsBackendAfcTestHelper helper;
    helper.set_discovered_lanes({"lane1", "lane2", "lane3", "lane4"}, {"Turtle_1", "Turtle_2"});
    REQUIRE(helper.get_hub_names() == std::vector<std::string>{"Turtle_1", "Turtle_2"});

    // An empty lane list keeps the lanes; the hubs still update.
    helper.set_discovered_lanes({}, {"NewHub"});
    CHECK(helper.get_hub_names() == std::vector<std::string>{"NewHub"});
    helper.initialize_slots_from_discovery();
    REQUIRE(helper.get_slot_count() == 4);
    CHECK(helper.get_slot_name(0) == "lane1");
    CHECK(helper.get_slot_name(3) == "lane4");

    helper.set_current_lane("lane2");
    helper.set_lane_prep_sensor(1, true);
    helper.set_lane_load_sensor(1, true);
    CHECK(helper.test_compute_filament_segment() == PathSegment::LANE);
}

TEST_CASE("AFC's lane subscription names every lane field the parser reads",
          "[afc][ams_status_objects]") {
    // After the first snapshot Moonraker sends only the listed fields, so a
    // key the parser reads but the list omits never updates live.
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"AFC", "AFC_stepper lane1"}));
    const nlohmann::json objects = AmsBackendAfc::required_status_objects(hw);
    REQUIRE(objects.contains("AFC_stepper lane1"));
    const nlohmann::json& lane = objects["AFC_stepper lane1"];
    REQUIRE(lane.is_array());
    std::vector<std::string> listed;
    for (const auto& field : lane) {
        listed.push_back(field.get<std::string>());
    }
    for (const char* field : {"bed_temp",
                              "buffer_status",
                              "color",
                              "dist_hub",
                              "endstops",
                              "extruder_temp",
                              "filament_name",
                              "filament_status",
                              "filament_status_led",
                              "initial_weight",
                              "load",
                              "loaded_to_hub",
                              "material",
                              "multi_color_hexes",
                              "prep",
                              "remember_spool",
                              "selector",
                              "spool_id",
                              "spool_vendor",
                              "status",
                              "td1_color",
                              "td1_scan_time",
                              "td1_td",
                              "tool_loaded",
                              "vendor_name",
                              "weight"}) {
        INFO(field);
        CHECK(std::count(listed.begin(), listed.end(), std::string(field)) == 1);
    }
}

// apply_user_edit() persistence
//
// An edit reaches AFC as SET_COLOR / SET_MATERIAL / SET_WEIGHT / SET_SPOOL_ID
// LANE=<name> through the backend's execute_gcode(), which the helper captures.

// One edited field, the write it produces. Colours go out as uppercase hex with
// no '#', and pure black is a deliberate pick that persists while the default
// grey does not (#1597). Materials keep their punctuation and are quoted when
// they hold a space, since Klipper splits extended-command args on whitespace.
// A Spoolman-linked lane sends the type the slicer matches, as its Spoolman
// filament records it, since AFC copies the lane's material into lane_data.
// Weights go out as whole grams; zero or unknown sends nothing. A spool-link
// clear sends an empty SPOOL_ID, and an unlinked lane staying unlinked sends
// nothing.
TEST_CASE("AFC persistence writes each edited field in AFC's format", "[ams][afc][persistence]") {
    struct Row {
        const char* name;
        int slot;
        int linked_spool;
        std::function<void(SlotInfo&)> edit;
        const char* sent;     // must appear, or nullptr
        const char* not_sent; // no command with this prefix, or nullptr
        int tool_after = -1;  // the slot's mapped tool afterwards, -1 = not checked
    };
    const Row rows[] = {
        {"colour", 0, 0, [](SlotInfo& i) { i.color_rgb = 0xFF0000; },
         "SET_COLOR LANE=lane1 COLOR=FF0000", nullptr},
        {"colour on another lane", 1, 0, [](SlotInfo& i) { i.color_rgb = 0x00FF00; },
         "SET_COLOR LANE=lane2 COLOR=00FF00", nullptr},
        {"pure black", 0, 0, [](SlotInfo& i) { i.color_rgb = 0x000000; },
         "SET_COLOR LANE=lane1 COLOR=000000", nullptr},
        {"default grey", 0, 0, [](SlotInfo& i) { i.color_rgb = 0x808080; }, nullptr, "SET_COLOR"},
        {"material", 1, 0, [](SlotInfo& i) { i.material = "PLA"; },
         "SET_MATERIAL LANE=lane2 MATERIAL=PLA", nullptr},
        {"material with punctuation", 0, 0, [](SlotInfo& i) { i.material = "PLA+"; },
         "SET_MATERIAL LANE=lane1 MATERIAL=PLA+", nullptr},
        {"multi-word material", 0, 0, [](SlotInfo& i) { i.material = "Silk PLA"; },
         "SET_MATERIAL LANE=lane1 MATERIAL=\"Silk PLA\"", nullptr},
        {"linked lane's material", 0, 152,
         [](SlotInfo& i) {
             i.spoolman_id = 152;
             i.material = "ABS+";
         },
         "SET_MATERIAL LANE=lane1 MATERIAL=ABS", nullptr},
        {"empty material", 0, 0, [](SlotInfo& i) { i.material = ""; }, nullptr, "SET_MATERIAL"},
        {"fractional weight", 0, 0, [](SlotInfo& i) { i.remaining_weight_g = 850.5f; },
         "SET_WEIGHT LANE=lane1 WEIGHT=850", nullptr},
        {"zero weight", 0, 0, [](SlotInfo& i) { i.remaining_weight_g = 0; }, nullptr, "SET_WEIGHT"},
        {"unknown weight", 0, 0, [](SlotInfo& i) { i.remaining_weight_g = -1; }, nullptr,
         "SET_WEIGHT"},
        {"spool link", 0, 0, [](SlotInfo& i) { i.spoolman_id = 42; },
         "SET_SPOOL_ID LANE=lane1 SPOOL_ID=42", nullptr},
        {"spool relink", 0, 123, [](SlotInfo& i) { i.spoolman_id = 42; },
         "SET_SPOOL_ID LANE=lane1 SPOOL_ID=42", nullptr},
        {"spool kept", 0, 42, [](SlotInfo& i) { i.spoolman_id = 42; }, nullptr, "SET_SPOOL_ID"},
        {"spool link cleared", 0, 123, [](SlotInfo& i) { i.spoolman_id = 0; },
         "SET_SPOOL_ID LANE=lane1 SPOOL_ID=", nullptr},
        {"unlinked stays unlinked", 0, 0, [](SlotInfo& i) { i.spoolman_id = 0; }, nullptr,
         "SET_SPOOL_ID"},
        {"tool changed", 0, 0, [](SlotInfo& i) { i.mapped_tool = 2; }, "SET_MAP LANE=lane1 MAP=T2",
         nullptr, 2},
        {"tool unchanged", 0, 0, [](SlotInfo& i) { i.mapped_tool = 0; }, nullptr, "SET_MAP "},
        // A SlotInfo that states no tool must not clobber the live mapping.
        {"tool unstated", 2, 0, [](SlotInfo& i) { i.material = "PLA"; }, nullptr, "SET_MAP ", 2},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            AmsBackendAfcTestHelper helper;
            // What a BoxTurtle on v1.1.0-4 reports: nothing writes the afc-install
            // namespace, so a version gate would drop every save (#644).
            helper.set_afc_version("1.0.0");
            helper.initialize_test_lanes_with_slots(4);
            helper.get_mutable_slot(r.slot)->spoolman_id = r.linked_spool;

            SlotInfo info;
            r.edit(info);
            AmsError err = helix::test::apply_edit(helper, r.slot, info);

            CHECK(err.success());
            if (r.sent) {
                CHECK(helper.has_gcode(r.sent));
            }
            if (r.not_sent) {
                CHECK_FALSE(helper.has_gcode_starting_with(r.not_sent));
            }
            if (r.tool_after >= 0) {
                CHECK(helper.get_slot_mapped_tool(r.slot) == r.tool_after);
            }
        }
    }
}

// On AFC, SET_SPOOL_ID with an empty value is not a narrow unlink: AFC_spool.py's
// set_spoolID() routes an empty/None id into clear_values(), which wipes material,
// color, weight and both temps (and calls clear_lane_data()). Emitting it LAST
// therefore destroys the SET_COLOR / SET_MATERIAL / SET_WEIGHT sent earlier in the
// same save. Observed on the .112 BoxTurtle: a save emitted COLOR/MATERIAL/WEIGHT
// then SPOOL_ID=, and the editor reopened 3s later with material empty.
TEST_CASE("AFC persistence: spool-link clear is emitted before the data writes",
          "[ams][afc][persistence]") {
    AmsBackendAfcTestHelper helper;

    helper.set_afc_version("1.0.20");
    helper.initialize_test_lanes_with_slots(4);

    // Lane starts linked to a Spoolman spool.
    SlotInfo* existing_slot = helper.get_mutable_slot(0);
    REQUIRE(existing_slot != nullptr);
    existing_slot->spoolman_id = 86;

    // Unlink and set fresh identity in the SAME save — the exact shape of the
    // real-world failure.
    SlotInfo info;
    info.spoolman_id = 0;
    info.material = "PLA";
    info.color_rgb = 0xE53935;
    info.remaining_weight_g = 500.0f;

    helix::test::apply_edit(helper, 0, info);

    const int clear_idx = helper.gcode_index_of("SET_SPOOL_ID LANE=lane1 SPOOL_ID=");
    const int color_idx = helper.gcode_index_of("SET_COLOR LANE=lane1");
    const int material_idx = helper.gcode_index_of("SET_MATERIAL LANE=lane1");
    const int weight_idx = helper.gcode_index_of("SET_WEIGHT LANE=lane1");

    REQUIRE(clear_idx >= 0);
    REQUIRE(color_idx >= 0);
    REQUIRE(material_idx >= 0);
    REQUIRE(weight_idx >= 0);

    // The clear must precede every data write, or AFC wipes what we just set.
    REQUIRE(clear_idx < color_idx);
    REQUIRE(clear_idx < material_idx);
    REQUIRE(clear_idx < weight_idx);
}

// The link branch is destructive in the opposite direction: AFC_spool.py's
// set_spoolID() with a valid id fetches the spool from Spoolman and overwrites
// material, color, weight, both temps, density, diameter and empty_spool_weight
// from that record, on some AFC versions after anything sent beside it. An edit
// that keeps its spool but repoints it to another filament refetches it, and
// sends none of the fields the fetch owns.
TEST_CASE("AFC persistence: a spool refetch is the only write of the fields it owns",
          "[ams][afc][persistence]") {
    AmsBackendAfcTestHelper helper;

    helper.set_afc_version("1.0.20");
    helper.initialize_test_lanes_with_slots(4);
    helper.get_mutable_slot(0)->spoolman_id = 86;
    helper.get_mutable_slot(0)->spoolman_filament_id = 7;

    SlotInfo info;
    info.spoolman_id = 86;
    info.spoolman_filament_id = 9;
    info.material = "PLA";
    info.color_rgb = 0xE53935;
    info.remaining_weight_g = 500.0f;

    helix::test::apply_edit(helper, 0, info);

    CHECK(helper.has_gcode("SET_SPOOL_ID LANE=lane1 SPOOL_ID=86"));
    CHECK_FALSE(helper.has_gcode_starting_with("SET_COLOR"));
    CHECK_FALSE(helper.has_gcode_starting_with("SET_MATERIAL"));
    CHECK_FALSE(helper.has_gcode_starting_with("SET_WEIGHT"));
}

// An edit that keeps the lane's spool and names the same record of it leaves
// AFC's link alone: a SET_SPOOL_ID would have AFC fetch the spool again, and
// that fetch can land after the edit's own write and replace it.
TEST_CASE("AFC edit that keeps its spool sends no SET_SPOOL_ID and settles on its own write",
          "[ams][afc][override][afc-edit-echo]") {
    helix::test::RegisteredBackend<AmsBackendAfcTestHelper> helper_reg;
    AmsBackendAfcTestHelper& helper = *helper_reg;
    helper.initialize_test_lanes(2);
    helper.initialize_slots_from_discovery();
    helper.feed_afc_stepper("lane1", {{"status", "Loaded"},
                                      {"spool_id", 42},
                                      {"material", "PLA"},
                                      {"color", "#0097D2"},
                                      {"weight", 919.7}});
    const SlotInfo original = helper.get_slot_info(0);
    REQUIRE(original.spoolman_id == 42);
    SlotInfo edit = original;
    nlohmann::json echo;
    SECTION("recolor") {
        edit.color_rgb = 0xE53935;
        echo = {{"color", "#E53935"}};
    }
    SECTION("weight stepped from a metered one") {
        edit.remaining_weight_g = original.remaining_weight_g + 10.0f;
        echo = {{"weight", 930.0}};
    }
    helper.clear_captured_gcodes();
    REQUIRE(helper.commit_user_edit(0, original, edit).success());
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(helix::ams::lane_sources(helper_reg.lane(0)).pending.has_value());
    CHECK_FALSE(helper.has_gcode_starting_with("SET_SPOOL_ID"));

    helper.feed_afc_stepper("lane1", echo);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK_FALSE(helix::ams::lane_sources(helper_reg.lane(0)).pending.has_value());
}

// A kept spool whose Spoolman record now names another vendor or filament name
// (an edit made in Spoolman) is refetched: AFC learns those only from Spoolman,
// and the edit carries the record's values in place of the lane's.
TEST_CASE("AFC edit refetches a kept spool whose Spoolman vendor or name moved",
          "[ams][afc][persistence][afc-edit-echo]") {
    helix::test::RegisteredBackend<AmsBackendAfcTestHelper> helper_reg;
    AmsBackendAfcTestHelper& helper = *helper_reg;
    helper.initialize_test_lanes(2);
    helper.initialize_slots_from_discovery();
    helper.feed_afc_stepper("lane1", {{"status", "Loaded"},
                                      {"spool_id", 42},
                                      {"material", "PLA"},
                                      {"color", "#0097D2"},
                                      {"spool_vendor", "Polymaker"},
                                      {"filament_name", "PolyLite PLA"}});
    helix::ams::Observation spoolman(helix::ams::ObservationSource::Spoolman);
    spoolman.spoolman_id = 42;
    spoolman.brand = "Polymaker";
    spoolman.spool_name = "PolyLite PLA";
    SECTION("vendor") {
        spoolman.brand = "Polymaker Inc";
    }
    SECTION("filament name") {
        spoolman.spool_name = "PolyLite PLA Pro";
    }
    helix::ams::ingest(helper_reg.lane(0), spoolman);

    const SlotInfo original = helper.get_slot_info(0);
    REQUIRE(original.brand == "Polymaker");
    REQUIRE(original.spool_name == "PolyLite PLA");
    SlotInfo edit = original;
    edit.color_rgb = 0xE53935;
    helper.clear_captured_gcodes();
    REQUIRE(helper.commit_user_edit(0, original, edit).success());
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(helper.has_gcode("SET_SPOOL_ID LANE=lane1 SPOOL_ID=42"));
}

TEST_CASE("AFC persistence: an unsendable material is reported, not swallowed",
          "[ams][afc][persistence]") {
    // A material that genuinely cannot be expressed as a G-code parameter still
    // must not be dropped in silence: the rest of the save goes out, and the
    // caller is told which part did not.
    AmsBackendAfcTestHelper helper;

    helper.set_afc_version("1.0.20");
    helper.initialize_test_lanes_with_slots(4);

    SlotInfo info;
    info.material = "PLA;G28";
    info.remaining_weight_g = 750.0f;

    AmsError err = helix::test::apply_edit(helper, 0, info);

    REQUIRE_FALSE(helper.has_gcode_starting_with("SET_MATERIAL"));
    // The rest of the write is unaffected.
    REQUIRE(helper.has_gcode("SET_WEIGHT LANE=lane1 WEIGHT=750"));
    REQUIRE_FALSE(err.success());
    REQUIRE(err.result == AmsResult::COMMAND_FAILED);
}

TEST_CASE_METHOD(AfcEditedLaneFixture, "AFC weight update without persist writes nothing durable",
                 "[ams][afc][persistence][filament_slot_override][1652]") {
    const nlohmann::json stored_before = client.mock_db_get("lane_data", "lane1");
    REQUIRE_FALSE(stored_before.is_null());
    const float recorded_before = record().remaining_weight_g;

    helper.update_slot_weight(0, 500.0f, -1.0f, /*persist=*/false);

    // The live slot takes the meter's number...
    CHECK(helper.get_slot_info(0).remaining_weight_g == Catch::Approx(500.0f));
    // ...and nothing durable does.
    CHECK(helper.captured_gcodes.empty());
    CHECK(client.mock_db_get("lane_data", "lane1") == stored_before);
    CHECK(record().remaining_weight_g == Catch::Approx(recorded_before));
}

TEST_CASE("an AFC with no Spoolman refuses a spool link before writing it",
          "[ams][afc][persistence][review]") {
    AmsBackendAfcTestHelper helper;
    helper.set_afc_version("1.0.20");
    helper.initialize_test_lanes_with_slots(4);

    SlotInfo linked;
    linked.material = "PLA";
    linked.spoolman_id = 7;

    SECTION("Spoolman off: refused, nothing sent") {
        // AFC publishes false for its Spoolman URL when none is configured.
        helper.feed_afc_state({{"spoolman", false}});
        helper.clear_captured_gcodes();
        // What a spool's move between lanes asks before it empties the old one.
        const auto* one_lane = helper.as<helix::IOneLanePerSpool>();
        REQUIRE(one_lane != nullptr);
        CHECK(one_lane->link_spool_refusal() ==
              "AFC has no Spoolman. Set it up in Moonraker, then restart Klipper");
        const AmsError err = helix::test::apply_edit(helper, 0, linked);
        CHECK_FALSE(err.success());
        CHECK(err.user_msg == "AFC has no Spoolman. Set it up in Moonraker, then restart Klipper");
        CHECK(helper.captured_gcodes.empty());
        CHECK(helper.get_slot_info(0).spoolman_id == 0);
    }
    SECTION("Spoolman on: the link is sent") {
        helper.feed_afc_state({{"spoolman", "http://192.0.2.1:7912"}});
        CHECK(helper.link_spool_refusal().empty());
        REQUIRE(helix::test::apply_edit(helper, 0, linked).success());
        CHECK(helper.has_gcode("SET_SPOOL_ID LANE=lane1 SPOOL_ID=7"));
    }
}

// reset_tool_mappings() Tests

// One command resets every lane's mapping, whatever the lane count. AFC dev/1.3
// (Klipper-Add-On #832) calls the command AFC_RESET_MAPPING (older firmware:
// RESET_AFC_MAPPING) and publishes multiple_tool_mapping alongside the new name. The flag's VALUE
// is the opt-in to virtual tools and defaults false, so key presence is the version signal, never
// the value; without the key the new name is an unknown command.
TEST_CASE("AFC reset_tool_mappings sends one reset under the firmware's name",
          "[ams][afc][tool_mapping][reset]") {
    struct Row {
        const char* name;
        int lanes;
        nlohmann::json state;
        const char* gcode;
    };
    const Row rows[] = {
        {"no status yet", 4, nullptr, "RESET_AFC_MAPPING RUNOUT=no"},
        {"eight lanes", 8, nullptr, "RESET_AFC_MAPPING RUNOUT=no"},
        {"a frame without the flag", 4, {{"led_state", true}}, "RESET_AFC_MAPPING RUNOUT=no"},
        {"the flag reported false",
         4,
         {{"multiple_tool_mapping", false}},
         "AFC_RESET_MAPPING RUNOUT=no"},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            AmsBackendAfcTestHelper helper;
            helper.initialize_test_lanes_with_slots(r.lanes);
            if (!r.state.is_null()) {
                helper.feed_afc_state(r.state);
            }

            REQUIRE(helper.reset_tool_mappings().success());
            CHECK(helper.captured_gcodes.size() == 1);
            CHECK(helper.has_gcode(r.gcode));
        }
    }
}

// With AFC's multiple tool mapping on, SET_MAP adds the tool to the target lane
// and leaves that lane's own tools and current_map in place, so the lane keeps
// showing its old tool. A remap is refused with a reason rather than sent.
TEST_CASE("AFC refuses a tool remap while multiple tool mapping is on",
          "[ams][afc][tool_mapping][multiple_mapping]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    SECTION("flag off: the remap is allowed and sent") {
        helper.feed_afc_state({{"multiple_tool_mapping", false}});
        CHECK(helper.can_set_tool_mapping(2, 0).success());
        REQUIRE(helper.set_tool_mapping(2, 0).success());
        CHECK(helper.has_gcode("SET_MAP LANE=lane1 MAP=T2"));

        SlotInfo info;
        info.mapped_tool = 3;
        helix::test::apply_edit(helper, 1, info);
        CHECK(helper.has_gcode("SET_MAP LANE=lane2 MAP=T3"));
        CHECK(helix::ui::lane_settings::tool_row_refusal(helper, 0, 0).empty());
    }

    SECTION("flag on: the remap is refused with a reason and nothing is sent") {
        helper.feed_afc_state({{"multiple_tool_mapping", true}});
        const AmsError err = helper.can_set_tool_mapping(2, 0);
        CHECK(err.result == AmsResult::NOT_SUPPORTED);
        CHECK_FALSE(err.user_msg.empty());
        CHECK_FALSE(helper.set_tool_mapping(2, 0).success());
        // The lane editor grays out the Assigned Tool row and says why.
        CHECK(helix::ui::lane_settings::tool_row_refusal(helper, 0, 0) == err.user_msg);
        CHECK(helix::ui::lane_settings::tool_row_refusal(helper, 0, -1) == err.user_msg);

        SlotInfo info;
        info.mapped_tool = 3;
        helix::test::apply_edit(helper, 1, info);
        for (const auto& gcode : helper.captured_gcodes) {
            INFO(gcode);
            CHECK(gcode.rfind("SET_MAP ", 0) != 0);
        }
    }

    SECTION("the flag turning off again allows the remap") {
        helper.feed_afc_state({{"multiple_tool_mapping", true}});
        helper.feed_afc_state({{"multiple_tool_mapping", false}});
        CHECK(helper.can_set_tool_mapping(2, 0).success());
    }
}

// AFC always advertises the backup mapping as editable, so with no lanes yet a
// wipe the user just confirmed is refused, not reported done.
TEST_CASE("AFC reset_endless_spool clears every lane, and refuses with none",
          "[ams][afc][endless_spool][reset]") {
    AmsBackendAfcTestHelper helper;
    const AmsError refused = helper.reset_endless_spool();
    CHECK(refused.result == AmsResult::NOT_SUPPORTED);
    CHECK_FALSE(refused.user_msg.empty());
    REQUIRE(helper.captured_gcodes.empty());

    helper.initialize_test_lanes_with_slots(4);
    helper.initialize_endless_spool_configs(4);
    helper.set_endless_spool_config(0, 1);
    helper.set_endless_spool_config(2, 3);
    REQUIRE(helper.reset_endless_spool().success());
    CHECK(helper.captured_gcodes.size() == 4);
    for (const char* lane : {"lane1", "lane2", "lane3", "lane4"}) {
        CHECK(helper.has_gcode(std::string("SET_RUNOUT LANE=") + lane + " RUNOUT=NONE"));
    }
}

// Critical data sync tests
//
// These tests verify parsing of fields that the real AFC device exposes
// (captured from 192.168.1.112). Tests use fixture data to validate that
// state updates flow through correctly to internal state.

TEST_CASE_METHOD(LVGLTestFixture, "AFC status label follows a language switch with no new frame",
                 "[ams][afc][state][i18n]") {
    get_printer_state().init_subjects(false);
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.set_narration_phase(-1, "");
    helix::test::RegisteredBackend<AmsBackendAfcTestHelper> afc;
    const auto shown = [&] {
        return std::string(lv_subject_get_string(ams.get_ams_action_detail_subject()));
    };

    std::optional<ScopedLanguage> lang(std::in_place, "de");
    (*afc).feed_afc_state({{"current_state", "Moving"}});
    helix::ui::refresh_display_texts();
    const std::string german = shown();
    CHECK(german == lv_tr("Moving lane"));

    lang.emplace("fr");
    helix::ui::refresh_display_texts();
    CHECK(shown() == lv_tr("Moving lane"));
    CHECK(shown() != german);
}

// The AFC object publishes current_state and no "status" key (AFC.py
// v1.2.0:2531-2564); "status" belongs to AFC_lane and AFC_extruder.
TEST_CASE("AFC action comes from current_state; a stray AFC.status is ignored",
          "[ams][afc][state][deadfields]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.feed_afc_state({{"current_state", "Loading"}});
    REQUIRE(helper.get_action() == AmsAction::LOADING);
    helper.feed_afc_state({{"current_state", "Idle"}, {"status", "Loading"}});
    REQUIRE(helper.get_action() == AmsAction::IDLE);
    helper.feed_afc_state({{"status", "Loading"}});
    REQUIRE(helper.get_action() == AmsAction::IDLE);
}

TEST_CASE("AFC tool mapping follows the stepper map field through a swap",
          "[ams][afc][tool_mapping][phase1]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.feed_afc_stepper("lane1", {{"map", "T0"}, {"prep", true}});
    helper.feed_afc_stepper("lane2", {{"map", "T1"}, {"prep", true}});
    helper.feed_afc_stepper("lane3", {{"map", "T2"}, {"prep", false}});
    helper.feed_afc_stepper("lane4", {{"map", "T3"}, {"prep", false}});
    REQUIRE(helper.get_tool_mapping() == std::vector<int>{0, 1, 2, 3});

    helper.feed_afc_stepper("lane1", {{"map", "T2"}});
    helper.feed_afc_stepper("lane3", {{"map", "T0"}});
    CHECK(helper.get_tool_mapping() == std::vector<int>{2, 1, 0, 3});
    CHECK(helper.get_slot_mapped_tool(0) == 2);
    CHECK(helper.get_slot_mapped_tool(2) == 0);
}

TEST_CASE("AFC lane remap is the routing an unremapped print runs with",
          "[ams][afc][tool_mapping][routing]") {
    // A print using T1 must find lane4, and must not move T1 back onto lane2 at
    // print start.
    AmsBackendAfcTestHelper helper;
    feed_lane4_stands_in_for_lane2(helper);

    const auto live = helper.get_tool_mapping();
    REQUIRE(live.size() == 4);
    REQUIRE(live[1] == 3);

    const helix::FirmwareRouting routing = helper.firmware_default_routing();
    CHECK(routing.head(0) == 0);
    CHECK(routing.head(1) == 3);
    CHECK(routing.head(2) == 2);
    CHECK(routing.head(3) == 1);

    std::vector<helix::AvailableSlot> slots;
    for (int i = 0; i < 4; ++i) {
        const SlotInfo info = helper.get_slot_info(i);
        helix::AvailableSlot as{};
        as.slot_index = i;
        as.backend_index = 0;
        as.color_rgb = info.color_rgb;
        as.is_empty = info.status == SlotStatus::EMPTY || info.status == SlotStatus::UNKNOWN;
        as.current_tool_mapping = info.mapped_tool;
        slots.push_back(as);
    }
    REQUIRE(slots[1].is_empty);
    REQUIRE_FALSE(slots[3].is_empty);

    const std::vector<helix::GcodeToolInfo> tools{tool_of_unknown_color(1)};

    // The positional seed (auto color map off) is what a print runs with when
    // the user picks nothing.
    const auto mappings = helix::FilamentMapper::effective_mappings(tools, slots, false, routing);
    REQUIRE(mappings.size() == 1);
    CHECK(mappings[0].mapped_slot == 3);

    const auto preflight =
        helix::PreflightValidator::validate(tools, slots, mappings, routing, false, false);
    CHECK_FALSE(preflight.has_block());

    // PrintStartController sends set_tool_mapping() (SET_MAP) for every mapping
    // that differs from the live map; the seed must match it so nothing is sent.
    CHECK(mappings[0].mapped_slot == live[1]);
    CHECK(helix::FilamentMapper::identity_filtered_remap(mappings, routing).empty());
}

// Only the user's pick or a color match remaps. A seed left from before the
// printer's map moved follows the printer, and a free-lane guess is not sent.
TEST_CASE("AFC print start sends SET_MAP only for a pick or a color match",
          "[ams][afc][tool_mapping][routing][print_start]") {
    using Reason = helix::ToolMapping::MatchReason;
    auto row_for = [](int tool, int slot, std::optional<Reason> reason) {
        helix::ToolMapping m;
        m.tool_index = tool;
        m.mapped_slot = slot;
        m.mapped_backend = 0;
        m.user_picked = !reason.has_value(); // no reason = the user's own pick
        if (reason) {
            m.reason = *reason;
        }
        return m;
    };
    struct Row {
        const char* name;
        int tool;                             // the one tool the file prints with
        std::vector<helix::ToolMapping> card; // empty = the harness's own seed
        bool sends;                           // SET_MAP LANE=lane3 MAP=T1
    };
    const Row rows[] = {
        {"unremapped", 1, {}, false},
        {"the user's pick", 1, {row_for(1, 2, std::nullopt)}, true},
        {"a stale seed", 1, {row_for(1, 1, Reason::FIRMWARE_MAPPING)}, false},
        {"a stale seed beside a pick",
         1,
         {row_for(0, 1, Reason::FIRMWARE_MAPPING), row_for(1, 2, std::nullopt)},
         true},
        {"a color match", 1, {row_for(1, 2, Reason::COLOR_MATCH)}, true},
        {"a free-lane guess", 3, {row_for(3, 0, Reason::FREE_LANE_FALLBACK)}, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AfcPrintStartHarness h{{tool_of_unknown_color(row.tool)}};
        if (row.card.empty()) {
            REQUIRE(h.view.get_filament_mappings().size() == 1);
            CHECK(h.view.get_filament_mappings()[0].mapped_slot == 3);
        } else {
            h.view.set_filament_mappings(row.card);
        }
        CHECK(PrintStartControllerTestAccess::apply_remaps(h.controller) == row.sends);
        std::vector<std::string> sent;
        if (row.sends) {
            sent = {"SET_MAP LANE=lane3 MAP=T1"};
        }
        CHECK(set_map_commands(h.reg->captured_gcodes) == sent);
    }

    // T3 is routed to empty lane2 and its file states no color to match on: the
    // seed stays there for preflight to block (#1862).
    AfcPrintStartHarness h{{tool_of_unknown_color(3)}};
    auto& ams = AmsState::instance();
    h.view.set_filament_mappings(
        ams.seed_tool_mappings(h.tools, ams.collect_available_slots(), true));
    const auto seeded = h.view.get_filament_mappings();
    REQUIRE(seeded.size() == 1);
    CHECK(seeded[0].mapped_slot == 1);
    CHECK(seeded[0].reason == Reason::FIRMWARE_MAPPING);
    CHECK(h.preflight().has_block());
    CHECK_FALSE(PrintStartControllerTestAccess::apply_remaps(h.controller));
    CHECK(set_map_commands(h.reg->captured_gcodes).empty());
}

// A moved map changes no color or presence, so only the tool-map version
// announces it. A view that is away ignores AMS changes and catches up on
// activation.
TEST_CASE_METHOD(AfcOpenDetailFixture,
                 "A print detail follows a printer-side map change, open or coming back",
                 "[ams][afc][tool_mapping][routing][print_select][slow]") {
    feed_lanes();
    open({"#FF0000", "#00FF00"});
    REQUIRE(view.get_filament_mappings().size() == 2);
    REQUIRE(view.get_filament_mappings()[1].mapped_slot == 1);
    auto move_t1 = [this](const char* lane2, const char* lane4) {
        afc().feed_afc_stepper("lane2", {{"map", lane2}});
        afc().feed_afc_stepper("lane4", {{"map", lane4}});
        drain();
        return view.get_filament_mappings();
    };

    const auto live = move_t1("T3", "T1");
    REQUIRE(live.size() == 2);
    CHECK(live[0].mapped_slot == 0);
    CHECK(live[1].mapped_slot == 3);

    view.on_deactivate(DeactivateReason::NavigateAway);
    REQUIRE(move_t1("T1", "T3")[1].mapped_slot == 3);
    view.on_activate();
    drain();
    CHECK(view.get_filament_mappings()[1].mapped_slot == 1);
}

TEST_CASE_METHOD(AfcOpenDetailFixture, "A palette re-read for the open file keeps the user's pick",
                 "[ams][afc][tool_mapping][routing][print_select]") {
    feed_lanes();

    SECTION("the headless scan's chip render") {
        open({"#FF0000", "#00FF00"});
        pick_t1_on_lane4();
        PrintSelectDetailViewTestAccess::render_authoritative_chips(view, {0, 1}, true);
        check_t1_pick_kept();
    }

    SECTION("a footer backfill of a palette the metadata lacked") {
        // Materials alone are enough to show the card (OrcaSlicer on a K2 Plus
        // states no colours), so a pick can exist before the colours arrive.
        open({});
        pick_t1_on_lane4();
        helix::gcode::GcodeFooterSummary summary;
        summary.colours = {"#FF0000", "#00FF00"};
        PrintSelectDetailViewTestAccess::apply_footer_summary(view, summary, false);
        check_t1_pick_kept();
    }
}

TEST_CASE_METHOD(AfcOpenDetailFixture,
                 "Flipping auto color mapping re-seeds an open print detail's un-picked rows",
                 "[ams][afc][tool_mapping][routing][print_select][print_start]") {
    // The file is red T0, green T1; lane2 holds red and lane1 green, so auto
    // color mapping crosses the two tools over and the printer's own routing
    // does not. The rows follow whichever the setting says, the moment it flips.
    feed_lanes({"#00FF00", "#FF0000", "#0000FF", "#FFFFFF"});

    SECTION("on to off: the color matches are dropped and nothing is sent") {
        set_auto_color(true);
        open({"#FF0000", "#00FF00"});
        auto matched = view.get_filament_mappings();
        REQUIRE(matched.size() == 2);
        REQUIRE(matched[0].mapped_slot == 1);
        REQUIRE(matched[0].reason == helix::ToolMapping::MatchReason::COLOR_MATCH);

        set_auto_color(false);
        afc().captured_gcodes.clear();
        CHECK_FALSE(PrintStartControllerTestAccess::apply_remaps(*controller));
        CHECK(set_map_commands(afc().captured_gcodes) == std::vector<std::string>{});
    }

    SECTION("off to on: the color matches are sent") {
        set_auto_color(false);
        open({"#FF0000", "#00FF00"});
        REQUIRE(view.get_filament_mappings().size() == 2);
        REQUIRE(view.get_filament_mappings()[0].mapped_slot == 0);

        set_auto_color(true);
        afc().captured_gcodes.clear();
        CHECK(PrintStartControllerTestAccess::apply_remaps(*controller));
        CHECK(set_map_commands(afc().captured_gcodes) ==
              std::vector<std::string>{"SET_MAP LANE=lane2 MAP=T0", "SET_MAP LANE=lane1 MAP=T1"});
    }
}

TEST_CASE("AFC print using a tool no lane is mapped to is blocked, not rerouted",
          "[ams][afc][tool_mapping][routing][print_start]") {
    // lane4 answers to T5, so no lane owns T1. AFC registers no T1 command, so
    // the print cannot run T1 anywhere: the seed leaves it unresolved, preflight
    // blocks on it, and print start does not invent a lane for it.
    AfcPrintStartHarness h{{tool_of_unknown_color(1)}, "T5"};
    REQUIRE(h.reg->get_tool_mapping().size() > 1);
    REQUIRE(h.reg->get_tool_mapping()[1] == -1);
    CHECK(h.reg->firmware_default_routing().head(1) == -1);

    const auto& seed = h.view.get_filament_mappings();
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].is_auto);
    CHECK(seed[0].mapped_slot < 0);
    CHECK(helix::FilamentMapper::find_unresolved_tools(seed) == std::vector<int>{1});

    const auto result = h.preflight();
    REQUIRE(result.checks.size() == 1);
    CHECK(result.checks[0].severity == helix::ToolCheck::Severity::EmptySlot);

    CHECK_FALSE(PrintStartControllerTestAccess::apply_remaps(h.controller));
    CHECK(set_map_commands(h.reg->captured_gcodes) == std::vector<std::string>{});
}

// How a lane's `map` / `current_map` deltas resolve to the one tool SlotRegistry
// holds per lane. Moonraker sends deltas, so an absent key is "unchanged"; a
// PRESENT null, empty list, empty string or unparseable value is authoritative
// and unmaps. AFC virtual tools (#605) send `map` as a list unconditionally, so
// ["T0"] must behave exactly like "T0". current_map names the tool a multi-tool
// lane is actually on and moves on its own while map stays put; it only selects
// among map's tools, survives a map-only delta while still listed, and an empty
// one is no news (single-tool lanes may send it null). Without a usable
// current_map the lowest tool is an arbitrary stable pick: AFC's order is not
// sorted, so the lists are fed unsorted. Junk list entries are skipped, and
// "T14,T13" must not parse as 14. Every tool in map still routes to the lane.
TEST_CASE("AFC lane map and current_map resolve to one tool per lane", "[ams][afc][tool_mapping]") {
    using nlohmann::json;
    const json multi = {{"map", json::array({"T11", "T10"})}, {"current_map", "T11"}};
    struct Row {
        const char* name;
        std::vector<json> frames;
        int tool;
        std::vector<int> routed;   // tools the forward map sends to this lane
        std::vector<int> unrouted; // tools it must not
    };
    const Row rows[] = {
        {"a string maps", {{{"map", "T0"}}, {{"map", "T3"}}}, 3, {3}, {0}},
        {"a present null unmaps",
         {{{"map", "T2"}, {"prep", true}}, {{"map", nullptr}, {"prep", true}}},
         -1,
         {},
         {2}},
        {"a delta without map keeps it",
         {{{"map", "T2"}, {"prep", true}}, {{"weight", 931.7}}},
         2,
         {2},
         {}},
        {"a one-tool list maps like a string", {{{"map", json::array({"T3"})}}}, 3, {3}, {}},
        {"a multi-tool list takes the lowest",
         {{{"map", json::array({"T14", "T13", "T1"})}}},
         1,
         {1},
         {}},
        {"dropping the virtual tools keeps the tool",
         {{{"map", json::array({"T14", "T13", "T1"})}}, {{"map", json::array({"T1"})}}},
         1,
         {1},
         {}},
        {"current_map picks the active tool", {multi}, 11, {11, 10}, {}},
        {"current_map alone retargets", {multi, {{"current_map", "T10"}}}, 10, {10, 11}, {}},
        {"current_map survives a map-only delta",
         {multi, {{"map", json::array({"T11", "T10", "T5"})}}},
         11,
         {11},
         {}},
        {"current_map dropped from map falls back",
         {multi, {{"map", json::array({"T10"})}}},
         10,
         {10},
         {11}},
        {"current_map outside map is ignored",
         {{{"map", json::array({"T11", "T10"})}, {"current_map", "T7"}}},
         10,
         {10},
         {7}},
        {"a null current_map",
         {{{"map", json::array({"T2"})}, {"current_map", nullptr}}},
         2,
         {2},
         {}},
        {"an empty current_map", {{{"map", json::array({"T3"})}, {"current_map", ""}}}, 3, {3}, {}},
        {"a null current_map alone",
         {{{"map", json::array({"T2"})}}, {{"current_map", nullptr}}},
         2,
         {2},
         {}},
        {"unmapping forgets current_map",
         {multi, {{"map", json::array()}}, {{"map", json::array({"T11", "T4"})}}},
         4,
         {4},
         {}},
        {"an empty list unmaps",
         {{{"map", json::array({"T2"})}}, {{"map", json::array()}}},
         -1,
         {},
         {2}},
        {"junk entries are skipped",
         {{{"map", json::array({"T14,T13", "garbage", "T7", 5, nullptr})}}},
         7,
         {7},
         {14}},
        {"a list with nothing usable unmaps",
         {{{"map", json::array({"T1"})}}, {{"map", json::array({"T14,T13", "nope"})}}},
         -1,
         {},
         {1}},
        {"an object-shaped map unmaps",
         {{{"map", "T2"}}, {{"map", json::object({{"T0", "lane1"}})}}},
         -1,
         {},
         {2}},
        {"an empty string unmaps", {{{"map", "T2"}}, {{"map", ""}}}, -1, {}, {2}},
        {"an unparseable string unmaps", {{{"map", "T2"}}, {{"map", "garbage"}}}, -1, {}, {2}},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            AmsBackendAfcTestHelper helper;
            helper.initialize_test_lanes_with_slots(4);
            for (const json& frame : r.frames) {
                helper.feed_afc_stepper("lane1", frame);
            }

            CHECK(helper.get_slot_mapped_tool(0) == r.tool);
            const auto forward = helper.get_tool_mapping();
            const auto lane_of = [&](int t) {
                return t < static_cast<int>(forward.size()) ? forward[t] : -1;
            };
            for (int t : r.routed) {
                INFO("T" << t);
                CHECK(lane_of(t) == 0);
            }
            for (int t : r.unrouted) {
                INFO("T" << t);
                CHECK(lane_of(t) == -1);
            }
        }
    }
}

TEST_CASE("AFC endless spool backup follows runout_lane", "[ams][afc][endless_spool][phase1]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.initialize_endless_spool_configs(4);

    helper.feed_afc_stepper("lane1", {{"runout_lane", "lane2"}});
    REQUIRE(helper.get_endless_spool_edges().size() == 4);
    REQUIRE(helper.get_endless_spool_edges()[0] == 1);

    helper.feed_afc_stepper("lane1", {{"runout_lane", nullptr}});
    CHECK(helper.get_endless_spool_edges()[0] == -1);
}
