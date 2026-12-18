// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/happy_hare_fixture.h"
#include "happy_hare_status_parse.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE("Happy Hare status parse leaves every omitted field unset",
          "[happy_hare][status_parse]") {
    const auto d = happy_hare::parse_mmu_status(json::object());
    CHECK_FALSE(d.core.gate);
    CHECK_FALSE(d.core.tool);
    CHECK_FALSE(d.core.filament_loaded);
    CHECK_FALSE(d.core.reason_for_pause);
    CHECK_FALSE(d.core.action);
    CHECK_FALSE(d.core.filament_pos);
    CHECK_FALSE(d.core.bowden_progress);
    CHECK_FALSE(d.core.has_bypass);
    CHECK_FALSE(d.topology.num_units);
    CHECK_FALSE(d.topology.gate_counts);
    CHECK_FALSE(d.topology.ttg_map);
    CHECK_FALSE(d.identity.gate_status);
    CHECK_FALSE(d.identity.color_rgb);
    CHECK_FALSE(d.telemetry.espooler_active);
    CHECK_FALSE(d.telemetry.encoder);
    CHECK_FALSE(d.telemetry.number_of_toolchanges);
    CHECK_FALSE(d.sensors);
    CHECK_FALSE(d.drying);
    CHECK_FALSE(d.endless_spool_enabled);
}

TEST_CASE("Happy Hare status parse core fields", "[happy_hare][status_parse]") {
    const auto c = happy_hare::parse_core(json{{"gate", -2},
                                               {"tool", 3.5},
                                               {"filament", "Unloaded"},
                                               {"action", "Forming Tip"},
                                               {"filament_pos", 4},
                                               {"bowden_progress", 250},
                                               {"has_bypass", false}});
    CHECK(c.gate == -2);
    CHECK_FALSE(c.tool); // a float is not a tool number
    CHECK(c.filament_loaded == false);
    CHECK(c.action == "Forming Tip");
    CHECK(c.filament_pos == 4);
    CHECK(c.bowden_progress == 100);
    CHECK(c.has_bypass == false);

    CHECK(happy_hare::parse_core(json{{"filament", "Loaded"}}).filament_loaded == true);
    CHECK(happy_hare::parse_core(json{{"bowden_progress", -9}}).bowden_progress == -1);
    CHECK_FALSE(happy_hare::parse_core(json{{"has_bypass", "yes"}}).has_bypass);
}

TEST_CASE("Happy Hare status parse reads pause_hint when the frame carries it",
          "[happy_hare][status_parse]") {
    // v4.2 publishes pause_hint beside reason_for_pause; earlier versions never do.
    const auto c = happy_hare::parse_core(
        json{{"reason_for_pause", "Gate 2 is empty!"}, {"pause_hint", "Load gate 2, then RESUME"}});
    CHECK(c.reason_for_pause == "Gate 2 is empty!");
    CHECK(c.pause_hint == "Load gate 2, then RESUME");
    CHECK(happy_hare::parse_core(json{{"pause_hint", ""}}).pause_hint == "");
    CHECK_FALSE(happy_hare::parse_core(json{{"reason_for_pause", "x"}}).pause_hint);
}

TEST_CASE("Happy Hare status parse topology reads each gate-count spelling",
          "[happy_hare][status_parse]") {
    using happy_hare::parse_topology;

    CHECK(*parse_topology(json{{"num_gates", "6,4"}}).gate_counts == std::vector<int>{6, 4});
    CHECK(*parse_topology(json{{"num_gates", "6,x,0,4"}}).gate_counts == std::vector<int>{6, 4});
    CHECK(*parse_topology(json{{"num_gates", 8}}).gate_counts == std::vector<int>{8});
    CHECK(*parse_topology(json{{"num_gates", json::array({6, 0, 4})}}).gate_counts ==
          std::vector<int>{6, 4});
    CHECK_FALSE(parse_topology(json{{"num_gates", 0}}).gate_counts);
    CHECK_FALSE(parse_topology(json{{"num_gates", "x"}}).gate_counts);

    // unit_gate_counts wins over num_gates when it names any, and keeps a
    // non-positive entry that num_gates would have dropped.
    CHECK(*parse_topology(json{{"num_gates", "6,4"}, {"unit_gate_counts", json::array({2, 0})}})
               .gate_counts == std::vector<int>{2, 0});
    CHECK(*parse_topology(json{{"num_gates", "6,4"}, {"unit_gate_counts", json::array()}})
               .gate_counts == std::vector<int>{6, 4});

    CHECK(parse_topology(json{{"num_units", 0}}).num_units == 1);
    CHECK(parse_topology(json{{"num_units", 3}, {"unit", 2}}).active_unit == 2);

    // An empty ttg_map is a map, not an absent one.
    const auto empty = parse_topology(json{{"ttg_map", json::array()}});
    REQUIRE(empty.ttg_map);
    CHECK(empty.ttg_map->empty());
    CHECK(*parse_topology(json{{"ttg_map", json::array({1, "x", 0})}}).ttg_map ==
          std::vector<int>{1, 0});
}

