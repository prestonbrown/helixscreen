// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_detail.h"

#include "ams_backend_happy_hare_split_common.h"
#include "ams_unit_link.h"

#include <array>

TEST_CASE("Happy Hare tuning lives in Moonraker and drops what the config has outgrown",
          "[ams][happy_hare][hh_v4][hh_overrides]") {
    // One saved against the built-in 60 while the printer's own default could
    // not be read (the printer's real default is 80); one saved against a real
    // default the printer has since changed, which is stale.
    TuningRig rig({{"gear_from_spool_speed", {{"value", 95.0}, {"config_default", 60.0}}},
                   {"gear_unload_speed", {{"value", 99.0}, {"config_default", 111.0}}},
                   {"gear_from_buffer_speed", {{"value", 120.0}, {"config_default", 150.0}}},
                   {"toolhead_ooze_reduction", {{"value", 1.5}, {"config_default", 2.0}}}});
    rig.connect();

    const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
    REQUIRE(o.gear_from_spool_speed);
    CHECK(*o.gear_from_spool_speed == Catch::Approx(95.0f));
    CHECK_FALSE(o.gear_unload_speed);
    CHECK(o.gear_from_buffer_speed == std::optional<float>(120.0f));
    CHECK(o.toolhead_ooze_reduction == std::optional<float>(1.5f));
    // The built-in-default record is re-pointed at the printer's, in Moonraker.
    CHECK(rig.stored()["gear_from_spool_speed"]["config_default"] == Catch::Approx(80.0));
    CHECK(rig.reg->has_gcode_containing("GEAR_LOAD_SPEED=95"));
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare endless spool groups follow the gate map with auto groups on",
                 "[ams][happy_hare][endless_spool][auto_groups]") {
    helper.initialize_test_gates(4);
    nlohmann::json fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    SECTION("auto groups on") {
        fx["configfile_settings"]["mmu_parameters"]["endless_spool_auto_groups"] = 1;
        connect_with_fixture(helper, client, fx);

        const auto caps = helper.get_endless_spool_capabilities();
        CHECK_FALSE(caps.editable());
        CHECK(caps.restriction == helix::printer::EndlessSpoolRestriction::GroupsFollowSlots);
        CHECK_FALSE(helix::printer::endless_spool_restriction_text(caps.restriction).empty());
        // ENABLE= is still honored.
        CHECK(caps.switchable);
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.set_endless_spool_backup(0, 1).success());
        CHECK_FALSE(helper.has_gcode_containing("GROUPS="));
    }
    SECTION("auto groups off, or a Happy Hare without the option") {
        if (GENERATE(true, false)) {
            fx["configfile_settings"]["mmu_parameters"]["endless_spool_auto_groups"] = 0;
        }
        connect_with_fixture(helper, client, fx);
        CHECK(helper.get_endless_spool_capabilities().editability ==
              helix::printer::EndlessSpoolEditability::Group);
    }
}

TEST_CASE("Happy Hare keeps a gate's weight beside the gate map before 4.2, inside it from 4.2",
          "[ams][happy_hare][review][gate_weights]") {
    const bool in_gate_map = GENERATE(false, true);
    CAPTURE(in_gate_map);
    TuningRig rig;
    rig.connect(in_gate_map ? happy_hare_fixture_at("4.2.0") : v3_linear_fixture());
    const SlotInfo original = rig.reg->get_slot_info(0);
    SlotInfo edited = original;
    edited.remaining_weight_g = in_gate_map ? 500.4f : 500.0f;
    if (in_gate_map) {
        edited.total_weight_g = 1000.0f;
    }
    REQUIRE(rig.reg->commit_user_edit(0, original, edited).success());
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    const nlohmann::json kept =
        rig.printer.client.mock_db_get("helix-screen-hh-overrides", "lane1");
    if (!in_gate_map) {
        REQUIRE(kept.is_object());
        CHECK(kept["remaining_weight_g"] == Catch::Approx(500.0));
        CHECK_FALSE(helix::ams::lane_sources(rig.reg->lane_id(0)).pending.has_value());
    } else {
        CHECK(rig.reg->has_gcode("MMU_GATE_MAP GATE=0 WEIGHT=500 INITIAL_WEIGHT=1000 TEMP=0"));
        if (kept.is_object()) {
            CHECK((!kept.contains("remaining_weight_g") || kept["remaining_weight_g"].is_null()));
            CHECK((!kept.contains("total_weight_g") || kept["total_weight_g"].is_null()));
        }
    }
}

TEST_CASE("Happy Hare 4.2 takes over the weights a 4.1 record kept, once",
          "[ams][happy_hare][gate_weights]") {
    TuningRig rig;
    for (const auto& [key, lane, grams] :
         {std::tuple{"lane1", "0", 640}, {"lane2", "1", 300}, {"lane3", "2", 210}}) {
        rig.printer.client.mock_db_set("helix-screen-hh-overrides", key,
                                       {{"lane", lane},
                                        {"writer", "helixscreen"},
                                        {"remaining_weight_g", grams},
                                        {"total_weight_g", 1000}});
    }
    rig.connect(happy_hare_fixture_at("4.2.0"));
    // Gate 1's gate map already holds a weight, which is never overwritten. Gate
    // 2's spool is Spoolman's, and its old weight stays off the gate after unlink.
    nlohmann::json frame{{"gate_remaining_weight", {-1, 450, -1, -1}},
                         {"gate_initial_weight", {-1, -1, -1, -1}},
                         {"gate_spool_id", {-1, -1, 7, -1}}};
    for (int i = 0; i < 2; ++i) {
        rig.reg->feed_mmu_status(frame);
        helix::ui::UpdateQueue::instance().drain();
        frame["gate_spool_id"][2] = -1;
    }
    CHECK_FALSE(rig.reg->has_gcode_containing("GATE=2 "));
    CHECK(rig.printer.client.mock_db_get("helix-screen-hh-overrides", "lane3")["total_weight_g"]
              .is_null());
    const auto& sent = rig.reg->captured_gcodes;
    CHECK(std::count(sent.begin(), sent.end(),
                     "MMU_GATE_MAP GATE=0 WEIGHT=640 INITIAL_WEIGHT=1000 TEMP=0 QUIET=1") == 1);
    CHECK(rig.reg->has_gcode("MMU_GATE_MAP GATE=1 INITIAL_WEIGHT=1000 TEMP=0 QUIET=1"));
    CHECK_FALSE(rig.reg->has_gcode_containing("GATE=1 WEIGHT"));
    CHECK(rig.printer.client.mock_db_get("helix-screen-hh-overrides", "lane1")["remaining_weight_g"]
              .is_null());
}

