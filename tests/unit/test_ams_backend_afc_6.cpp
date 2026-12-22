// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_afc.h"
#include "ams_backend_afc_split_common.h"

TEST_CASE_METHOD(AfcFourLanes, "AFC a zero weight on a lane with no identity reads as unknown",
                 "[ams][afc][weight][1661]") {
    helper.feed_afc_stepper("lane1",
                            {{"material", "PLA"}, {"color", "#FF0000"}, {"weight", 850.0}});
    REQUIRE(helper.get_slot_info(0).remaining_weight_g == Catch::Approx(850.0f));

    SECTION("cleared: no material, bare '#' colour, weight 0") {
        // What clear_values() and Clear Spool leave in AFC. Read as 0 g, the
        // print-start weight gate warns on every print from this lane; unknown
        // (-1) is what it skips.
        helper.feed_afc_stepper("lane1", {{"material", ""}, {"color", "#"}, {"weight", 0.0}});
        CHECK(helper.get_slot_info(0).remaining_weight_g < 0.0f);
    }
    SECTION("a spool metered down to zero keeps its material and stays at zero") {
        helper.feed_afc_stepper("lane1", {{"material", "PLA"}, {"weight", 0.0}});
        CHECK(helper.get_slot_info(0).remaining_weight_g == Catch::Approx(0.0f));
    }
}

TEST_CASE_METHOD(AfcFourLanes,
                 "AFC persist_override keeps real black, no-color and the temperatures",
                 "[ams][afc][override]") {
    SlotInfo info;
    info.material = "PETG";
    info.color_rgb = 0x000000;
    info.bed_temp = 80;
    info.nozzle_temp_min = 230;
    info.nozzle_temp_max = 250;
    helix::test::apply_edit(helper, 0, info);
    info.color_rgb = kAmsDefaultSlotColor;
    helix::test::apply_edit(helper, 1, info);

    const auto& black = AfcTestAccess::overrides(helper).at(0);
    CHECK(black.color_set);
    CHECK(black.color_rgb == 0x000000);
    CHECK(black.material == "PETG");
    CHECK(black.bed_temp == 80);
    CHECK(black.nozzle_temp == 240); // midpoint of min/max
    CHECK_FALSE(AfcTestAccess::overrides(helper).at(1).color_set);
}

// Upstream follow-ups: version in status (#807) and lane vendor_name (#808)

TEST_CASE_METHOD(AfcFourZeroBasedLanes,
                 "AFC version is read from the status object when upstream supplies it",
                 "[ams][afc][version]") {
    // AFC is moving the version signal out of the dead afc-install DB namespace
    // and into the status object (AFCProject/AFC-Klipper-Add-On PR #807 adds
    // AFC.version to get_status()). Read it where they are putting it.
    helper.feed_afc_state({{"version", "1.2.1"}});
    CHECK(helper.get_system_info().version == "1.2.1");

    // Absent on every release predating #807 — must not clobber what we already
    // have, or the display flips to empty on the next status tick.
    helper.feed_afc_state({{"current_load", "lane1"}});
    CHECK(helper.get_system_info().version == "1.2.1");

    // Equally, an empty string is not a version.
    helper.feed_afc_state({{"version", ""}});
    CHECK(helper.get_system_info().version == "1.2.1");
}

TEST_CASE("AFC lane_data's vendor_name is the brand, and an empty one clears it (#808)",
          "[ams][afc][lane_data]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_zero_based(4);
    helper.initialize_slots_from_discovery();

    // All four lanes in one payload, matching the slots discovery seeded.
    nlohmann::json lanes;
    lanes["lane0"] = {{"vendor_name", "Polymaker"}};
    lanes["lane1"] = {{"vendor_name", "Polymaker"}};
    lanes["lane2"] = {{"brand", "Prusament"}, {"vendor", "Hatchbox"}}; // not AFC's spellings
    lanes["lane3"] = {{"material", "PLA"}};
    helper.feed_afc_state({{"lanes", lanes}});
    REQUIRE(helper.get_slot_info(0).brand == "Polymaker");
    CHECK(helper.get_slot_info(2).brand.empty());
    CHECK(helper.get_slot_info(3).brand.empty());

    lanes["lane0"] = {{"vendor_name", ""}}; // AFC states no vendor
    lanes["lane1"] = {{"material", "PLA"}}; // a record silent on the vendor
    helper.feed_afc_state({{"lanes", lanes}});
    CHECK(helper.get_slot_info(0).brand.empty());
    CHECK(helper.get_slot_info(1).brand == "Polymaker");
}

TEST_CASE_METHOD(AfcFourZeroBasedLanes,
                 "AFC reads vendor_name from the AFC_stepper status object (#808)",
                 "[ams][afc][vendor]") {
    // Upstream #808 asked for the vendor on BOTH lane_data and get_status(), and
    // jimmyjon711 accepted. The status surface is the one that matters: it is live
    // and present on every AFC version, where lane_data is a DB snapshot that only
    // refreshes when AFC happens to push.
    helper.feed_afc_stepper("lane0", {{"vendor_name", "Polymaker"}});
    CHECK(helper.get_slot_info(0).brand == "Polymaker");

    // Deltas: an update without the key must not clobber what we already have.
    helper.feed_afc_stepper("lane0", {{"material", "PLA"}});
    CHECK(helper.get_slot_info(0).brand == "Polymaker");
}