TEST_CASE("Happy Hare status parse gate arrays keep the frame's length and skip bad entries",
          "[happy_hare][status_parse]") {
    const auto id = happy_hare::parse_gate_identity(json{
        {"gate_status", json::array({1, "x", 2.5, -1})},
        {"gate_color_rgb",
         json::array({0xFF0000, json::array({1.0, 0.5, 0.0}), json::array({1.0, 0.5}), "red"})},
        {"gate_color", json::array({"ff0000", "", "zzz", 5})},
        {"gate_material", json::array({"PLA", 3})},
        {"gate_temperature", json::array({210, 215.7, "hot"})},
        {"gate_spool_id", json::array({12, 0})}});

    REQUIRE(id.gate_status);
    CHECK(id.gate_status->size() == 4);
    CHECK((*id.gate_status)[0] == 1);
    CHECK_FALSE((*id.gate_status)[1]);
    CHECK_FALSE((*id.gate_status)[2]); // a float is not a status
    CHECK((*id.gate_status)[3] == -1);

    REQUIRE(id.color_rgb);
    CHECK((*id.color_rgb)[0] == 0xFF0000u);
    CHECK((*id.color_rgb)[1] == 0xFF8000u); // 0.5 * 255 + 0.5 rounds to 128
    CHECK_FALSE((*id.color_rgb)[2]);
    CHECK_FALSE((*id.color_rgb)[3]);

    REQUIRE(id.color);
    CHECK((*id.color)[0]->kind == ams::ColorReadingKind::Observed);
    CHECK((*id.color)[0]->rgb == 0xFF0000u);
    CHECK((*id.color)[1]->kind == ams::ColorReadingKind::Cleared);
    CHECK((*id.color)[2]->kind == ams::ColorReadingKind::NoReading);
    CHECK_FALSE((*id.color)[3]);

    CHECK((*id.material)[0] == "PLA");
    CHECK_FALSE((*id.material)[1]);
    CHECK((*id.temperature)[1] == 215);
    CHECK_FALSE((*id.temperature)[2]);
    CHECK((*id.spool_id)[1] == 0);
    CHECK_FALSE(id.name);
}

TEST_CASE("Happy Hare status parse reads v4 flowguard reason and tangle_prevention",
          "[happy_hare][status_parse]") {
    const auto t = happy_hare::parse_telemetry(json{
        {"flowguard", json{{"trigger", "CLOG"}, {"reason", "stalled"}}},
        {"tangle_prevention", json{{"enabled", true}, {"boosted", false}, {"threshold", 0.5}}}});
    REQUIRE(t.flowguard);
    CHECK(t.flowguard->reason == "stalled");
    REQUIRE(t.tangle_prevention);
    CHECK(t.tangle_prevention->enabled == true);
    CHECK(t.tangle_prevention->boosted == false);
    CHECK_FALSE(t.tangle_prevention->active);
    CHECK(t.tangle_prevention->threshold == Catch::Approx(0.5f));

    const auto none = happy_hare::parse_telemetry(json{{"tangle_prevention", nullptr}});
    CHECK_FALSE(none.tangle_prevention);
    CHECK(none.v4_marker);
}

TEST_CASE("Happy Hare status parse telemetry reads nested objects field by field",
          "[happy_hare][status_parse]") {
    const auto t = happy_hare::parse_telemetry(
        json{{"espooler_active", "assist"},
             {"sync_drive", true},
             {"clog_detection_enabled", 2},
             {"encoder", json{{"flow_rate", 97}, {"headroom", 12.5}}},
             {"flowguard", json{{"enabled", true}, {"encoder_mode", 1}}},
             {"leds", json{{"unit0", json{{"exit_effect", "gate_status"}}}}},
             {"num_toolchanges", 3},
             {"slicer_tool_map", json{{"total_toolchanges", nullptr}}},
             {"spoolman_support", "pull"},
             {"pending_spool_id", 7}});
    CHECK(t.espooler_active == "assist");
    CHECK(t.sync_drive == true);
    CHECK(t.clog_detection_enabled == 2);
    REQUIRE(t.encoder);
    CHECK(t.encoder->flow_rate == 97);
    CHECK(t.encoder->headroom == Catch::Approx(12.5f));
    CHECK_FALSE(t.encoder->min_headroom);
    REQUIRE(t.flowguard);
    CHECK(t.flowguard->enabled == true);
    CHECK_FALSE(t.flowguard->active);
    CHECK(t.flowguard->encoder_mode == 1);
    CHECK(t.led_exit_effect == "gate_status");
    CHECK(t.current_toolchange == 2);
    // The slicer object without a total says there is none.
    CHECK(t.number_of_toolchanges == 0);
    CHECK(t.spoolman_mode == SpoolmanMode::PULL);
    CHECK(t.pending_spool_id == 7);

    CHECK(happy_hare::parse_telemetry(json{{"num_toolchanges", 0}}).current_toolchange == -1);
    CHECK_FALSE(happy_hare::parse_telemetry(json{{"slicer_tool_map", 3}}).number_of_toolchanges);
}

TEST_CASE("Happy Hare status parse sensors, drying and the endless-spool bit",
          "[happy_hare][status_parse]") {
    const auto d =
        happy_hare::parse_mmu_status(json{{"sensors", json{{"mmu_pre_gate_0", true},
                                                           {"mmu_pre_gate_2", nullptr},
                                                           {"mmu_pre_gate_x", true},
                                                           {"mmu_pre_gate_-1", true},
                                                           {"mmu_gear", true}}},
                                          {"drying_state", json::array({"active", 4, "queued"})},
                                          {"endless_spool", 1}});
    REQUIRE(d.sensors);
    REQUIRE(d.sensors->pre_gate.size() == 2);
    CHECK(d.sensors->pre_gate[0] == std::pair<int, bool>{0, true});
    CHECK(d.sensors->pre_gate[1] == std::pair<int, bool>{2, false});
    CHECK_FALSE(d.sensors->aggregate_pre_gate);

    REQUIRE(d.drying);
    CHECK_FALSE(d.drying->object);
    CHECK(*d.drying->per_gate == std::vector<std::string>{"active", "", "queued"});
    CHECK(d.endless_spool_enabled == true);

    const auto emu =
        happy_hare::parse_mmu_status(json{{"sensors", json{{"mmu_pre_gate", true}}},
                                          {"drying_state", json{{"active", true}, {"fan_pct", 30}}},
                                          {"endless_spool_enabled", nullptr},
                                          {"endless_spool", false}});
    REQUIRE(emu.sensors);
    CHECK(emu.sensors->aggregate_pre_gate == true);
    REQUIRE(emu.drying);
    REQUIRE(emu.drying->object);
    CHECK(emu.drying->object->active == true);
    CHECK(emu.drying->object->fan_pct == 30);
    CHECK_FALSE(emu.drying->object->current_temp_c);
    // The newer key is null, so the older spelling answers.
    CHECK(emu.endless_spool_enabled == false);
}