TEST_CASE("a gate name another client clears shows as cleared", "[ams][happy_hare][review]") {
    TuningRig rig;
    rig.printer.client.mock_db_set(
        "helix-screen-hh-overrides", "lane1",
        {{"lane", "0"}, {"writer", "helixscreen"}, {"name", "PolyTerra Charcoal"}});
    rig.connect(v3_linear_fixture());
    // The extras record is read and filed on the lane.
    REQUIRE(helix::ams::lane_sources(rig.reg->lane_id(0)).record.has_value());
    rig.reg->feed_mmu_status(
        {{"gate_name", nlohmann::json::array({"PolyTerra Charcoal", "", "", ""})}});
    REQUIRE(rig.reg->get_slot_info(0).spool_name == "PolyTerra Charcoal");

    // Mainsail's MMU_GATE_MAP GATE=0 NAME= empties the gate map's name.
    rig.reg->feed_mmu_status({{"gate_name", nlohmann::json::array({"", "", "", ""})}});
    CHECK(rig.reg->get_slot_info(0).spool_name.empty());
}

TEST_CASE("a Happy Hare tuning change is written to Moonraker, not the local config",
          "[ams][happy_hare][hh_overrides]") {
    ScopedConfig config;
    TuningRig rig;
    rig.connect(v3_linear_fixture());
    REQUIRE(rig.reg->execute_device_action("gear_from_spool_speed", std::any(70.0)).success());
    CHECK(rig.stored()["gear_from_spool_speed"]["value"] == Catch::Approx(70.0));
    // Clog detection is the MMU's to report, so it is never stored.
    REQUIRE(
        rig.reg->execute_device_action("clog_detection", std::any(std::string("Auto"))).success());
    CHECK_FALSE(rig.stored().contains("clog_detection"));
    CHECK_FALSE(config->exists("/hh_overrides"));
    CHECK_FALSE(config->exists(config->df() + "hh_overrides"));
}

TEST_CASE("a Happy Hare tuning change before the document is read keeps what Moonraker holds",
          "[ams][happy_hare][hh_overrides]") {
    ScopedConfig config;
    TuningRig rig({{"gear_unload_speed", {{"value", 90.0}, {"config_default", 80.0}}}});
    // The tuning read, which follows the configfile answer, fails.
    HappyHareTestAccess::on_started(*rig.reg);
    helix::ui::UpdateQueue::instance().drain();
    rig.printer.client.fail_next("server.database.get_item");
    REQUIRE(rig.client.reply_to_last(
        kObjectsQuery,
        nlohmann::json{
            {"result",
             {{"status",
               {{"configfile", {{"settings", v3_linear_fixture()["configfile_settings"]}}}}}}}}));
    for (int i = 0; i < 3; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    REQUIRE_FALSE(HappyHareTestAccess::user_overrides(*rig.reg).gear_unload_speed);
    REQUIRE(rig.stored().contains("gear_unload_speed"));

    REQUIRE(rig.reg->execute_device_action("gear_from_spool_speed", std::any(70.0)).success());
    for (int i = 0; i < 3; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }

    // The change is read into the stored document, not written over it.
    const nlohmann::json stored = rig.stored();
    REQUIRE(stored.contains("gear_unload_speed"));
    REQUIRE(stored.contains("gear_from_spool_speed"));
    CHECK(stored["gear_unload_speed"]["value"] == Catch::Approx(90.0));
    CHECK(stored["gear_from_spool_speed"]["value"] == Catch::Approx(70.0));
    const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
    REQUIRE(o.gear_from_spool_speed);
    CHECK(*o.gear_from_spool_speed == Catch::Approx(70.0f));
}

TEST_CASE("a local Happy Hare tuning record moves to Moonraker once",
          "[ams][happy_hare][hh_overrides]") {
    ScopedConfig config;
    config->set<float>("/hh_overrides/gear_from_spool_speed/value", 95.0f);
    config->set<float>("/hh_overrides/gear_from_spool_speed/config_default", 80.0f);

    SECTION("Moonraker holds none: it moves") {
        TuningRig rig;
        rig.connect();
        CHECK_FALSE(config->exists("/hh_overrides"));
        CHECK(rig.stored()["gear_from_spool_speed"]["value"] == Catch::Approx(95.0));
        const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
        REQUIRE(o.gear_from_spool_speed);
        CHECK(*o.gear_from_spool_speed == Catch::Approx(95.0f));
    }
    SECTION("Moonraker already holds a document: it wins") {
        TuningRig rig({{"gear_unload_speed", {{"value", 90.0}, {"config_default", 80.0}}}});
        rig.connect();
        CHECK_FALSE(rig.stored().contains("gear_from_spool_speed"));
        CHECK_FALSE(HappyHareTestAccess::user_overrides(*rig.reg).gear_from_spool_speed);
    }
}

TEST_CASE("Happy Hare selector speed override survives a restart under either key",
          "[ams][happy_hare][hh_v4]") {
    const nlohmann::json saved = [] {
        TuningRig first;
        first.connect(v3_linear_fixture());
        REQUIRE(first.reg->execute_device_action("selector_speed", std::any(180.0)).success());
        return first.stored();
    }();
    CHECK(saved.contains("selector_move_speed"));
    // An older record is filed under the action id.
    const nlohmann::json older = {
        {"selector_speed", {{"value", 180.0}, {"config_default", 200.0}}}};
    for (const auto& tuning : {saved, older}) {
        CAPTURE(tuning.dump());
        TuningRig rig(tuning);
        rig.connect(v3_linear_fixture());
        const auto& o = HappyHareTestAccess::user_overrides(*rig.reg);
        REQUIRE(o.selector_move_speed);
        CHECK(*o.selector_move_speed == Catch::Approx(180.0f));
    }
}

TEST_CASE_METHOD(HhHelper,
                 "Happy Hare v3 eSpooler list covering only some gates is not read per gate",
                 "[ams][happy_hare][hh_v4]") {
    // v3 lists only the gates with an eSpooler fitted: here two of four.
    helper.test_parse_mmu_state({{"gate_status", {1, 1, 1, 1}},
                                 {"gate", 1},
                                 {"espooler", {"rewind", "assist"}},
                                 {"espooler_active", "print"}});
    CHECK(helper.get_system_info().espooler_state == "print");
    // One entry per gate lines up even on v3.
    helper.test_parse_mmu_state({{"espooler", {"off", "rewind", "off", "off"}}});
    CHECK(helper.get_system_info().espooler_state == "rewind");
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare reapplies each override alone, under its version's name",
                 "[ams][happy_hare][hh_v4]") {
    struct Row {
        double version; // 3.01 has no gear unload speed yet
        const char* selector;
        const char* second; // after GEAR_FROM_SPOOL_SPEED
    };
    const Row row = GENERATE(Row{3.01, "LinearSelector", "MMU_TEST_CONFIG SELECTOR_MOVE_SPEED=180"},
                             // No moving carriage, so no selector speed.
                             Row{3.42, "VirtualSelector", "MMU_TEST_CONFIG GEAR_UNLOAD_SPEED=90"});
    CAPTURE(row.version, row.selector);
    connect_with_fixture(helper, client, v3_fixture(row.version, row.selector));
    auto& o = HappyHareTestAccess::user_overrides(helper);
    o = {};
    o.gear_from_spool_speed = 70.0f;
    o.gear_unload_speed = 90.0f;
    o.selector_move_speed = 180.0f;
    helper.clear_captured_gcodes();
    helper.test_reapply_overrides();
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_TEST_CONFIG GEAR_FROM_SPOOL_SPEED=70", row.second});
}

TEST_CASE_METHOD(HhHelper,
                 "Happy Hare v4 frame names v4 parameters before the config query answers",
                 "[ams][happy_hare][hh_v4]") {
    helper.set_config_defaults_for_test();
    auto frame =
        helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json")["mmu_status"];
    frame["tangle_prevention"] = nullptr;
    helper.test_parse_mmu_state(frame);
    helper.clear_captured_gcodes();
    helper.execute_device_action("gear_from_spool_speed", std::any(70.0));
    CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_TEST_CONFIG GEAR_LOAD_SPEED=70"});
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare v4 treats a disabled toolhead sensor as not fitted",
                 "[ams][happy_hare][hh_v4]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    helper.clear_captured_gcodes();
    REQUIRE(helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(30.0)).success());
    // v4 publishes a disabled sensor as null, and refuses its distance.
    helper.test_parse_mmu_state({{"sensors", {{"toolhead", nullptr}, {"extruder", false}}}});
    CHECK_FALSE(helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(31.0)));
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_TEST_CONFIG TOOLHEAD_SENSOR_TO_NOZZLE=30.0 UNIT=1"});
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare whole-machine drying stops the units it started when one refuses",
                 "[ams][happy_hare][hh_v4]") {
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    helper.clear_captured_gcodes();
    helper.fail_gcode = "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9";

    CHECK_FALSE(helper.start_drying(50.0f, 60, -1, -1));
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=0 GATES=0,1,2,3,4,5",
                                   "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9",
                                   "MMU_HEATER STOP=1 UNIT=0 GATES=0,1,2,3,4,5"});
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare v4 unit encoder flag comes from the unit's configured encoder",
                 "[ams][happy_hare][hh_v4][hh_multi_unit]") {
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    fx["mmu_machine"]["unit_0"]["selector_type"] = "LinearSelector"; // no encoder configured
    const bool split_unchanged = GENERATE(true, false);
    CAPTURE(split_unchanged);
    if (split_unchanged) {
        fx["mmu_machine"]["unit_0"].erase("display_name");
    }
    helper.test_parse_mmu_state(fx["mmu_status"]);
    helper.mark_unit(0, "kept");
    connect_with_fixture(helper, client, fx);

    if (split_unchanged) {
        CHECK(helper.unit_marker(0) == "kept"); // not rebuilt, only refreshed
    }
    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].topology == PathTopology::LINEAR);
    CHECK_FALSE(info.units[0].has_encoder);
    CHECK_FALSE(action_enabled(helper, "calibrate_encoder"));
}