TEST_CASE_METHOD(AfcFourZeroBasedLanes, "AFC takes no weight from lane_data on any version (#805)",
                 "[ams][afc][lane_data]") {
    // The AFC_stepper subscription is the sole weight authority — live since v1.1.0.
    helper.feed_afc_stepper("lane0", {{"weight", 750.0}});
    REQUIRE(helper.get_slot_info(0).remaining_weight_g == Catch::Approx(750.0f));

    // Now deliver a lane_data payload the way a v1.2.0 box does: `weight` present
    // but STALE, because cmd_SET_WEIGHT updated the lane object without publishing
    // (AFCProject/AFC-Klipper-Add-On#805, fixed only after v1.2.0 in PR #812). The
    // stale and fixed payloads are byte-identical, so no feature detection can tell
    // them apart — the only safe rule is to never source weight here.
    //
    // `remaining_weight` / `total_weight` are included too: no AFC version ever
    // emits either key, so nothing should read them from lane_data.
    nlohmann::json lanes;
    for (int i = 0; i < 4; ++i) {
        lanes["lane" + std::to_string(i)] = {
            {"weight", 12.0}, {"remaining_weight", 34.0}, {"total_weight", 56.0}};
    }
    helper.feed_afc_state({{"lanes", lanes}});

    CHECK(helper.get_slot_info(0).remaining_weight_g == Catch::Approx(750.0f));
    CHECK(helper.get_slot_info(0).total_weight_g == Catch::Approx(-1.0f));

    // A cleared lane_data record (post-#812 writes weight: 0) must not zero a live
    // reading either.
    for (int i = 0; i < 4; ++i)
        lanes["lane" + std::to_string(i)] = {{"weight", 0}, {"spool_id", nullptr}};
    helper.feed_afc_state({{"lanes", lanes}});
    CHECK(helper.get_slot_info(0).remaining_weight_g == Catch::Approx(750.0f));
}

TEST_CASE("AFC clears the operation detail when its message empties", "[ams][afc][recovery]") {
    // operation_detail outranks the action- and print-state-derived strings in
    // AmsState::recompute_action_detail(), so a value left behind here pins the
    // AMS sidebar status label to a stale error for the rest of the session.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);

    helper.test_parse_afc_state(nlohmann::json{
        {"error_state", true},
        {"message",
         {{"message", "Hub is already clear while trying to reset 'lane1'"}, {"type", "error"}}}});
    REQUIRE(helper.get_system_info().operation_detail ==
            "Hub is already clear while trying to reset 'lane1'");

    // AFC_CLEAR_MESSAGE lands: the message object empties.
    helper.test_parse_afc_state(nlohmann::json{{"message", {{"message", ""}, {"type", ""}}}});
    REQUIRE(helper.get_system_info().operation_detail.empty());
}

TEST_CASE("AFC top-level next_lane resolves, clears and survives deltas",
          "[ams][afc][status_fields][1149]") {
    // Observed on the live box: "next_lane": "lane4" with no toolchange running.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    helper.feed_afc_state({{"next_lane", "lane4"}});
    REQUIRE(helper.get_system_info().next_slot == 3);

    // An unrelated delta must not drop the staging.
    helper.feed_afc_state({{"current_toolchange", 12}});
    REQUIRE(helper.get_system_info().next_slot == 3);

    // AFC naming no lane is a real transition to "none".
    helper.feed_afc_state({{"next_lane", nullptr}});
    REQUIRE(helper.get_system_info().next_slot == -1);
}

TEST_CASE("AFC top-level position_saved, spoolman and maps are read",
          "[ams][afc][status_fields][1149]") {
    // Observed shape (spoolman URL redacted); `maps` is source-derived — it is
    // the one top-level key v1.1.0 does not emit.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    helper.feed_afc_state({{"position_saved", true},
                           {"spoolman", "http://spoolman.invalid:7912"},
                           {"maps", nlohmann::json::array({"T0", "T1", "T2", "T3"})}});

    auto info = helper.get_system_info();
    REQUIRE(info.position_saved == true);
    REQUIRE(info.spoolman_url == "http://spoolman.invalid:7912");
    REQUIRE(helper.get_afc_tool_cmds() == std::vector<std::string>{"T0", "T1", "T2", "T3"});

    // A later delta that mentions none of them leaves all three alone.
    helper.feed_afc_state({{"led_state", true}});
    info = helper.get_system_info();
    REQUIRE(info.position_saved == true);
    REQUIRE(info.spoolman_url == "http://spoolman.invalid:7912");
    REQUIRE(helper.get_afc_tool_cmds().size() == 4);

    // AFC publishes `false`, not null, when Spoolman is unconfigured — a
    // non-string must not be coerced into the URL.
    helper.feed_afc_state({{"spoolman", false}, {"position_saved", false}});
    info = helper.get_system_info();
    REQUIRE(info.spoolman_url == "http://spoolman.invalid:7912");
    REQUIRE(info.position_saved == false);
}