// Happy Hare v4 layout

TEST_CASE("Happy Hare layout: a v4 install is recognised from mmu_machine",
          "[happy_hare][status_parse][hh_v4]") {
    const json fx = test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    const auto layout =
        happy_hare::read_machine_layout(fx["configfile_settings"], fx["mmu_machine"]);
    CHECK(layout.version == "4.0.0");
    CHECK(layout.v4);
    CHECK(layout.unit_params_section == "mmu_unit_parameters unit0");
    CHECK(layout.toolhead_section == "mmu_toolhead default");

    SECTION("configfile alone still names the version and the first unit") {
        const auto from_config =
            happy_hare::read_machine_layout(fx["configfile_settings"], json::object());
        CHECK(from_config.v4);
        CHECK(from_config.unit_params_section == "mmu_unit_parameters unit0");
    }
    SECTION("unit and toolhead names are lowercased the way configfile keys are") {
        json settings = fx["configfile_settings"];
        settings["mmu_unit unit0"]["toolhead"] = "Main";
        json live = fx["mmu_machine"];
        live["unit_0"]["name"] = "Unit0";
        const auto mixed = happy_hare::read_machine_layout(settings, live);
        CHECK(mixed.unit_params_section == "mmu_unit_parameters unit0");
        CHECK(mixed.toolhead_section == "mmu_toolhead main");
    }
}

TEST_CASE("Happy Hare layout: v3 publishes per-unit fields but no version",
          "[happy_hare][status_parse][hh_v4]") {
    // v3.4 mmu_machine.get_status(): unit_N objects and num_units, no version.
    const json live = {{"unit_0", {{"name", "ERCF"}, {"selector_type", "LinearSelector"}}},
                       {"num_units", 1}};
    const json settings = {{"mmu", {{"happy_hare_version", 3.42}}}};
    const auto layout = happy_hare::read_machine_layout(settings, live);
    CHECK_FALSE(layout.v4);
    CHECK(layout.version == "3.42"); // v3's own [mmu] happy_hare_version
    CHECK(layout.unit_params_section.empty());
}

TEST_CASE("Happy Hare machine units read the vendor where each version keeps it",
          "[happy_hare][status_parse][hh_v4]") {
    const json live = {{"unit_0", {{"vendor", "Tradrack"}, {"num_gates", 8}}}, {"num_units", 1}};
    CHECK(happy_hare::read_machine_units(json::object(), live)[0].vendor == "Tradrack");
    const json v3_settings = {{"mmu_machine", {{"mmu_vendor", "ERCF"}, {"num_gates", 9}}}};
    CHECK(happy_hare::read_machine_units(v3_settings, json::object())[0].vendor == "ERCF");
}

TEST_CASE("Happy Hare: a vendor-Other unit is named by the hardware its config defines",
          "[happy_hare][status_parse][hh_v4]") {
    // Bunny Box runs a QIDI Box under Happy Hare as `mmu_vendor: Other`, with no display_name;
    // its config defines a red and white LED per slot as `[led qidi_slot_<n>]`.
    json settings = {{"mmu_machine", {{"mmu_vendor", "Other"}, {"num_gates", 4}}},
                     {"temperature_sensor box1_env", json::object()}};
    for (int i = 0; i < 4; ++i)
        settings["led qidi_slot_" + std::to_string(i)] = json::object();
    const auto units = happy_hare::read_machine_units(settings, json::object());
    REQUIRE(units.size() == 1);
    CHECK(units[0].vendor == "Other");
    CHECK(units[0].family == "QIDI");
    // Happy Hare runs it as "Other": nothing that drives it changes.
    CHECK_FALSE(units[0].gear_rotates_spool);

    // Without those objects an "Other" unit stays unnamed, and a named vendor is its own.
    settings.erase("led qidi_slot_0");
    settings.erase("led qidi_slot_1");
    settings.erase("led qidi_slot_2");
    settings.erase("led qidi_slot_3");
    CHECK(happy_hare::read_machine_units(settings, json::object())[0].family.empty());
    const json ercf = {{"mmu_machine", {{"mmu_vendor", "ERCF"}}},
                       {"led qidi_slot_0", json::object()}};
    CHECK(happy_hare::read_machine_units(ercf, json::object())[0].family.empty());
}

TEST_CASE("Happy Hare layout: each tunable is read from its v4 section",
          "[happy_hare][status_parse][hh_v4]") {
    const json fx = test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    const json& settings = fx["configfile_settings"];
    const auto layout = happy_hare::read_machine_layout(settings, fx["mmu_machine"]);
    const auto number = [&](const char* key) {
        return happy_hare::read_config_number(happy_hare::find_config_param(settings, layout, key));
    };

    const json* macro = happy_hare::find_config_param(settings, layout, "form_tip_macro");
    REQUIRE(macro);
    CHECK(*macro == "_MMU_CUT_TIP_NOSKEW");
    CHECK(number("extruder_load_speed") == 12.0f);
    CHECK(number("extruder_unload_speed") == 12.0f);
    CHECK(number("gear_from_spool_speed") == 80.0f);
    CHECK(number("gear_from_buffer_speed") == 150.0f);
    CHECK(number("gear_unload_speed") == 120.0f);
    CHECK(number("sync_to_extruder") == 1.0f);
    CHECK(number("heater_max_temp") == 65.0f);
    CHECK(number("heater_default_dry_humidity") == 25.0f);
    CHECK(number("toolhead_extruder_to_nozzle") == 87.0f);
    CHECK(number("toolhead_sensor_to_nozzle") == 1.0f);
    CHECK(number("toolhead_entry_to_extruder") == 6.0f);
    CHECK(number("toolhead_ooze_reduction") == 0.0f);
    // A VirtualSelector has no selector speed. The clog mode is the encoder mode.
    CHECK_FALSE(number("selector_move_speed"));
    CHECK(number("clog_detection") == 2.0f);
}