TEST_CASE("Happy Hare gate_vendor is the lane brand unless the user declared one",
          "[ams][happy_hare][hh_v4]") {
    using nlohmann::json;
    struct Row {
        const char* name;
        const char* declared; // override brand, nullptr = none
        std::vector<json> frames;
        const char* brand0;
    };
    const Row rows[] = {
        {"a vendor lands", nullptr, {{{"gate_vendor", json::array({"QIDI", ""})}}}, "QIDI"},
        {"an empty vendor clears it",
         nullptr,
         {{{"gate_vendor", json::array({"QIDI", ""})}}, {{"gate_vendor", json::array({"", ""})}}},
         ""},
        {"a frame without gate_vendor leaves it alone",
         nullptr,
         {{{"gate_material", json::array({"PLA", "PETG"})}}},
         ""},
        {"an empty vendor keeps a declared brand",
         "Polymaker",
         {{{"gate_vendor", json::array({"QIDI", ""})}}, {{"gate_vendor", json::array({"", ""})}}},
         "Polymaker"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        if (row.declared) {
            helix::ams::FilamentSlotOverride o;
            o.brand = row.declared;
            helper.set_gate_override(0, o);
        }
        for (const auto& f : row.frames)
            helper.feed_mmu_status(f);
        CHECK(helper.get_slot_info(0).brand == row.brand0);
        CHECK(helper.get_slot_info(1).brand.empty());
    }
}

TEST_CASE_METHOD(HhHelper, "Happy Hare v3 takes no drying humidity target",
                 "[ams][happy_hare][dryer_humidity]") {
    helper.initialize_test_gates(4);
    helper.set_config_defaults_for_test();
    HappyHareTestAccess::dryer_info(helper).supported = true;
    CHECK_FALSE(helper.get_dryer_info(0).supports_humidity_target);
    HappyHareTestAccess::dryer_info(helper).default_humidity_target = 25.0f;
    CHECK_FALSE(helper.get_dryer_info(0).default_humidity_target);

    helper.clear_captured_gcodes();
    const auto refused = helper.start_drying_to_humidity(50.0f, 60, 15.0f, -1, 0);
    CHECK(refused.result == AmsResult::NOT_SUPPORTED);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE_METHOD(HhHelperWithClient, "Happy Hare v4 takes a drying humidity target",
                 "[ams][happy_hare][hh_v4][dryer_humidity]") {
    const bool two_units = GENERATE(false, true);
    CAPTURE(two_units);
    const auto fx = helix::test::load_happy_hare_fixture(
        two_units ? "happy_hare_v4_two_unit.json" : "happy_hare_v4_single_unit.json");
    if (two_units) {
        helper.test_parse_mmu_state(fx["mmu_status"]);
    }
    connect_with_fixture(helper, client, fx);
    HappyHareTestAccess::dryer_info(helper).supported = true;
    CHECK(helper.get_dryer_info(0).supports_humidity_target);
    if (!two_units) {
        REQUIRE(helper.get_dryer_info(0).default_humidity_target);
        CHECK(*helper.get_dryer_info(0).default_humidity_target == 25.0f);
    }

    helper.clear_captured_gcodes();
    CHECK(helper.start_drying_to_humidity(50.0f, 60, 15.0f, -1, two_units ? 1 : 0).success());
    // The target sits before the unit and gate suffix.
    const std::string suffix = two_units ? " UNIT=1 GATES=6,7,8,9" : "";
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 HUMIDITY=15" + suffix});

    if (!two_units) {
        // A duration change restarts the cycle with the same humidity target.
        HappyHareTestAccess::dryer_info(helper).target_temp_c = 50.0f;
        helper.clear_captured_gcodes();
        CHECK(helper.update_drying(-1.0f, 90, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER STOP=1",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=90 HUMIDITY=15"});

        // A plain start after it carries none.
        CHECK(helper.stop_drying(0).success());
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying(50.0f, 60, -1, 0).success());
        CHECK(helper.update_drying(-1.0f, 90, -1, 0).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60", "MMU_HEATER STOP=1",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=90"});
    }
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare v4 sync feedback and fan controls; v3 and absent hardware show none",
                 "[ams][happy_hare][hh_v4][hh_v4_controls]") {
    helper.set_running(true);
    const nlohmann::json both = {{"sync_feedback_enabled", true},
                                 {"fans", {fan_entry("unit0", 0, true, {2})}}};

    SECTION("v3: no rows, and a control is refused unsent") {
        feed_params(helper, {{"mmu", both}});
        CHECK(v4_control_rows(helper).empty());
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.execute_device_action("sync_feedback", std::any(false)).success());
        CHECK_FALSE(helper.execute_device_action("mmu_fan_mode:unit0", std::any(std::string("On")))
                        .success());
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("v4: autotune starts from the config, and a reload forgets what was sent") {
        auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        fx["configfile_settings"]["mmu_unit_parameters unit0"]["autotune_rotation_distance"] = 1;
        const auto autotune = [this] {
            return *std::any_cast<bool>(
                &v4_control_rows(helper)["sync_feedback_autotune"].current_value);
        };
        connect_with_fixture(helper, client, fx);
        feed_params(helper, {{"mmu", both}});
        CHECK(autotune());
        REQUIRE(helper.execute_device_action("sync_feedback_autotune", std::any(false)).success());
        CHECK_FALSE(autotune());
        connect_with_fixture(helper, client, fx);
        CHECK(autotune());
    }
    SECTION("v4 single unit: each control's command, no UNIT=") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        connect_with_fixture(helper, client, fx);
        // The fixture's unit has no buffer and no managed fans.
        feed_params(helper, {{"mmu", fx["mmu_status"]}});
        CHECK(v4_control_rows(helper).empty());

        feed_params(helper, {{"mmu", both}});
        auto rows = v4_control_rows(helper);
        REQUIRE(rows.size() == 6);
        CHECK(*std::any_cast<bool>(&rows["sync_feedback"].current_value));
        CHECK_FALSE(*std::any_cast<bool>(&rows["sync_feedback_autotune"].current_value));
        CHECK(rows["sync_feedback_reset"].enabled);
        CHECK(rows["sync_feedback_adjust_tension"].moves_machine);
        CHECK(*std::any_cast<std::string>(&rows["mmu_fan_mode:unit0"].current_value) == "Auto");

        helper.clear_captured_gcodes();
        CHECK(helper.execute_device_action("sync_feedback", std::any(false)).success());
        CHECK(helper.execute_device_action("sync_feedback_autotune", std::any(true)).success());
        CHECK(helper.execute_device_action("sync_feedback_reset", {}).success());
        CHECK(helper.execute_device_action("sync_feedback_adjust_tension", {}).success());
        CHECK(helper.execute_device_action("mmu_fan_control:unit0", std::any(false)).success());
        CHECK(helper.execute_device_action("mmu_fan_mode:unit0", std::any(std::string("On")))
                  .success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_SYNC_FEEDBACK ENABLE=0", "MMU_SYNC_FEEDBACK AUTOTUNE=1",
                                       "MMU_SYNC_FEEDBACK RESET=1",
                                       "MMU_SYNC_FEEDBACK ADJUST_TENSION=1", "MMU_FAN ENABLE=0",
                                       "MMU_FAN FAN_FORCED=1"});
        // Happy Hare does not report AUTOTUNE, so the row shows what was sent.
        CHECK(
            *std::any_cast<bool>(&v4_control_rows(helper)["sync_feedback_autotune"].current_value));

        // Off: Reset does nothing in Happy Hare, so it is refused here.
        feed_params(helper, {{"mmu", {{"sync_feedback_enabled", false}}}});
        CHECK_FALSE(v4_control_rows(helper)["sync_feedback_reset"].enabled);
        // Null: the selected unit has no buffer, so its rows go.
        feed_params(helper, {{"mmu", {{"sync_feedback_enabled", nullptr}}}});
        CHECK(v4_control_rows(helper).count("sync_feedback") == 0);
        CHECK(v4_control_rows(helper).count("mmu_fan_mode:unit0") == 1);
    }
    SECTION("v4 two units: the command names its unit") {
        auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        connect_with_fixture(helper, client, fx);
        fx["mmu_status"]["sync_feedback_enabled"] = true;
        fx["mmu_status"]["fans"] = {fan_entry("ercf", 0, true, {2}),
                                    fan_entry("bt", 6, false, {0, 1, nullptr, 0})};
        feed_params(helper, {{"mmu", fx["mmu_status"]}});
        auto rows = v4_control_rows(helper);
        // Per-gate fans that disagree have no one mode to show.
        CHECK(std::any_cast<std::string>(&rows["mmu_fan_mode:bt"].current_value)->empty());
        CHECK(rows["mmu_fan_mode:bt"].description == "Box Turtle");
        // Nothing is loaded in this fixture.
        CHECK_FALSE(rows["sync_feedback_adjust_tension"].enabled);

        helper.clear_captured_gcodes();
        CHECK(helper.execute_device_action("sync_feedback", std::any(false)).success());
        CHECK(helper.execute_device_action("mmu_fan_mode:bt", std::any(std::string("Auto")))
                  .success());
        CHECK_FALSE(helper.execute_device_action("sync_feedback_adjust_tension", {}).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_SYNC_FEEDBACK ENABLE=0 UNIT=1",
                                       "MMU_FAN FAN_FORCED=2 UNIT=bt"});
    }
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare 4.2 rotates spools on a shared heater without GATES",
                 "[ams][happy_hare][hh_v4][dry_gates][shared_rotation]") {
    struct Row {
        const char* version;
        bool gear_turns_spool; // a gear may grip without turning it
        bool offered;
    };
    const Row row =
        GENERATE(Row{"4.2.0", true, true}, Row{"4.1.0", true, false}, Row{"4.2.0", false, false});
    CAPTURE(row.version, row.gear_turns_spool);
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
    fx["mmu_machine"]["happy_hare_version"] = row.version;
    fx["configfile_settings"]["mmu_machine"]["happy_hare_version"] = row.version;
    if (row.gear_turns_spool) {
        fx["configfile_settings"]["mmu_unit ercf"]["gear_rotates_spool"] = 1;
    }
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    helper.test_parse_mmu_state({{"drying_state", {{"active", false}}}});
    helper.test_parse_mmu_state(
        {{"espooler", nlohmann::json::array({"", "", "", "", "", "", "", "", "", ""})}});
    CHECK(helper.get_dryer_info(0).supports_rotation == row.offered);

    if (row.gear_turns_spool) {
        CHECK_FALSE(helper.get_dryer_info(0).supports_gate_selection);
        DryingRequest req{.temp_c = 50.0f, .duration_min = 60, .unit = 0};
        req.rotate = true;
        helper.clear_captured_gcodes();
        const AmsError err = helper.start_drying_request(req);
        if (row.offered) {
            REQUIRE(err.success());
            CHECK(helper.captured_gcodes ==
                  std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 ROTATE=1 UNIT=0"});
        } else {
            CHECK(err.result == AmsResult::NOT_SUPPORTED);
            CHECK(helper.captured_gcodes.empty());
        }
    }
}

TEST_CASE_METHOD(HhHelperWithClient, "Happy Hare v4 names the gates a drying request chooses",
                 "[ams][happy_hare][hh_v4][dry_gates]") {
    struct Row {
        const char* name;
        int unit;
        std::vector<int> gates;
        std::optional<float> humidity;
        bool rotate;
        bool espooler;
        AmsResult result;
        const char* sent; // nullptr = nothing
    };
    const Row row =
        GENERATE(Row{"a selection names its gates",
                     1,
                     {8, 7, 8},
                     {},
                     false,
                     true,
                     AmsResult::SUCCESS,
                     "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=7,8"},
                 Row{"humidity and rotation ride along",
                     1,
                     {6, 9},
                     15.0f,
                     true,
                     true,
                     AmsResult::SUCCESS,
                     "MMU_HEATER DRY=1 TEMP=50 TIMER=60 HUMIDITY=15 ROTATE=1 UNIT=1 GATES=6,9"},
                 Row{"rotation with no selection names every gate",
                     1,
                     {},
                     {},
                     true,
                     true,
                     AmsResult::SUCCESS,
                     "MMU_HEATER DRY=1 TEMP=50 TIMER=60 ROTATE=1 UNIT=1 GATES=6,7,8,9"},
                 Row{"no selection is the whole-unit start",
                     1,
                     {},
                     {},
                     false,
                     true,
                     AmsResult::SUCCESS,
                     "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9"},
                 Row{"gates on no unit are dropped",
                     1,
                     {42, 9},
                     {},
                     false,
                     true,
                     AmsResult::SUCCESS,
                     "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=9"},
                 Row{"with none left nothing is sent",
                     1,
                     {42, -1},
                     {},
                     false,
                     true,
                     AmsResult::WRONG_STATE,
                     nullptr},
                 Row{"a shared-heater unit refuses a selection",
                     0,
                     {1},
                     {},
                     false,
                     true,
                     AmsResult::NOT_SUPPORTED,
                     nullptr},
                 Row{"no eSpooler, no rotation",
                     1,
                     {7},
                     {},
                     true,
                     false,
                     AmsResult::NOT_SUPPORTED,
                     nullptr});
    INFO(row.name);
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    HappyHareTestAccess::dryer_info(helper).supported = true;
    if (!row.espooler) {
        helper.test_parse_mmu_state(
            {{"espooler", nlohmann::json::array({"", "", "", "", "", "", "", "", "", ""})}});
        CHECK(helper.get_dryer_info(1).supports_gate_selection);
        CHECK_FALSE(helper.get_dryer_info(1).supports_rotation);
    }

    DryingRequest req{.temp_c = 50.0f,
                      .duration_min = 60,
                      .humidity_pct = row.humidity,
                      .unit = row.unit,
                      .gates = row.gates};
    req.rotate = row.rotate;
    helper.clear_captured_gcodes();
    CHECK(helper.start_drying_request(req).result == row.result);
    CHECK(helper.captured_gcodes ==
          (row.sent ? std::vector<std::string>{row.sent} : std::vector<std::string>{}));
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare v4 keeps a gate selection through retarget, restart and stop",
                 "[ams][happy_hare][hh_v4][dry_gates]") {
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    HappyHareTestAccess::dryer_info(helper).supported = true;
    // Only the per-gate unit offers a selection, and rotation where spools turn.
    CHECK(helper.get_dryer_info(1).supports_gate_selection);
    CHECK(helper.get_dryer_info(1).supports_rotation);
    CHECK_FALSE(helper.get_dryer_info(0).supports_gate_selection);
    CHECK_FALSE(helper.get_dryer_info(0).supports_rotation);

    const auto sends = [this](const std::vector<std::string>& expected) {
        CHECK(helper.captured_gcodes == expected);
        helper.clear_captured_gcodes();
    };
    const auto retarget_sends = [&](const char* gates) {
        CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
        sends({std::string("MMU_HEATER TEMP=55 UNIT=1 GATES=") + gates});
    };
    const auto states = [this](const char* first, const char* second) {
        helper.test_parse_mmu_state(
            {{"drying_state",
              nlohmann::json::array({"", "", "", "", "", "", "", first, second, ""})}});
    };

    // Stopping a selection cancels only those gates.
    helper.clear_captured_gcodes();
    CHECK(helper.stop_drying_gates(1, {8}).success());
    CHECK(helper.stop_drying_gates(1, {}).success());
    CHECK(helper.stop_drying_gates(0, {1}).result == AmsResult::NOT_SUPPORTED);
    sends({"MMU_HEATER STOP=1 UNIT=1 GATES=8", "MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9"});

    DryingRequest req{.temp_c = 50.0f, .duration_min = 60, .unit = 1, .gates = {7, 8}};
    req.rotate = true;
    CHECK(helper.start_drying_request(req).success());
    HappyHareTestAccess::dryer_info(helper).target_temp_c = 50.0f;
    helper.clear_captured_gcodes();
    CHECK(helper.update_drying(55.0f, -1, -1, 1).success());
    CHECK(helper.update_drying(-1.0f, 90, -1, 1).success());
    sends({"MMU_HEATER TEMP=55 UNIT=1 GATES=7,8", "MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9",
           "MMU_HEATER DRY=1 TEMP=50 TIMER=90 ROTATE=1 UNIT=1 GATES=7,8"});

    states("", ""); // a cycle not yet seen live has not ended
    retarget_sends("7,8");
    CHECK(helper.stop_drying_gates(1, {8}).success());
    helper.clear_captured_gcodes();
    retarget_sends("7"); // the stopped gate left the selection

    CHECK(helper.start_drying_request(req).success());
    states("active", "queued");
    states("complete", "cancelled");
    helper.clear_captured_gcodes();
    retarget_sends("6,7,8,9"); // a finished cycle forgets its gates

    CHECK(helper.start_drying_request(req).success());
    CHECK(helper.stop_drying(1).success());
    helper.clear_captured_gcodes();
    retarget_sends("6,7,8,9");
    CHECK(helper.start_drying(50.0f, 60, -1, 1).success());
    sends({"MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9"});
    retarget_sends("6,7,8,9");
}

TEST_CASE_METHOD(HhHelper, "Happy Hare v3 never offers a gate selection",
                 "[ams][happy_hare][dry_gates]") {
    helper.initialize_test_gates(2);
    helper.test_apply_heater_config(
        {{"mmu_machine",
          {{"filament_heaters", "heater_generic Lane_0_heater, heater_generic Lane_1_heater"},
           {"environment_sensors", "temperature_sensor Lane_0, temperature_sensor Lane_1"}}}});
    HappyHareTestAccess::dryer_info(helper).supported = true;

    CHECK_FALSE(helper.get_dryer_info(0).supports_gate_selection);
    helper.clear_captured_gcodes();
    CHECK(helper.start_drying_request({.temp_c = 50.0f, .duration_min = 60, .gates = {1}}).result ==
          AmsResult::NOT_SUPPORTED);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE_METHOD(HhHelperWithClient, "Each slot carries its gate's drying state",
                 "[ams][happy_hare][dry_gates]") {
    using helix::printer::ZoneDryingState;
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    helper.test_parse_mmu_state(fx["mmu_status"]);
    connect_with_fixture(helper, client, fx);
    auto state_events = std::make_shared<int>(0);
    helper.set_event_callback([state_events](const std::string& name, const std::string&) {
        *state_events += name == helix::AmsBackend::EVENT_STATE_CHANGED ? 1 : 0;
    });
    auto state_of = [this](int gate) {
        const auto info = helper.get_system_info();
        const SlotInfo* slot = info.get_slot_global(gate);
        REQUIRE(slot != nullptr);
        return slot->drying_state;
    };

    // A frame carrying only the drying list, shorter than the gate count.
    helper.feed_mmu_status(
        {{"drying_state",
          nlohmann::json::array({"", "", "", "", "", "", "active", "queued", "complete"})}});
    CHECK(*state_events == 1);
    CHECK(state_of(0) == ZoneDryingState::Idle);
    CHECK(state_of(6) == ZoneDryingState::Active);
    CHECK(state_of(7) == ZoneDryingState::Queued);
    CHECK(state_of(8) == ZoneDryingState::Complete);
    CHECK(state_of(9) == ZoneDryingState::Idle);

    helper.feed_mmu_status({{"drying_state", nlohmann::json::array({"", "", "", "", "", "", "", "",
                                                                    "", "cancelled"})}});
    CHECK(state_of(6) == ZoneDryingState::Idle);
    CHECK(state_of(9) == ZoneDryingState::Cancelled);

    HappyHareTestAccess::dryer_info(helper).supported = true;
    const auto zones = helper.get_environment_zones(1);
    REQUIRE_FALSE(zones.empty());
    for (const auto& z : zones) {
        CHECK(z.dryer.supports_gate_selection);
    }
}

TEST_CASE_METHOD(HhHelper, "Happy Hare TTG remap is the routing an unremapped print runs with",
                 "[ams][happy_hare][tool_mapping][routing]") {
    // Gate 1 out of service, gate 3 standing in for it via MMU_TTG_MAP. A print
    // using T1 must seed gate 3, so print start sends no MMU_TTG_MAP undoing it.
    nlohmann::json mmu_data = {{"gate", -1},
                               {"tool", -1},
                               {"filament", "Unloaded"},
                               {"action", "Idle"},
                               {"gate_status", {1, 0, 1, 1}},
                               {"gate_color_rgb", {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00}},
                               {"gate_material", {"PLA", "PLA", "PLA", "PLA"}},
                               {"ttg_map", {0, 3, 2, 1}}};
    helper.test_parse_mmu_state(mmu_data);
    helix::ui::UpdateQueue::instance().drain();

    const auto live = helper.get_tool_mapping();
    REQUIRE(live.size() == 4);
    REQUIRE(live[1] == 3);
    CHECK(helper.firmware_default_routing().head(1) == 3);
    CHECK(helper.firmware_default_routing().head(3) == 1);

    helix::GcodeToolInfo t1{};
    t1.tool_index = 1;
    t1.color_rgb = 0x808080;
    t1.color_known = false;
    const std::vector<helix::GcodeToolInfo> tools{t1};
    auto& ams = helix::AmsState::instance();
    const auto slots = ams.collect_available_slots();
    const auto seed = ams.seed_tool_mappings(tools, slots, false);
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].mapped_slot == live[1]);
    CHECK_FALSE(helix::PreflightValidator::validate(tools, slots, seed,
                                                    ams.collect_firmware_routing(), false, false)
                    .has_block());
}