TEST_CASE("AFC maps cross-check does not override the per-lane tool mapping",
          "[ams][afc][status_fields][1149]") {
    // maps is diagnostic: a lane claiming a T-command AFC never registered still
    // maps, because maps is absent entirely before v1.2.0 and cannot be trusted
    // as an authority.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    helper.feed_afc_state({{"maps", nlohmann::json::array({"T0", "T1"})}});
    helper.feed_afc_stepper("lane3", nlohmann::json{{"map", "T7"}});

    REQUIRE(helper.get_slot_mapped_tool(2) == 7);
}

TEST_CASE("AFC buffer health stays on its own unit through deltas and rebuilds",
          "[ams][afc][status_fields][buffer][multiunit][1149]") {
    AmsBackendAfcTestHelper helper;
    discover_two_units(helper);

    // The frame that builds the units carries both buffers. TN2 reports no
    // distance_to_fault and TN1 carries nulls.
    nlohmann::json params = two_unit_objects();
    params["AFC_buffer TN1"] = {{"state", "Advancing"},
                                {"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                                {"fault_detection_enabled", false},
                                {"rotation_distance", nullptr},
                                {"fault_timer", nullptr},
                                {"multiplier", 1.1},
                                {"error_sensitivity", 3},
                                {"distance_to_fault", 11.0}};
    params["AFC_buffer TN2"] = {{"state", "Trailing"},
                                {"lanes", {"lane5", "lane6", "lane7", "lane8"}},
                                {"error_sensitivity", 7}};
    helper.feed_status_update(params);

    auto health = [&](int unit) {
        const auto info = helper.get_system_info();
        REQUIRE(info.units.size() == 2);
        REQUIRE(info.units[unit].buffer_health.has_value());
        return *info.units[unit].buffer_health;
    };
    CHECK(health(0).state == "Advancing");
    CHECK_FALSE(health(0).fault_detection_enabled);
    CHECK(health(0).rotation_distance == Catch::Approx(-1.0f));
    CHECK(health(0).fault_timer == Catch::Approx(-1.0f));
    CHECK(health(0).active_lane.empty());
    CHECK(health(0).distance_to_fault == Catch::Approx(11.0f));
    CHECK(health(1).state == "Trailing");
    CHECK(health(1).multiplier == Catch::Approx(-1.0f));
    CHECK(health(1).distance_to_fault == Catch::Approx(-1.0f));

    // A delta without "lanes" still reaches its unit.
    helper.feed_afc_buffer("TN1", {{"state", "Trailing"}});
    CHECK(health(0).state == "Trailing");
    CHECK(health(0).multiplier == Catch::Approx(1.1f));

    helper.feed_status_update(two_unit_objects());
    CHECK(health(0).state == "Trailing");
    CHECK(health(0).error_sensitivity == Catch::Approx(3.0f));
    CHECK(health(1).state == "Trailing");
    CHECK(health(1).error_sensitivity == Catch::Approx(7.0f));
}

TEST_CASE("AFC lane fields land, survive deltas and clear with the firmware",
          "[ams][afc][status_fields][1149]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    auto slot = [&](int i) { return helper.get_system_info().units[0].slots[i]; };

    // An unlinked lane (spool_id null): initial_weight means nothing.
    nlohmann::json unlinked = observed_lane1_v110();
    unlinked["initial_weight"] = 1000.0;
    unlinked["weight"] = 0.0;
    helper.feed_afc_stepper("lane1", unlinked);
    CHECK(slot(0).total_weight_g == Catch::Approx(-1.0f));
    CHECK(slot(0).get_remaining_percent() == Catch::Approx(-1.0f));
    CHECK(helper.get_lane_sensors(0).filament_status == "Ready");
    CHECK_FALSE(helper.get_lane_sensors(0).has_selector);
    CHECK_FALSE(helper.get_lane_sensors(0).selector);
    CHECK(helper.get_lane_remember_spool("lane1") == std::optional<bool>{false});
    CHECK(helper.get_lane_remember_spool("lane4") == std::nullopt);

    helper.feed_afc_state({{"next_lane", "lane4"},
                           {"current_state", "Idle"},
                           {"spoolman", "http://spoolman.invalid:7912"},
                           {"position_saved", false},
                           {"maps", nlohmann::json::array({"T0", "T1", "T2", "T3"})},
                           {"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                           {"buffers", {"Turtle_1"}}});

    struct Lane {
        const char* name;
        const char* map;
        double weight;
        int spool_id;
        const char* filament_name;
        int bed_temp;
    };
    const Lane lanes[] = {{"lane1", "T0", 505.8077510382372, 42, "Galaxy Black", 60},
                          {"lane2", "T1", 497.0348845693303, 43, "Sky Blue", 62},
                          {"lane3", "T2", 812.5, 44, "Leaf Green", 60},
                          {"lane4", "T3", 233.25, 45, "Sunflower", 65}};
    for (const auto& lf : lanes) {
        nlohmann::json lane = observed_lane1_v110();
        lane["name"] = lf.name;
        lane["map"] = lf.map;
        lane["weight"] = lf.weight;
        lane["spool_id"] = lf.spool_id;
        lane["filament_name"] = lf.filament_name;
        lane["bed_temp"] = static_cast<double>(lf.bed_temp);
        lane["initial_weight"] = 1000.0;
        lane["remember_spool"] = true;
        lane["status"] = "Loaded";
        lane["selector"] = true;
        lane["multi_color_hexes"] = nlohmann::json::array({"D4AF37", "C0C0C0", "B87333"});
        helper.feed_afc_stepper(lf.name, lane);
    }
    helper.feed_afc_buffer("Turtle_1", {{"state", "Advancing"},
                                        {"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                                        {"multiplier", 1.0},
                                        {"fault_timer", 1.5},
                                        {"active_lane", nullptr},
                                        {"distance_to_fault", nullptr}});

    auto check_lanes = [&]() {
        const auto info = helper.get_system_info();
        REQUIRE(info.units.size() == 1);
        REQUIRE(info.units[0].slots.size() == 4);
        for (int i = 0; i < 4; ++i) {
            INFO("slot " << i);
            const auto& s = info.units[0].slots[i];
            CHECK(s.spool_name == lanes[i].filament_name);
            CHECK(s.bed_temp == lanes[i].bed_temp);
            CHECK(s.spoolman_id == lanes[i].spool_id);
            CHECK(s.total_weight_g == Catch::Approx(1000.0f));
            CHECK(s.remaining_weight_g == Catch::Approx(lanes[i].weight));
            CHECK(s.mapped_tool == i);
            CHECK(s.multi_color_hexes == "#D4AF37,#C0C0C0,#B87333");
            CHECK(s.is_multi_color());
            const auto sensors = helper.get_lane_sensors(i);
            CHECK(sensors.endstops ==
                  "load,hub,tool_start,tool_end,buffer_advance,buffer_trailing");
            CHECK(sensors.filament_status_led == "#00cc00");
            CHECK(sensors.has_selector);
            CHECK(sensors.selector);
            CHECK(helper.get_lane_remember_spool(lanes[i].name) == std::optional<bool>{true});
        }
    };
    check_lanes();
    const auto info = helper.get_system_info();
    CHECK(info.next_slot == 3);
    CHECK(info.spoolman_url == "http://spoolman.invalid:7912");
    CHECK_FALSE(info.position_saved);
    CHECK(helper.get_afc_tool_cmds().size() == 4);
    REQUIRE(info.units[0].buffer_health.has_value());
    CHECK(info.units[0].buffer_health->active_lane.empty());
    CHECK(info.units[0].buffer_health->multiplier == Catch::Approx(1.0f));
    CHECK(info.units[0].buffer_health->fault_timer == Catch::Approx(1.5f));
    CHECK(info.units[0].buffer_health->distance_to_fault == Catch::Approx(-1.0f));

    // A delta naming none of them leaves them intact.
    helper.feed_afc_stepper("lane1", {{"buffer_status", "Trailing"}});
    check_lanes();
    CHECK(helper.get_lane_sensors(0).buffer_status == "Trailing");

    helper.feed_afc_stepper("lane1", {{"filament_name", ""},
                                      {"bed_temp", nullptr},
                                      {"multi_color_hexes", nlohmann::json::array()},
                                      {"spool_id", nullptr}});
    CHECK(slot(0).spool_name.empty());
    CHECK(slot(0).bed_temp == 0);
    CHECK(slot(0).multi_color_hexes.empty());
    CHECK_FALSE(slot(0).is_multi_color());
}

TEST_CASE("AFC load, unload and tool change stay busy until the macro acks",
          "[ams][afc][dispatch][1183]") {
    enum class Op { Load, Unload, ChangeTool };
    struct Row {
        const char* name;
        Op op;
        const char* command;
        AmsAction busy;
    };
    const Row row =
        GENERATE(Row{"load", Op::Load, "CHANGE_TOOL LANE=lane4", AmsAction::LOADING},
                 Row{"unload", Op::Unload, "TOOL_UNLOAD LANE=lane2", AmsAction::UNLOADING},
                 Row{"tool change", Op::ChangeTool, "T1", AmsAction::SELECTING});
    INFO(row.name);

    AfcDispatchAckHelper h;
    if (row.op == Op::Load) {
        REQUIRE(h.load_filament(3).success());
        CHECK(h.get_system_info().pending_target_slot == 3);
    } else if (row.op == Op::Unload) {
        h.mark_filament_loaded(true);
        REQUIRE(h.unload_filament(1).success());
    } else {
        REQUIRE(h.change_tool(1).success());
    }
    REQUIRE(h.sent() == std::vector<std::string>{row.command});
    REQUIRE(h.action() == row.busy);

    h.ack(0);

    CHECK(h.action() == AmsAction::IDLE);
    CHECK(trace_contains(h.trace(), row.busy));
    CHECK(h.trace().back() == AmsAction::IDLE);
    CHECK(h.get_system_info().pending_target_slot == -1);
    if (row.op == Op::Load) {
        CHECK(h.get_system_info().path_active_slot() == -1);
    }
}

TEST_CASE("AFC names the lane a load is headed for until the load ends",
          "[ams][afc][dispatch][spool_spin]") {
    AfcDispatchAckHelper h;
    REQUIRE(h.load_filament(3).success());
    CHECK(h.get_system_info().pending_target_slot == 3);
    // AFC takes the load over, then the macro acks while it is still loading: the incoming
    // lane stays named, so its spool keeps turning for the whole load.
    h.feed_state("Loading");
    h.ack(0);
    CHECK(h.get_system_info().pending_target_slot == 3);
    h.feed_state("Idle");
    CHECK(h.get_system_info().pending_target_slot == -1);
}

TEST_CASE("AFC console load routes the lane it works to the toolhead",
          "[ams][afc][dispatch][toolchange]") {
    AfcDispatchAckHelper h;
    h.feed_afc({{"current_state", "Idle"}, {"current_load", nullptr}, {"current_lane", nullptr}});
    REQUIRE(h.get_system_info().path_active_slot() == -1);

    // TOOL_LOAD typed at the console: AFC names the lane only in current_lane, and no
    // toolchange target comes with it.
    h.feed_afc({{"current_state", "Loading"}, {"current_lane", "lane3"}});
    REQUIRE(h.get_system_info().action == AmsAction::LOADING);
    REQUIRE(h.get_system_info().pending_target_slot == -1);
    REQUIRE(h.get_system_info().current_slot == -1);
    CHECK(h.get_system_info().path_active_slot() == 2);

    // Seated: the loaded lane is the route from here.
    h.feed_afc({{"current_state", "Idle"}, {"current_load", "lane3"}});
    CHECK(h.get_system_info().path_active_slot() == 2);
}

TEST_CASE("AFC lane change shows the incoming lane through the load half",
          "[ams][afc][dispatch][spool_spin][toolchange]") {
    AfcDispatchAckHelper h;
    h.feed_afc({{"current_state", "Idle"}, {"current_load", "lane1"}, {"current_lane", nullptr}});
    REQUIRE(h.get_system_info().current_slot == 0);

    // CHANGE_TOOL unloads lane1, reports Idle between the halves, then loads lane3.
    auto change_to_lane3 = [&h]() {
        h.feed_afc({{"current_state", "Unloading"}, {"next_lane", "lane3"}});
        h.feed_afc(
            {{"current_state", "Idle"}, {"current_load", nullptr}, {"current_lane", nullptr}});
        CHECK(h.get_system_info().action == AmsAction::UNLOADING);
        CHECK(h.get_system_info().pending_target_slot == 2);
        h.feed_afc({{"current_state", "Loading"}});
        CHECK(h.get_system_info().path_active_slot() == 2);
        h.feed_afc({{"current_state", "Idle"},
                    {"current_load", "lane3"},
                    {"current_lane", nullptr},
                    {"next_lane", nullptr}});
        CHECK(h.get_system_info().pending_target_slot == -1);
        CHECK(h.get_system_info().path_active_slot() == 2);
    };

    SECTION("a load the user started") {
        REQUIRE(h.load_filament(2).success());
        change_to_lane3();
    }
    SECTION("a tool change from the print's gcode") {
        change_to_lane3();
    }
}

TEST_CASE("AFC load that never starts names no incoming lane", "[ams][afc][dispatch]") {
    AfcDispatchAckHelper h;

    SECTION("its homing move fails") {
        h.homed = false;
        h.fail_g28 = true;
        REQUIRE(h.load_filament(2).success());
        REQUIRE(h.sent().size() == 1);
        CHECK(h.action() == AmsAction::IDLE);
    }
    SECTION("Klipper restarts under it") {
        REQUIRE(h.load_filament(2).success());
        REQUIRE(h.get_system_info().pending_target_slot == 2);
        h.on_klipper_restarted();
        CHECK(h.action() == AmsAction::IDLE);
    }
    CHECK(h.get_system_info().pending_target_slot == -1);
    CHECK(h.get_system_info().path_active_slot() == -1);
}

TEST_CASE("AFC dispatch resolves in the queue pass after the macro ack",
          "[ams][afc][dispatch][threading][1761]") {
    AfcLiveDispatchHelper h;

    REQUIRE(h.load_filament(2).success());
    REQUIRE(h.get_current_action() == AmsAction::LOADING);
    CHECK(helix::ui::UpdateQueueTestAccess::passes_until(
              [&] { return h.get_current_action() == AmsAction::IDLE; }) == 1);
}

TEST_CASE("AFC macro ack does not truncate a toolchange AFC took over",
          "[ams][afc][dispatch][1183]") {
    AfcDispatchAckHelper h;

    REQUIRE(h.load_filament(0).success());
    REQUIRE(h.action() == AmsAction::LOADING);

    // AFC entered the toolchange for real and is driving its own state machine.
    h.feed_state("ToolSwap");
    REQUIRE(h.action() == AmsAction::SELECTING);

    // The macro's ack lands while AFC is still cutting. Forcing IDLE here would
    // end the operation in the UI 60 seconds early.
    h.ack(0);
    REQUIRE(h.action() == AmsAction::SELECTING);

    h.feed_state("Cutting");
    REQUIRE(h.action() == AmsAction::CUTTING);

    // AFC's own terminating frame is what resolves it.
    h.feed_state("Idle");
    REQUIRE(h.action() == AmsAction::IDLE);
}

TEST_CASE("AFC Idle re-echo between dispatch and ack still ends the operation",
          "[ams][afc][dispatch][1183]") {
    AfcDispatchAckHelper h;

    REQUIRE(h.load_filament(2).success());
    REQUIRE(h.action() == AmsAction::LOADING);

    // AFC re-echoes the state it was already in. That is NOT AFC taking over —
    // it is the no-op — but the frame itself already produced the LOADING ->
    // IDLE transition the UI needs, so the later ack has nothing left to do.
    h.feed_state("Idle");
    REQUIRE(h.action() == AmsAction::IDLE);
    REQUIRE(trace_contains(h.trace(), AmsAction::LOADING));

    h.ack(0);
    REQUIRE(h.action() == AmsAction::IDLE);
}

TEST_CASE("AFC second dispatch invalidates the first dispatch's pending ack",
          "[ams][afc][dispatch][1183]") {
    AfcDispatchAckHelper h;

    REQUIRE(h.load_filament(0).success());
    REQUIRE(h.action() == AmsAction::LOADING);

    // AFC re-echoes Idle, so the action is no longer busy and the next operation
    // passes check_preconditions() — but the first dispatch's ack is still out
    // there, unfired.
    h.feed_state("Idle");
    REQUIRE(h.action() == AmsAction::IDLE);

    h.mark_filament_loaded(true);
    REQUIRE(h.unload_filament(1).success());
    REQUIRE(h.action() == AmsAction::UNLOADING);

    // The stale ack must not resolve the unload that is now in flight.
    h.ack(0);
    REQUIRE(h.action() == AmsAction::UNLOADING);

    // The current dispatch's own ack still works.
    h.ack(1);
    REQUIRE(h.action() == AmsAction::IDLE);
}

TEST_CASE("AFC optimistic dispatch stamps the stuck-action clock",
          "[ams][afc][dispatch][timeout][1183]") {
    AfcDispatchAckHelper h;

    // Age the clock before dispatching. Without its own stamp the new action
    // would inherit this elapsed time and blow the 180s LOADING budget on its
    // very first poll.
    h.age_action(std::chrono::seconds(1000));
    REQUIRE(h.load_filament(0).success());

    h.age_action(std::chrono::seconds(170));
    (void)h.get_system_info(); // the sidebar's stall-watchdog poll
    REQUIRE(h.action() == AmsAction::LOADING);

    h.age_action(std::chrono::seconds(200));
    (void)h.get_system_info();
    REQUIRE(h.action() == AmsAction::ERROR);
    // A timeout on an action AFC never acknowledged must not latch: the latch
    // keys on last_raw_state_, which here is still AFC's idle token, and would
    // re-force ERROR on every subsequent Idle frame.
    REQUIRE_FALSE(h.latched());
    h.feed_state("Idle");
    REQUIRE(h.action() == AmsAction::IDLE);
}

TEST_CASE("AFC stuck-action timeout still fires for an op AFC took over",
          "[ams][afc][dispatch][timeout][1183]") {
    AfcDispatchAckHelper h;

    REQUIRE(h.load_filament(0).success());
    h.feed_state("Loading");
    REQUIRE(h.action() == AmsAction::LOADING);

    // AFC reports the same busy state forever and no ack ever arrives.
    h.age_action(std::chrono::seconds(200));
    h.feed_state("Loading");

    REQUIRE(h.action() == AmsAction::ERROR);
    // AFC owns this action, so the latch DOES arm — otherwise the next frame's
    // "Loading" would map straight back to LOADING and flap.
    REQUIRE(h.latched());
    h.feed_state("Loading");
    REQUIRE(h.action() == AmsAction::ERROR);
}

// Bypass: AFC answers for itself once the sidebar stops chaining (#1229 defect 6)
//
// allows_implicit_chaining() == false means the sidebar sends exactly one
// command and lets AFC refuse. That only helps if AFC actually refuses:
// execute_gcode() is fire-and-forget (returns success before Klipper answers,
// silent=true), so without the precondition in enable_bypass() the pass-through
// would report success and change nothing — a silent lie in place of an
// unrequested unload. These pin the refusal that makes the policy safe.
// The policy half is covered in test_ams_bypass_no_chaining.cpp.

TEST_CASE("AFC enable_bypass is refused only while filament is at the toolhead",
          "[ams][afc][bypass][1229][hub_strand]") {
    enum class Toolhead { Loaded, Empty, FailedLoad };
    const auto toolhead = GENERATE(Toolhead::Loaded, Toolhead::Empty, Toolhead::FailedLoad);
    CAPTURE(static_cast<int>(toolhead));

    AmsBackendAfcTestHelper helper;
    helper.set_running(true);
    helper.initialize_test_lanes(4);
    helper.set_supports_bypass(true);
    if (toolhead == Toolhead::FailedLoad) {
        helper.feed_afc_state(
            {{"current_state", "Idle"}, {"current_lane", "lane2"}, {"current_load", nullptr}});
        helper.set_tool_start_sensor(false);
    } else {
        helper.set_current_slot(toolhead == Toolhead::Loaded ? 1 : -1);
        helper.set_filament_loaded(toolhead == Toolhead::Loaded);
    }
    helper.clear_captured_gcodes();

    const AmsError err = helper.enable_bypass();

    if (toolhead == Toolhead::Loaded) {
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK_FALSE(err.user_msg.empty());
        CHECK_FALSE(helper.has_gcode_starting_with("SET_FILAMENT_SENSOR"));
    } else {
        CHECK(err.result == AmsResult::SUCCESS);
        CHECK(helper.has_gcode("SET_FILAMENT_SENSOR SENSOR=bypass ENABLE=1"));
    }
}

// Tool number comes from th_extruder_name, not the AFC_extruder section name
//
// AFC derives a toolhead's tool index from `th_extruder_name`
// (AFC_extruder.py:222-223 = `config.get("extruder_name", <section name>)`,
// consumed at AFC_Toolchanger.py:231-232, both v1.2.0). That value is published
// in NO get_status() anywhere — configfile.settings is the only surface that
// carries it. Deriving it from the SECTION name fails on anything that is not
// `extruder<N>`, and must not fall back to mapping every toolhead to T0.

TEST_CASE("AFC extruder tool index prefers configfile extruder_name",
          "[ams][afc][extruder_tool_index]") {
    struct Row {
        const char* section;
        const char* configured; // nullptr = no configfile answer
        const char* klipper;
        int index; // -1 = unresolved, never a silent T0
    };
    // Klipper lowercases section headers, so the lookup ignores case. A name that
    // is no extruder falls back to the section name.
    const Row row = GENERATE(
        Row{"extruder", nullptr, nullptr, 0}, Row{"extruder1", nullptr, nullptr, 1},
        Row{"extruder12", nullptr, nullptr, 12}, Row{"e0", "e0", "extruder", 0},
        Row{"e1", "e1", "extruder1", 1}, Row{"extruder1", "extruder1", "extruder3", 3},
        Row{"T1", "t1", "extruder1", 1}, Row{"e1", nullptr, nullptr, -1},
        Row{"left_head", nullptr, nullptr, -1}, Row{"extruder2", "extruder2", "not_a_tool", 2});
    CAPTURE(row.section, row.index);

    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes(4);
    if (row.configured) {
        helper.seed_extruder_klipper_names({{row.configured, row.klipper}});
    }
    CHECK(helper.tool_index_for(row.section) == row.index);
}

TEST_CASE_METHOD(AfcFourLanes, "AFC unresolvable extruder makes no lane attribution claim",
                 "[ams][afc][extruder_tool_index]") {
    // Two toolheads named so the section name carries no index. If both
    // resolved to T0 each would in turn claim to be the active tool, and
    // current_slot would track whichever AFC_extruder frame arrived last.
    // AFC.extruders is what routes an "AFC_extruder <name>" frame to a parser.
    helper.feed_afc_state({{"extruders", {"e0", "e1"}}});
    REQUIRE(helper.get_extruder_names() == std::vector<std::string>{"e0", "e1"});

    helper.feed_afc_extruder("e0", {{"lane_loaded", "lane1"}});
    helper.feed_afc_extruder("e1", {{"lane_loaded", "lane3"}});

    REQUIRE(helper.get_system_info().current_slot == -1);

    // Once configfile resolves the names, attribution works again: e1 is T1,
    // and with current_tool unset the first resolvable claim is honoured.
    helper.seed_extruder_klipper_names({{"e0", "extruder"}, {"e1", "extruder1"}});
    helper.feed_afc_extruder("e1", {{"lane_loaded", "lane3"}});
    REQUIRE(helper.get_system_info().current_slot == 2); // lane3
}

TEST_CASE("AFC configfile answers the extruder names and whether a toolhead sensor is fitted",
          "[ams][afc][configfile][toolhead_sensor]") {
    using Names = std::vector<std::pair<std::string, std::string>>;
    struct Row {
        const char* name;
        const char* configfile; // status.configfile; nullptr = an empty response
        bool answered;
        Names names;
        bool fitted; // unfitted also fires one state change
    };
    const Row row =
        GENERATE(Row{"names read case-insensitively",
                     R"({"settings": {"AFC_extruder T0": {"extruder_name": "extruder"},
                             "afc_extruder t1": {"extruder_name": "extruder1"},
                             "afc_extruder t2": {"pin_tool_start": "PA1"},
                             "afc_toolchanger tc": {"x": 1}, "stepper_x": {"step_pin": "PB1"}}})",
                     true, Names{{"t0", "extruder"}, {"t1", "extruder1"}}, true},
                 Row{"empty settings is an answer", R"({"settings": {}})", true, {}, true},
                 Row{"no extruder section", R"({"settings": {"stepper_x": {}}})", true, {}, true},
                 Row{"pin_tool_start wired",
                     R"({"settings": {"afc_extruder extruder":
                             {"pin_tool_start": "Turtle_1:PA1", "pin_tool_end": ""}}})",
                     true,
                     {},
                     true},
                 Row{"only pin_tool_end wired",
                     R"({"settings": {"afc_extruder extruder": {"pin_tool_end": "PB2"}}})",
                     true,
                     {},
                     true},
                 Row{"tool_start borrowed from the buffer",
                     R"({"settings": {"afc_extruder extruder": {"pin_tool_start": "buffer"}}})",
                     true,
                     {},
                     false},
                 Row{"no pins, non-string extruder_name",
                     R"({"settings": {"afc_extruder extruder": {"extruder_name": 5}}})",
                     true,
                     {},
                     false},
                 Row{"empty response", nullptr, false, {}, true},
                 Row{"no settings", R"({"config": 1})", false, {}, true},
                 Row{"settings not an object", R"({"settings": "oops"})", false, {}, true});
    INFO(row.name);

    nlohmann::json response = nlohmann::json::object();
    if (row.configfile) {
        response["result"]["status"]["configfile"] =
            nlohmann::json::parse(row.configfile, nullptr, false);
    }
    const auto topo = AmsBackendAfc::parse_configfile_topology(response);
    CHECK(topo.answered == row.answered);
    REQUIRE(topo.extruder_names.size() == row.names.size());
    for (const auto& [section, klipper] : row.names) {
        CHECK(topo.extruder_names.at(section) == klipper);
    }

    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes(4);
    int state_events = 0;
    helper.set_event_callback([&](const std::string& event, const std::string&) {
        state_events += event == AmsBackend::EVENT_STATE_CHANGED;
    });
    REQUIRE(helper.get_system_info().units[0].has_toolhead_sensor);
    AfcTestAccess::apply_configfile_topology(helper, topo);
    CHECK(helper.get_system_info().units[0].has_toolhead_sensor == row.fitted);
    CHECK(state_events == (row.fitted ? 0 : 1));
}