TEST_CASE("Happy Hare layout: v3 reads every tunable from [mmu]",
          "[happy_hare][status_parse][hh_v4]") {
    const json settings = {{"mmu",
                            {{"form_tip_macro", "_MMU_FORM_TIP"},
                             {"gear_from_spool_speed", "60"},
                             {"toolhead_ooze_reduction", 2.5},
                             {"enable_clog_detection", 2},
                             {"heater_default_dry_humidity", 30},
                             {"default_extruder_temp", 205}}},
                           {"mmu_parameters", {{"gear_from_spool_speed", 99}}}};
    const auto layout = happy_hare::read_machine_layout(settings, json::object());
    REQUIRE_FALSE(layout.v4);
    CHECK(*happy_hare::find_config_param(settings, layout, "form_tip_macro") == "_MMU_FORM_TIP");
    CHECK(happy_hare::read_config_number(
              happy_hare::find_config_param(settings, layout, "gear_from_spool_speed")) == 60.0f);
    CHECK(happy_hare::read_config_number(
              happy_hare::find_config_param(settings, layout, "toolhead_ooze_reduction")) == 2.5f);
    CHECK(happy_hare::read_config_number(
              happy_hare::find_config_param(settings, layout, "clog_detection")) == 2.0f);
    CHECK(happy_hare::read_config_number(
              happy_hare::find_config_param(settings, layout, "default_extruder_temp")) == 205.0f);
    // v3 takes no HUMIDITY=, so a stray key of that name is not read.
    CHECK_FALSE(happy_hare::find_config_param(settings, layout, "heater_default_dry_humidity"));
}

#if HELIX_HAS_TOOL_MAP_EDITOR
TEST_CASE("Happy Hare layout: each version's configured tool map and groups",
          "[happy_hare][status_parse][tool_map]") {
    const auto ints = [](const json& settings, const happy_hare::MachineLayout& layout,
                         const char* key) {
        return happy_hare::read_config_int_list(
            happy_hare::find_config_param(settings, layout, key));
    };
    const std::vector<int> map{3, 2, 1, 0};
    const std::vector<int> groups{0, 0, 2, 2};

    SECTION("v3 names them tool_to_gate_map and endless_spool_groups in [mmu]") {
        const json settings = {
            {"mmu", {{"tool_to_gate_map", "3,2,1,0"}, {"endless_spool_groups", "0,0,2,2"}}}};
        for (const double v : {3.01, 3.42}) {
            CAPTURE(v);
            auto layout = happy_hare::read_machine_layout(settings, json::object());
            REQUIRE_FALSE(layout.v4);
            layout.version_number = v;
            CHECK(ints(settings, layout, "default_ttg_map") == map);
            CHECK(ints(settings, layout, "default_endless_spool_groups") == groups);
        }
    }
    SECTION("v4 names them default_ttg_map and default_endless_spool_groups") {
        const json fx = test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        json settings = fx["configfile_settings"];
        const auto layout = happy_hare::read_machine_layout(settings, fx["mmu_machine"]);
        REQUIRE(layout.v4);
        settings["mmu_parameters"]["default_ttg_map"] = "3,2,1,0";
        settings["mmu_parameters"]["default_endless_spool_groups"] = "0,0,2,2";
        CHECK(ints(settings, layout, "default_ttg_map") == map);
        CHECK(ints(settings, layout, "default_endless_spool_groups") == groups);
    }
}
#endif // HELIX_HAS_TOOL_MAP_EDITOR

TEST_CASE("Happy Hare layout: each version's parameter names",
          "[happy_hare][status_parse][hh_v4]") {
    using happy_hare::param_name;
    auto layout = [](double version) {
        happy_hare::MachineLayout l;
        l.version_number = version;
        l.v4 = version >= 4;
        return l;
    };

    SECTION("v2.7.3 to v3.4.1: encoder clog detection, no gear unload speed before 3.10") {
        for (const double v : {2.73, 3.01, 3.40}) {
            CAPTURE(v);
            CHECK(param_name("clog_detection", layout(v)) == "enable_clog_detection");
            CHECK(param_name("detection_length", layout(v)) == "mmu_calibration_clog_length");
            CHECK(param_name("gear_from_spool_speed", layout(v)) == "gear_from_spool_speed");
        }
        CHECK(param_name("gear_unload_speed", layout(3.01)).empty());
        CHECK(param_name("gear_unload_speed", layout(3.10)) == "gear_unload_speed");
    }
    SECTION("v3.4.2: FlowGuard encoder mode") {
        CHECK(param_name("clog_detection", layout(3.42)) == "flowguard_encoder_mode");
        CHECK(param_name("detection_length", layout(3.42)) == "flowguard_encoder_max_motion");
        CHECK(param_name("gear_from_buffer_speed", layout(3.42)) == "gear_from_buffer_speed");
    }
    SECTION("v4") {
        CHECK(param_name("gear_from_spool_speed", layout(4.0)) == "gear_load_speed");
        CHECK(param_name("gear_from_buffer_speed", layout(4.0)) ==
              "gear_from_filament_buffer_speed");
        CHECK(param_name("gear_unload_speed", layout(4.0)) == "gear_unload_speed");
        CHECK(param_name("clog_detection", layout(4.0)) == "flowguard_encoder_mode");
        CHECK(param_name("detection_length", layout(4.0)) == "flowguard_encoder_max_motion");
    }
    SECTION("an unknown version is refused nothing") {
        CHECK(param_name("gear_unload_speed", layout(0)) == "gear_unload_speed");
        CHECK(param_name("clog_detection", layout(0)) == "enable_clog_detection");
    }
}

TEST_CASE("Happy Hare layout: the version number comes from either source",
          "[happy_hare][status_parse][hh_v4]") {
    CHECK(happy_hare::read_machine_layout({{"mmu", {{"happy_hare_version", 3.42}}}}, json::object())
              .version_number == 3.42);
    CHECK(happy_hare::read_machine_layout(json::object(), {{"happy_hare_version", "4.0.0"}})
              .version_number == 4.0);
}