TEST_CASE("Happy Hare stamps LOADED on the gate the firmware says holds filament",
          "[ams][happy_hare][1199]") {
    constexpr auto kAv = SlotStatus::AVAILABLE;
    constexpr auto kLd = SlotStatus::LOADED;
    constexpr auto kEm = SlotStatus::EMPTY;
    constexpr auto kFb = SlotStatus::FROM_BUFFER;
    struct Row {
        const char* name;
        std::vector<int> gate_status;
        int gate;
        std::vector<const char*> then; // later frames
        std::array<SlotStatus, 4> status;
        int active; // -1 = no gate is actively loaded
    };
    const Row row = GENERATE_COPY(
        Row{"an unloaded from_buffer gate stays so", {1, 1, 2, 1}, 0, {}, {kLd, kAv, kFb, kAv}, 0},
        Row{"a gate-only frame moves the stamp",
            {1, 1, 1, 1},
            0,
            {R"({"gate": 3})"},
            {kAv, kAv, kAv, kLd},
            3},
        Row{"a filament-only unload clears it",
            {1, 1, 1, 1},
            0,
            {R"({"filament": "Unloaded"})"},
            {kAv, kAv, kAv, kAv},
            -1},
        Row{"a later gate_status does not bring the old gate back",
            {1, 1, 1, 1},
            0,
            {R"({"gate": 3})", R"({"gate_status": [1, 0, 1, 1]})"},
            {kAv, kEm, kAv, kLd},
            3},
        Row{"an empty gate is not painted loaded", {0, 1, 1, 1}, 0, {}, {kEm, kAv, kAv, kAv}, 0},
        Row{"bypass is not a gate index", {1, 1, 1, 1}, -2, {}, {kAv, kAv, kAv, kAv}, -1},
        Row{"no gate selected is not one either", {1, 1, 1, 1}, -1, {}, {kAv, kAv, kAv, kAv}, -1},
        Row{"a gate past the end is ignored", {1, 1, 1, 1}, 9, {}, {kAv, kAv, kAv, kAv}, -1});
    INFO(row.name);
    helix::AmsBackendHappyHareTestHelper hh;
    hh.feed_mmu_status(hh_gates(row.gate_status, row.gate, "Loaded"));
    for (const char* frame : row.then) {
        hh.feed_mmu_status(nlohmann::json::parse(frame, nullptr, false));
    }

    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(hh.get_slot_info(i).status == row.status[i]);
        CHECK(hh.slot_is_actively_loaded(i) == (i == row.active));
    }
}