// Empty carriage: an AFC toolchanger with every head parked mounts no tool

TEST_CASE("AFC reports an empty carriage only on a toolchanger",
          "[ams][afc][toolchanger][empty-carriage]") {
    struct Row {
        const char* name;
        const char* frames; // JSON array of status frames
        std::optional<int> tool;
        bool can_be_empty;
    };
#define TWO_HEADS R"({"AFC": {"extruders": ["extruder", "extruder1"]}},)"
#define MOUNT_T1 R"({"toolchanger": {"tool_number": 1, "status": "ready"}})"
    const Row row = GENERATE(
        Row{"T1 mounted", "[" TWO_HEADS MOUNT_T1 "]", 1, true},
        Row{"every head parked, a lane still loaded",
            "[" TWO_HEADS MOUNT_T1
            R"(, {"toolchanger": {"tool_number": -1, "status": "ready"}},
                 {"AFC": {"current_load": "lane2"}}])",
            -1, true},
        Row{"on_shuttle false on every head",
            "[" TWO_HEADS
            R"({"AFC": {"current_load": "lane2"}, "AFC_extruder extruder": {"on_shuttle": false},
                "AFC_extruder extruder1": {"on_shuttle": false}}])",
            -1, true},
        Row{"single toolhead, loaded", R"([{"AFC": {"current_load": "lane2"}}])", 1, false},
        Row{"single toolhead, unloaded",
            R"([{"AFC": {"current_load": "lane2"}}, {"AFC": {"current_load": null}}])",
            std::nullopt, false});