TEST_CASE("Happy Hare entry sensor objects are read from sibling keys",
          "[happy_hare][status_parse][hh_v4]") {
    const json params = {
        {"mmu", {{"gate", 1}}},
        {"filament_switch_sensor mmu_entry_6", {{"filament_detected", true}, {"enabled", true}}},
        {"filament_switch_sensor mmu_entry_7", {{"enabled", false}}},
        {"filament_switch_sensor mmu_entry_8", {{"filament_detected", nullptr}}},
        {"filament_switch_sensor mmu_entry_x", {{"filament_detected", true}}},
        {"filament_switch_sensor mmu_entry_9", nullptr},
        {"filament_switch_sensor runout", {{"filament_detected", true}}}};
    const auto r = happy_hare::parse_entry_sensor_objects(params);
    REQUIRE(r.size() == 2);
    CHECK(r[0].gate == 6);
    CHECK(r[0].detected == true);
    CHECK(r[0].enabled == true);
    CHECK(r[1].gate == 7);
    CHECK_FALSE(r[1].detected);
    CHECK(r[1].enabled == false);
    CHECK(happy_hare::parse_entry_sensor_objects(json::array()).empty());
}

TEST_CASE("Happy Hare sensors dict reads both per-gate spellings",
          "[happy_hare][status_parse][hh_v4]") {
    const auto d = happy_hare::parse_mmu_status(
        json{{"sensors", {{"mmu_pre_gate_0", true}, {"mmu_entry_2", true}, {"mmu_entry", false}}}});
    REQUIRE(d.sensors);
    REQUIRE(d.sensors->pre_gate.size() == 2);
    CHECK_FALSE(d.sensors->aggregate_pre_gate);
}

TEST_CASE("Happy Hare v4 null telemetry reads as no data", "[happy_hare][status_parse][hh_v4]") {
    const json fx = test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    const auto d = happy_hare::parse_mmu_status(fx["mmu_status"]);
    CHECK_FALSE(d.telemetry.sync_feedback_state);
    CHECK_FALSE(d.telemetry.sync_feedback_bias);
    CHECK_FALSE(d.telemetry.sync_feedback_bias_raw);
    CHECK_FALSE(d.telemetry.sync_feedback_flow_rate);
    CHECK_FALSE(d.telemetry.encoder);
    CHECK_FALSE(d.telemetry.flowguard);
    CHECK(d.telemetry.clog_detection_enabled == std::nullopt); // false is not an integer
    CHECK(d.core.has_bypass == true);
    REQUIRE(d.telemetry.espooler);
    CHECK(d.telemetry.espooler->size() == 4);

    // Nulls inside the objects and lists v4 sends once a unit has them.
    const auto inner = happy_hare::parse_telemetry(json{
        {"encoder", {{"flow_rate", nullptr}, {"headroom", 12.5}, {"detection_length", nullptr}}},
        {"flowguard",
         {{"enabled", nullptr},
          {"active", true},
          {"trigger", nullptr},
          {"level", nullptr},
          {"encoder_mode", nullptr}}},
        {"espooler", json::array({"assist", nullptr, 3, "rewind"})},
        {"espooler_active", nullptr}});
    REQUIRE(inner.encoder);
    CHECK_FALSE(inner.encoder->flow_rate);
    CHECK(inner.encoder->headroom == 12.5f);
    CHECK_FALSE(inner.encoder->detection_length);
    REQUIRE(inner.flowguard);
    CHECK_FALSE(inner.flowguard->enabled);
    CHECK(inner.flowguard->active == true);
    CHECK_FALSE(inner.flowguard->trigger);
    CHECK_FALSE(inner.flowguard->level);
    CHECK_FALSE(inner.flowguard->encoder_mode);
    CHECK(*inner.espooler == std::vector<std::string>{"assist", "", "", "rewind"});
    CHECK_FALSE(inner.espooler_active);
    CHECK_FALSE(happy_hare::parse_telemetry(json{{"espooler", nullptr}}).espooler);
}

TEST_CASE("Happy Hare units: one entry per mmu_machine unit, configfile as a fallback",
          "[happy_hare][status_parse][hh_multi_unit]") {
    const json fx = test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    const auto units = happy_hare::read_machine_units(fx["configfile_settings"], fx["mmu_machine"]);
    REQUIRE(units.size() == 2);
    CHECK(units[0].selector_type == "LinearServoSelector");
    CHECK(units[0].first_gate == 0);
    CHECK(units[0].num_gates == 6);
    CHECK(units[1].display_name == "Box Turtle");
    CHECK(units[1].first_gate == 6);
    CHECK(units[1].filament_heaters.size() == 4);

    const json v3_settings = {
        {"mmu_machine", {{"selector_type", "VirtualSelector"}, {"filament_heaters", "a, b ,c"}}}};
    const auto v3 = happy_hare::read_machine_units(v3_settings, json::object());
    REQUIRE(v3.size() == 1);
    CHECK(v3[0].selector_type == "VirtualSelector");
    CHECK(v3[0].filament_heaters == std::vector<std::string>{"a", "b", "c"});
    CHECK(v3[0].first_gate == -1);
}

TEST_CASE("Happy Hare units: heaters collapse to one name only when every unit shares it",
          "[happy_hare][status_parse][hh_multi_unit]") {
    using happy_hare::collect_unit_objects;
    using happy_hare::MachineUnit;
    using happy_hare::UnitObjectKind;
    MachineUnit a;
    a.num_gates = 2;
    a.filament_heater = "h";
    MachineUnit b = a;
    b.num_gates = 3;

    auto same = collect_unit_objects({a, b}, UnitObjectKind::Heater);
    CHECK(same.shared == "h");
    CHECK(same.per_gate.empty());

    b.filament_heater = "g";
    auto differ = collect_unit_objects({a, b}, UnitObjectKind::Heater);
    CHECK(differ.shared.empty());
    CHECK(differ.per_gate == std::vector<std::string>{"h", "h", "g", "g", "g"});

    b.filament_heater.clear();
    b.environment_sensors = {"s0", "s1", "s2"};
    auto none = collect_unit_objects({a, b}, UnitObjectKind::EnvironmentSensor);
    CHECK(none.per_gate == std::vector<std::string>{"", "", "s0", "s1", "s2"});
    a.filament_heater.clear();
    CHECK(collect_unit_objects({a, b}, UnitObjectKind::Heater).per_gate.empty());
}