namespace {
std::vector<int> g_insert_offers;
void record_insert_offer(const helix::UiRequest& request) {
    g_insert_offers.push_back(request.slot);
}
} // namespace

TEST_CASE("Happy Hare asks about a spool put in an empty gate it cannot name",
          "[ams][happy_hare][lane_sources]") {
    const helix::UiRequestHandler previous = helix::set_ui_request_handler(
        helix::UiRequestKind::OfferClearAfterUnverifiedInsert, record_insert_offer);
    helix::AmsBackendHappyHareTestHelper hh;
    hh.feed_mmu_status(hh_gates({1, 0, 1, 1}, -1, "Unloaded"));
    helix::ui::UpdateQueue::instance().drain();
    g_insert_offers.clear();
    hh.feed_mmu_status(hh_gates({1, 1, 1, 1}, -1, "Unloaded"));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(g_insert_offers == std::vector<int>{1});
    helix::set_ui_request_handler(helix::UiRequestKind::OfferClearAfterUnverifiedInsert, previous);
}

TEST_CASE("a spool linked on Happy Hare settles on the gate map's echo",
          "[ams][happy_hare][gate_weights][lane_sources]") {
    TuningRig rig;
    rig.connect(happy_hare_fixture_at(GENERATE(std::string("4.1.0"), std::string("4.2.0"))));
    const SlotInfo original = rig.reg->get_slot_info(3);
    // A clear two-color spool with a fractional weight, as Spoolman states one.
    SlotInfo edited = original;
    edited.spoolman_id = 19;
    edited.material = "PETG";
    edited.brand = "Eono";
    edited.spool_name = "PETG Clear";
    edited.color_rgb = 0xF1F1F1;
    edited.translucent = true;
    edited.multi_color_hexes = "F1F1F1,000000";
    edited.color_mode = "gradient";
    edited.remaining_weight_g = 850.483f;
    edited.total_weight_g = 1000.4f;
    REQUIRE(rig.reg->commit_user_edit(3, original, edited).success());
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    REQUIRE(helix::ams::lane_sources(rig.reg->lane_id(3)).pending.has_value());

    rig.reg->feed_mmu_status(
        {{"gate_color_rgb", {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0.945, 0.945, 0.945}}},
         {"gate_color", {"", "", "", "f1f1f100"}},
         {"gate_filament_name", {"", "", "", "PETG Clear"}},
         {"gate_material", {"", "", "", "PETG"}},
         {"gate_vendor", {"", "", "", "Eono"}},
         {"gate_spool_id", {-1, -1, -1, 19}},
         {"gate_remaining_weight", {-1, -1, -1, 850}},
         {"gate_initial_weight", {-1, -1, -1, 1000}}});
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK_FALSE(helix::ams::lane_sources(rig.reg->lane_id(3)).pending.has_value());
}