#undef TWO_HEADS
#undef MOUNT_T1
    INFO(row.name);

    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes(4);
    const auto frames = nlohmann::json::parse(row.frames, nullptr, false);
    REQUIRE(frames.is_array());
    for (const auto& frame : frames) {
        helper.feed_status_update(frame);
    }

    CHECK(helper.carriage_can_be_empty() == row.can_be_empty);
    const auto topo = helix::build_ams_topology(&helper);
    REQUIRE(topo.has_value());
    CHECK(topo->allows_empty_carriage == row.can_be_empty);
    if (row.tool) {
        CHECK(helper.get_system_info().current_tool == *row.tool);
        CHECK(topo->active_tool == *row.tool);
        if (*row.tool == -1) {
            CHECK(helper.get_system_info().current_slot == -1);
        }
    }
}

TEST_CASE("AFC toolchanger: only the carriage's own fault marks the docked heads",
          "[ams][afc][toolchanger][empty-carriage]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes(4);
    helper.feed_afc_state({{"extruders", {"extruder", "extruder1"}}});
    helper.feed_status_update(
        nlohmann::json{{"toolchanger", {{"tool_number", 0}, {"status", "ready"}}}});
    REQUIRE(helper.carriage_can_be_empty());

    // A lane fault: AFC reports Error, the changer stays ready.
    helper.feed_afc_state({{"current_state", "Error"}});
    REQUIRE(helper.get_system_info().action == AmsAction::ERROR);
    CHECK_FALSE(helper.fault_concerns_carriage());

    // klipper-toolchanger itself reports the fault.
    helper.feed_status_update(nlohmann::json{{"toolchanger", {{"status", "error"}}}});
    CHECK(helper.fault_concerns_carriage());

    helper.feed_status_update(nlohmann::json{{"toolchanger", {{"status", "ready"}}}});
    CHECK_FALSE(helper.fault_concerns_carriage());
}