TEST_CASE("Happy Hare v4 status parse reads gate_vendor", "[happy_hare][status_parse][hh_v4]") {
    const json mmu = {{"gate_vendor", json::array({"QIDI", 3, ""})}};
    const auto d = happy_hare::parse_mmu_status(mmu);
    REQUIRE(d.identity.vendor);
    CHECK((*d.identity.vendor)[0] == "QIDI");
    CHECK_FALSE((*d.identity.vendor)[1]);
    CHECK((*d.identity.vendor)[2] == "");

    const auto none = happy_hare::parse_mmu_status(json::object());
    CHECK_FALSE(none.identity.vendor);
}

TEST_CASE("path_segment_from_happy_hare_pos maps every filament_pos and rejects the rest",
          "[ams][happy_hare][v4][edge]") {
    // Each value's segment is the furthest sensor Happy Hare's own meaning says the
    // filament has reached (mmu_constants.py FILAMENT_POS_*).
    const std::pair<int, PathSegment> rows[] = {
        {-100, PathSegment::NONE},  // not a Happy Hare value
        {-1, PathSegment::NONE},    // unknown
        {0, PathSegment::SPOOL},    // unloaded, parked in its gate
        {1, PathSegment::OUTPUT},   // homed at the gate / MMU exit sensor
        {2, PathSegment::OUTPUT},   // start of bowden
        {3, PathSegment::OUTPUT},   // in bowden
        {4, PathSegment::OUTPUT},   // end of bowden
        {5, PathSegment::TOOLHEAD}, // homed at the extruder entry sensor
        {6, PathSegment::TOOLHEAD}, // at the extruder gears
        {7, PathSegment::TOOLHEAD}, // past the extruder gears
        {8, PathSegment::TOOLHEAD}, // homed at the toolhead sensor
        {9, PathSegment::TOOLHEAD}, // in the extruder past the toolhead sensor
        {10, PathSegment::NOZZLE},  // loaded, homed to the nozzle
        {11, PathSegment::NONE},    {255, PathSegment::NONE},
    };
    for (const auto& [pos, segment] : rows) {
        INFO("filament_pos " << pos);
        CHECK(path_segment_from_happy_hare_pos(pos) == segment);
    }
}

TEST_CASE("ams_action_from_string maps every Happy Hare action, unknown to IDLE",
          "[ams][happy_hare][v4][edge]") {
    const std::pair<const char*, AmsAction> rows[] = {
        {"Idle", AmsAction::IDLE},
        {"Loading", AmsAction::LOADING},
        {"Loading Ext", AmsAction::LOADING},
        {"Unloading", AmsAction::UNLOADING},
        {"Exiting Ext", AmsAction::UNLOADING},
        {"Selecting", AmsAction::SELECTING},
        {"Homing", AmsAction::RESETTING},
        {"Resetting", AmsAction::RESETTING},
        {"Cutting", AmsAction::CUTTING},
        {"Cutting Tip", AmsAction::CUTTING},
        {"Cutting Filament", AmsAction::CUTTING},
        {"Forming Tip", AmsAction::FORMING_TIP},
        {"Heating", AmsAction::HEATING},
        {"Checking", AmsAction::CHECKING},
        {"Purging", AmsAction::PURGING},
        {"Preload", AmsAction::PRELOADING},
        {"Paused (user)", AmsAction::PAUSED},
        {"Error: filament jam", AmsAction::ERROR},
        {"SomeNewV5Action", AmsAction::IDLE},
        {"", AmsAction::IDLE},
    };
    for (const auto& [text, action] : rows) {
        INFO("action \"" << text << "\"");
        CHECK(ams_action_from_string(text) == action);
    }
}

TEST_CASE("every action word Happy Hare publishes is one HelixScreen knows by name",
          "[ams][happy_hare][edge]") {
    // mmu_controller.py _get_action_string(), development (4.3): a word read only by the
    // fuzzy fallback reaches the status line untranslated.
    for (const char* word : {"Idle", "Loading", "Unloading", "Loading Ext", "Exiting Ext",
                             "Forming Tip", "Cutting Tip", "Heating", "Checking", "Homing",
                             "Selecting", "Cutting Filament", "Purging", "Preload"}) {
        INFO("action \"" << word << "\"");
        bool recognized = false;
        (void)ams_action_from_string(word, &recognized);
        CHECK(recognized);
    }
}

// MMU_HEATER's console report: the only place released Happy Hare states a cycle's time
// and settings. Each string below is Happy Hare's own wording, framed the way Klipper's
// respond_info sends it (one string, every line behind "// "):
//   4.x report:
//   https://github.com/moggieuk/Happy-Hare/blob/8ca59877131cca1ff9be1c3d36676241ff629784/extras/mmu/commands/mmu_heater.py#L230-L321
//   4.x end lines:
//   https://github.com/moggieuk/Happy-Hare/blob/8ca59877131cca1ff9be1c3d36676241ff629784/extras/mmu/unit/mmu_environment_manager.py#L255-L285
//     and #L572-L604, #L864
//   3.x report and end lines:
//   https://github.com/moggieuk/Happy-Hare/blob/883a01198a3ff3bff8fbacfdcdc638e4621a6061/extras/mmu/mmu_environment_manager.py#L307-L330
//     and #L469-L557, #L689-L715, #L865
//   _format_minutes:
//   https://github.com/moggieuk/Happy-Hare/blob/8ca59877131cca1ff9be1c3d36676241ff629784/extras/mmu/commands/mmu_heater.py#L84-L93