TEST_CASE("a gate's filament name follows Happy Hare, gate_name over gate_filament_name",
          "[ams][happy_hare][lane_sources]") {
    TuningRig rig;
    rig.connect();
    const auto frame = [](const char* name, const char* material, int spool) {
        return nlohmann::json{{"gate_filament_name", {"PETG", "PETG", "", name}},
                              {"gate_material", {"PETG", "PETG", "", material}},
                              {"gate_spool_id", {22, 20, -1, spool}}};
    };
    rig.reg->feed_mmu_status(frame("ABS Black", "ABS", 9));
    rig.reg->feed_mmu_status(frame("", "", -1));
    helix::ui::UpdateQueue::instance().drain();
    const auto firmware = [&rig]() {
        const auto reading = helix::ams::lane_sources(rig.reg->lane_id(3)).firmware;
        REQUIRE(reading.has_value());
        return *reading;
    };
    CHECK_FALSE(firmware().spool_name.has_value());
    CHECK(rig.reg->get_slot_info(3).color_name.empty());

    const SlotInfo original = rig.reg->get_slot_info(3);
    SlotInfo edited = original;
    edited.spoolman_id = 19;
    edited.material = "PETG";
    edited.spool_name = "PETG Clear";
    REQUIRE(rig.reg->commit_user_edit(3, original, edited).success());
    rig.reg->feed_mmu_status(frame("PETG Clear", "PETG", 19));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(firmware().spool_name == std::optional<std::string>("PETG Clear"));
    CHECK_FALSE(helix::ams::lane_sources(rig.reg->lane_id(3)).pending.has_value());

    const auto feed_name = [&](const nlohmann::json& names) {
        rig.reg->feed_mmu_status(names);
        helix::ui::UpdateQueue::instance().drain();
        return firmware().spool_name;
    };
    const std::optional<std::string> given("Galaxy Green");
    CHECK(feed_name({{"gate_name", {"", "", "", "Galaxy Green"}},
                     {"gate_filament_name", {"", "", "", "PETG"}}}) == given);
    CHECK(feed_name({{"gate_filament_name", {"", "", "", "ABS Black"}}}) == given);
    CHECK(feed_name({{"gate_filament_name", {"", "", "", ""}}}) == given);
}