namespace {
std::optional<happy_hare::DryingReport> status_report(const std::string& cycle_line) {
    return happy_hare::parse_drying_report("// MMU is in filament drying cycle:\n// " + cycle_line);
}
} // namespace

TEST_CASE("Happy Hare drying report reads a shared heater's cycle",
          "[happy_hare][status_parse][drying_report]") {
    // A start from the console, as a 4.x printer printed it.
    const auto r =
        happy_hare::parse_drying_report("// MMU filament drying cycle started:\n"
                                        "// Drying filaments in gates: 0,1,2,3\n"
                                        "// Cycle time: 5 hours (remaining: 4 hours 59 minutes)\n"
                                        "// Target humidity: 15.0% (current: 17.0%)\n"
                                        "// Drying temp: 35.0\xC2\xB0"
                                        "C (current: 28.5\xC2\xB0"
                                        "C)\n"
                                        "// Venting not operational (heater_vent_interval is 0)");
    REQUIRE(r);
    CHECK(r->gates == std::vector<int>{0, 1, 2, 3});
    CHECK(r->time_min == 300);
    CHECK(r->remaining_min == 299);
    CHECK(r->humidity_target == 15.0f);
    CHECK(r->temp_c == 35.0f);
}

TEST_CASE("Happy Hare drying report reads every duration _format_minutes prints",
          "[happy_hare][status_parse][drying_report]") {
    CHECK(status_report("Cycle time: 1 hour (remaining: 1 minute)")->time_min == 60);
    CHECK(status_report("Cycle time: 1 hour (remaining: 1 minute)")->remaining_min == 1);
    CHECK(status_report("Cycle time: 45 minutes (remaining: <1 minute)")->remaining_min == 0);
    CHECK(status_report("Cycle time: 2 hours 30 minutes (remaining: 2 hours)")->time_min == 150);
    CHECK(status_report("Cycle time: 2 hours 30 minutes (remaining: 2 hours)")->remaining_min ==
          120);
}

TEST_CASE("Happy Hare drying report reads per-gate heaters in both versions' wording",
          "[happy_hare][status_parse][drying_report]") {
    // 3.x spells the humidity target "Humidty".
    const char* humidity = GENERATE("Humidity", "Humidty");
    const auto r = happy_hare::parse_drying_report(
        std::string("// MMU filament drying cycle started:\n"
                    "// Drying filaments in gates: 0,2,3\n"
                    "// Per-gate dryer mode (max concurrent heaters: 2). ") +
        humidity +
        " target 20.0%\n"
        "// Gate 0: Drying PLA 41.0\xC2\xB0"
        "C (target 50.0\xC2\xB0"
        "C), humidity 30.0%, 1 hour 10 minutes remaining\n"
        "// Gate 2: Drying PETG 52.0\xC2\xB0"
        "C (target 65.0\xC2\xB0"
        "C), 3 hours remaining\n"
        "// Gate 3: (complete, final humidity: 12.0%)");
    REQUIRE(r);
    CHECK(r->gates == std::vector<int>{0, 2, 3});
    CHECK(r->humidity_target == 20.0f);
    // The cycle runs until its last gate is done, at the hottest gate's target.
    CHECK(r->remaining_min == 180);
    CHECK(r->temp_c == 65.0f);
    CHECK_FALSE(r->time_min);
}

TEST_CASE("Happy Hare drying report leaves unknown what it cannot read exactly",
          "[happy_hare][status_parse][drying_report]") {
    SECTION("a duration in other words") {
        CHECK_FALSE(status_report("Cycle time: 2 days (remaining: 1 day)")->remaining_min);
        CHECK_FALSE(status_report("Cycle time: 5 hours (remaining: 4.5 hours)")->remaining_min);
        CHECK_FALSE(
            status_report("Cycle time: 5 hours (remaining: 30 minutes 4 hours)")->remaining_min);
        CHECK_FALSE(status_report("Cycle time: 5 hours")->remaining_min);
        CHECK_FALSE(status_report("Cycle time: 5 hours")->time_min);
        // _format_minutes never prints 60 minutes or more beside the hours.
        CHECK_FALSE(status_report("Cycle time: 5 hours (remaining: 75 minutes)")->remaining_min);
        // A count no cycle runs for is not read, nor allowed to overflow.
        CHECK_FALSE(status_report("Cycle time: 99999999999 hours (remaining: 1 hour)")->time_min);
        CHECK_FALSE(status_report("Cycle time: 100000 hours (remaining: 1 hour)")->time_min);
    }
    SECTION("a temperature or humidity in another unit") {
        CHECK_FALSE(status_report("Drying temp: 95.0F (current: 80.0F)")->temp_c);
        CHECK_FALSE(status_report("Target humidity: 15.0 RH")->humidity_target);
    }
    SECTION("no environment sensor: no humidity target") {
        CHECK_FALSE(
            status_report("Environment sensor not available / misconfigured")->humidity_target);
    }
    SECTION("a per-gate cycle with a queued gate has no known end") {
        const auto r =
            happy_hare::parse_drying_report("// MMU filament drying cycle started:\n"
                                            "// Gate 0: Drying PLA 41.0\xC2\xB0"
                                            "C (target 50.0\xC2\xB0"
                                            "C), 1 hour remaining\n"
                                            "// Gate 1: (queued waiting for heater slot, "
                                            "target 65.0\xC2\xB0"
                                            "C)");
        REQUIRE(r);
        CHECK_FALSE(r->remaining_min);
        CHECK(r->temp_c == 65.0f);
    }
    SECTION("a drying gate whose time left is not printed") {
        const auto r = happy_hare::parse_drying_report("// MMU is in filament drying cycle:\n"
                                                       "// Gate 0: , 2 hours remaining\n"
                                                       "// Gate 1: , humidity 30.0%");
        REQUIRE(r);
        CHECK_FALSE(r->remaining_min);
        CHECK_FALSE(r->temp_c);
    }
}

TEST_CASE("Happy Hare drying report ignores every other console line",
          "[happy_hare][status_parse][drying_report]") {
    CHECK_FALSE(happy_hare::parse_drying_report("// Not in drying cycle and heater is off"));
    // A report's lines without its opening line are not taken as one.
    CHECK_FALSE(happy_hare::parse_drying_report("// Cycle time: 5 hours (remaining: 1 hour)"));
    CHECK_FALSE(happy_hare::parse_drying_report("// Drying cycle terminated because humidity "
                                                "goal 25.0% reached"));
}

TEST_CASE("Happy Hare drying end lines end the whole cycle, a per-gate cancel does not",
          "[happy_hare][status_parse][drying_report]") {
    for (const char* line : {"// Drying cycle terminated because humidity goal 25.0% reached",
                             "// Cancelled drying cycle", "// Filament drying stopped",
                             "// Drying cycle complete. Final humidity: 12.0%",
                             "// Drying cycle complete. Final humidity: unknown",
                             "// Drying cycle complete (all gates)",
                             "// Drying cycle stopped (all selected gates cancelled)"}) {
        CAPTURE(line);
        CHECK(happy_hare::parse_drying_cycle_ended(line));
    }
    CHECK_FALSE(happy_hare::parse_drying_cycle_ended("// Cancelled drying for gates: 0,2"));
    CHECK_FALSE(happy_hare::parse_drying_cycle_ended("// MMU filament drying cycle started:"));
    CHECK_FALSE(happy_hare::parse_drying_cycle_ended("// Heater turned off"));
}

TEST_CASE("Happy Hare status parse reads MMU ENABLE and the selector's homing",
          "[happy_hare][status_parse]") {
    const auto off = happy_hare::parse_core(json{{"enabled", false}, {"is_homed", false}});
    CHECK(off.enabled == false);
    CHECK(off.is_homed == false);
    const auto on = happy_hare::parse_core(json{{"enabled", true}, {"is_homed", true}});
    CHECK(on.enabled == true);
    CHECK(on.is_homed == true);
    CHECK_FALSE(happy_hare::parse_core(json::object()).enabled);
    CHECK_FALSE(happy_hare::parse_core(json::object()).is_homed);
}

TEST_CASE("Happy Hare status parse reads the tool a change is loading",
          "[happy_hare][status_parse]") {
    CHECK(happy_hare::parse_core(json{{"next_tool", 3}}).next_tool == 3);
    CHECK(happy_hare::parse_core(json{{"next_tool", -1}}).next_tool == -1);
    CHECK_FALSE(happy_hare::parse_core(json::object()).next_tool);
}

TEST_CASE("Happy Hare status parse reads whether a print holds the MMU",
          "[happy_hare][status_parse]") {
    for (const char* state : {"started", "printing", "pause_locked", "paused"}) {
        CAPTURE(state);
        CHECK(happy_hare::parse_core(json{{"print_state", state}}).in_print == true);
    }
    for (const char* state : {"ready", "standby", "idle", "complete", "cancelled", "error"}) {
        CAPTURE(state);
        CHECK(happy_hare::parse_core(json{{"print_state", state}}).in_print == false);
    }
    CHECK_FALSE(happy_hare::parse_core(json::object()).in_print);
}

TEST_CASE("Happy Hare bowden lengths: v4 per unit by global gate, v3 as one list",
          "[happy_hare][status_parse][hh_multi_unit]") {
    const json fx = test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    const auto units = happy_hare::read_machine_units(fx["configfile_settings"], fx["mmu_machine"]);
    REQUIRE(units.size() == 2);

    // Happy Hare 4 keeps one list per unit, indexed by the unit's own gates; a gate
    // never calibrated holds -1.
    const json v4 = {{"mmu_ercf_bowden_lengths", {610.5, 612, 611, -1, 609, 608}},
                     {"mmu_bt_bowden_lengths", {450, 451.5, 452, 453}}};
    const auto lengths = happy_hare::read_bowden_lengths(v4, units);
    REQUIRE(lengths.size() == 10);
    CHECK(lengths[0] == Catch::Approx(610.5f));
    CHECK(lengths[3] == Catch::Approx(-1.0f));
    CHECK(lengths[5] == Catch::Approx(608.0f));
    CHECK(lengths[6] == Catch::Approx(450.0f));
    CHECK(lengths[7] == Catch::Approx(451.5f));
    CHECK(lengths[9] == Catch::Approx(453.0f));

    // One unit calibrated: the other's gates read uncalibrated.
    const auto partial = happy_hare::read_bowden_lengths(
        json{{"mmu_bt_bowden_lengths", {450, 451, 452, 453}}}, units);
    REQUIRE(partial.size() == 10);
    CHECK(partial[0] == Catch::Approx(-1.0f));
    CHECK(partial[8] == Catch::Approx(452.0f));

    // Happy Hare 3: one list for the whole MMU.
    const json v3_settings = {{"mmu_machine", {{"selector_type", "LinearSelector"}}}};
    const auto v3_units = happy_hare::read_machine_units(v3_settings, json::object());
    const auto v3 = happy_hare::read_bowden_lengths(
        json{{"mmu_calibration_bowden_lengths", {700, 701, 702}}}, v3_units);
    CHECK(v3 == std::vector<float>{700.0f, 701.0f, 702.0f});

    CHECK(happy_hare::read_bowden_lengths(json::object(), units).empty());

    // Klipper's save_variables lowercases every key; the unit keeps its name as published.
    auto upper = units;
    upper[0].name = "ERCF";
    const auto from_upper = happy_hare::read_bowden_lengths(v4, upper);
    REQUIRE(from_upper.size() == 10);
    CHECK(from_upper[0] == Catch::Approx(610.5f));
    CHECK(upper[0].name == "ERCF");
}