TEST_CASE("Happy Hare switched off refuses every lane action and offers MMU ENABLE=1",
          "[ams][happy_hare][unit_link][print_guard]") {
    PrintLifecycleFixture fx;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> reg(fx.api.get(),
                                                                      &fx.mock_client);
    AmsBackendHappyHareTestHelper& helper = *reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    CHECK_FALSE(helper.get_system_info().selector_homed);
    helper.test_parse_mmu_state({{"enabled", true}, {"is_homed", true}});
    CHECK(helper.get_system_info().selector_homed == true);
    CHECK(helix::unit_link_refusal(helper).success());
    CHECK_FALSE(helper.as<helix::IUnitLink>()->unit_enable_offered());

    helper.test_parse_mmu_state({{"enabled", false}, {"is_homed", false}});
    CHECK(helper.get_system_info().selector_homed == false);
    const AmsError refusal = helix::unit_link_refusal(helper);
    CHECK_FALSE(refusal.success());
    CHECK_FALSE(refusal.user_msg.empty());
    REQUIRE(helper.as<helix::IUnitLink>()->unit_enable_offered());

    // Enable waits for the machine to be free of a job.
    for (auto job : {helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED}) {
        CAPTURE(static_cast<int>(job));
        helix::test::set_wire_state(fx.state, job);
        helix::ui::UpdateQueue::instance().drain();
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.as<helix::IUnitLink>()->enable_unit().success());
        CHECK(helper.captured_gcodes.empty());
    }
    helix::test::set_wire_state(fx.state, helix::PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain();
    helper.clear_captured_gcodes();
    CHECK(helper.as<helix::IUnitLink>()->enable_unit().success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU ENABLE=1"});

    helper.test_parse_mmu_state({{"action", "Idle"}});
    CHECK_FALSE(helix::unit_link_refusal(helper).success());
    helper.test_parse_mmu_state({{"enabled", true}});
    CHECK(helix::unit_link_refusal(helper).success());
}

TEST_CASE_METHOD(HhHelper, "Happy Hare's next_tool names the gate a change is loading",
                 "[ams][happy_hare][toolchange]") {
    helper.initialize_test_gates(4);
    helper.test_parse_mmu_state({{"ttg_map", {0, 3, 2, 1}}});
    const auto target = [this](const nlohmann::json& frame) {
        helper.test_parse_mmu_state(frame);
        return helper.get_system_info().pending_target_slot;
    };
    CHECK(helper.get_system_info().pending_target_slot == -1);
    CHECK(target({{"next_tool", 1}, {"action", "Loading"}}) == 3);
    CHECK(target({{"filament_pos", 5}}) == 3);
    CHECK(target({{"next_tool", -1}, {"action", "Idle"}}) == -1);
    CHECK(target({{"next_tool", 9}, {"action", "Loading"}}) == -1); // past the gate map
    CHECK(target({{"next_tool", -1}, {"action", "Idle"}}) == -1);

    // A marker a failed change leaves behind marks nothing while the MMU is idle.
    CHECK(target({{"next_tool", 1}, {"action", "Idle"}}) == -1);
    CHECK(helper.get_system_info().pending_target_tool == -1);
    for (const char* step : {"Unloading", "Selecting", "Loading"}) {
        CAPTURE(step);
        CHECK(target({{"action", step}}) == 3);
    }
    CHECK(target({{"next_tool", -1}, {"action", "Idle"}}) == -1);

    // In a print the target stands through the Idle between a change's phases.
    CHECK(target({{"print_state", "printing"}, {"next_tool", 1}, {"action", "Unloading"}}) == 3);
    CHECK(target({{"action", "Idle"}}) == 3);
    CHECK(helper.get_system_info().pending_target_tool == 1);
    CHECK(target({{"print_state", "pause_locked"}}) == 3);
    CHECK(target({{"print_state", "cancelled"}}) == -1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the toolchange line names the tool Happy Hare is changing to, not the gate's "
                 "first tool",
                 "[ams][happy_hare][toolchange]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> reg;
    reg->initialize_test_gates(4);
    // T0 and T2 both print from gate 0.
    reg->test_parse_mmu_state({{"ttg_map", {0, 1, 0, 3}}});
    // Whichever of the two the gate's own mapping names, each change shows its own tool.
    for (const int tool : {0, 2}) {
        CAPTURE(tool);
        reg->test_parse_mmu_state({{"next_tool", tool}, {"action", "Loading"}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == 0);
        CHECK(std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject())) ==
              "T" + std::to_string(tool));
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Happy Hare's bowden progress reaches the path within one segment",
                 "[ams][happy_hare][bowden_travel]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> reg;
    reg->initialize_test_gates(4);
    const auto progress_after = [&](const json& mmu) {
        reg->test_parse_mmu_state(mmu);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        return lv_subject_get_int(ams.get_path_bowden_progress_subject());
    };
    CHECK(progress_after(
              {{"gate", 1}, {"action", "Loading"}, {"filament_pos", 3}, {"bowden_progress", 40}}) ==
          40);
    // Same segment, further along: the path still has to hear of it.
    CHECK(progress_after({{"bowden_progress", 80}}) == 80);
    CHECK(progress_after({{"filament_pos", 5}, {"bowden_progress", -1}}) == -1);
}

TEST_CASE("the path's bowden fill is the share holding filament, loading or unloading",
          "[ams][happy_hare][bowden_travel]") {
    CHECK(helix::ui::ams_detail_bowden_fill(AmsAction::LOADING, 40) == 40);
    // Happy Hare counts an unload down: 75 is three quarters still in the tube.
    CHECK(helix::ui::ams_detail_bowden_fill(AmsAction::UNLOADING, 75) == 75);
    CHECK(helix::ui::ams_detail_bowden_fill(AmsAction::IDLE, 40) == -1);
    CHECK(helix::ui::ams_detail_bowden_fill(AmsAction::LOADING, -1) == -1);
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare bowden travel: the share of the calibrated bowden mid move",
                 "[ams][happy_hare][bowden_travel]") {
    helper.initialize_test_gates(4);
    nlohmann::json fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    fx["save_variables"] = {{"variables", {{"mmu_unit0_bowden_lengths", {550, 560, -1, 540}}}}};
    connect_with_fixture(helper, client, fx);

    struct Frame {
        const char* action;
        int gate;
        int progress;
        int filled_mm;
        int length_mm; // 0 = no reading
    };
    const auto walk = [this](std::initializer_list<Frame> frames) {
        for (const auto& f : frames) {
            CAPTURE(f.action, f.gate, f.progress);
            helper.test_parse_mmu_state({{"gate", f.gate},
                                         {"action", f.action},
                                         {"filament_pos", 3},
                                         {"bowden_progress", f.progress}});
            const auto travel = helper.get_system_info().bowden_travel;
            REQUIRE(travel.has_value() == (f.length_mm != 0));
            if (travel) {
                CHECK(travel->filled_mm == f.filled_mm);
                CHECK(travel->length_mm == f.length_mm);
            }
        }
    };
    walk({{"Loading", 0, 75, 413, 550}, // 550 * 0.75 = 412.5, rounded
          {"Unloading", 1, 25, 140, 560},
          {"Unloading", 1, -1, 0, 0}, // no bowden move
          {"Idle", 1, 25, 0, 0},      // the move ended
          {"Loading", 2, 50, 0, 0}}); // gate never calibrated

    // A recalibration reaches the next move.
    helper.feed_status(
        {{"save_variables", {{"variables", {{"mmu_unit0_bowden_lengths", {600, 560, -1, 540}}}}}}});
    walk({{"Loading", 0, 50, 300, 600}});
}
