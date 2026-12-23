// tests/unit/test_ams_backend_snapmaker_prefs.cpp
// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/scoped_config_write_counter.h"
#include "ams_backend_snapmaker.h"
#include "ams_types.h"
#include "config.h"
#include "core/update_queue.h"
#include "lane_source_store.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {
/// An unwrapped status object carrying only print_task_config — the shape the
/// initial query response sends and handle_status() takes.
nlohmann::json frame(const nlohmann::json& ptc_fields) {
    nlohmann::json params = nlohmann::json::object();
    params["print_task_config"] = ptc_fields;
    return params;
}
const nlohmann::json kOrange = {{"nums", 1}, {"alpha", 255}, {"mode", 0}, {"colors", {"FF8000"}}};
const nlohmann::json kWhite = {{"nums", 1}, {"alpha", 255}, {"mode", 0}, {"colors", {"FFFFFF"}}};

/// A print running on head 0 (Generic ASA Basic, orange), with head 3 holding
/// the same filament loaded through its feeder.
nlohmann::json printing_on_head0() {
    nlohmann::json printing = frame({{"auto_replenish_filament", true},
                                     {"filament_vendor", {"Generic", "Generic", "NONE", "Generic"}},
                                     {"filament_type", {"ASA", "PLA", "NONE", "ASA"}},
                                     {"filament_sub_type", {"Basic", "Basic", "NONE", "Basic"}},
                                     {"filament_exist", {true, true, false, true}},
                                     {"filament_color_multi", {kOrange, kWhite, kWhite, kOrange}}});
    printing["print_stats"] = {{"state", "printing"}};
    printing["toolhead"] = {{"extruder", "extruder"}};
    printing["extruder"] = {{"nozzle_diameter", 0.4}, {"nozzle_volume_type", "standard"}};
    printing["extruder3"] = {{"nozzle_diameter", 0.4}, {"nozzle_volume_type", "standard"}};
    printing["filament_feed right"] = {{"extruder3",
                                        {{"channel_state", "load_finish"},
                                         {"filament_detected", true},
                                         {"module_exist", true},
                                         {"disable_auto", false}}}};
    printing["filament_motion_sensor e3_filament"] = {{"enabled", true}};
    return printing;
}

/// Head 0's record as the firmware leaves it at a runout (NONE, filament_exist
/// false).
nlohmann::json cleared_head0() {
    return {{"filament_vendor", {"NONE"}},
            {"filament_type", {"NONE"}},
            {"filament_sub_type", {"NONE"}},
            {"filament_exist", {false}},
            {"filament_color_multi", {kWhite}}};
}

} // namespace

TEST_CASE("every preference survives a later frame that carries none of them",
          "[ams][snapmaker][prefs]") {
    // One assertion per merge arm: deleting any single arm stops its field
    // surviving here, so no arm can lose coverage quietly.
    HelixTestFixture fixture;
    helix::test::StartedBackend<AmsBackendSnapmaker> backend;
    backend.fire_status(frame({{"auto_replenish_filament", true},
                               {"replenish_ignore_color", false},
                               {"filament_entangle_detect", true},
                               {"end_led_turn_off", false},
                               {"filament_entangle_sen", "high"},
                               {"end_unload_filament", {true, false, true, false}}}));
    backend.fire_status(frame({{"filament_type", {"PLA"}}}));
    const auto prefs = backend.print_preferences();
    REQUIRE(prefs.auto_replenish.value() == true);
    REQUIRE(prefs.replenish_ignore_color.value() == false);
    REQUIRE(prefs.filament_entangle_detect.value() == true);
    REQUIRE(prefs.end_led_turn_off.value() == false);
    REQUIRE(prefs.filament_entangle_sen.value() == "high");
    REQUIRE(prefs.end_unload_filament == std::vector<bool>{true, false, true, false});
}

TEST_CASE("snapmaker backend reports the facts a runout switch to another head needs",
          "[ams][snapmaker][runout_other_head]") {
    HelixTestFixture fixture;
    helix::test::StartedBackend<AmsBackendSnapmaker> backend;
    const nlohmann::json one_red = {
        {"nums", 1}, {"alpha", 255}, {"mode", 0}, {"colors", {"FF0000"}}};
    const nlohmann::json two_tone = {
        {"nums", 2}, {"alpha", 128}, {"mode", 1}, {"colors", {"00FF00", "0000FF"}}};
    nlohmann::json status =
        frame({{"auto_replenish_filament", false},
               {"filament_vendor", {"Snapmaker", "Generic", "NONE", "Generic"}},
               {"filament_type", {"PLA", "PLA", "NONE", "PETG"}},
               {"filament_sub_type", {"Basic", "Silk", "NONE", "Basic"}},
               {"filament_color_multi", {one_red, two_tone, one_red, one_red}}});
    status["print_stats"] = {{"state", "paused"}};
    status["toolhead"] = {{"extruder", "extruder"}};
    status["extruder1"] = {{"nozzle_diameter", 0.4}, {"nozzle_volume_type", "high_flow"}};
    // Head 1 finished a feeder load; head 3 has filament at the port, its feeder
    // on automatic and its runout sensor armed; head 2's feeder is manual.
    status["filament_feed left"] = {
        {"extruder1", {{"channel_state", "load_finish"}, {"filament_detected", true}}}};
    status["filament_feed right"] = {{"extruder2",
                                      {{"channel_state", "wait_insert"},
                                       {"filament_detected", true},
                                       {"module_exist", true},
                                       {"disable_auto", true}}},
                                     {"extruder3",
                                      {{"channel_state", "wait_insert"},
                                       {"filament_detected", true},
                                       {"module_exist", true},
                                       {"disable_auto", false}}}};
    status["filament_motion_sensor e2_filament"] = {{"enabled", true}};
    status["filament_motion_sensor e3_filament"] = {{"enabled", true}};
    backend.fire_status(status);

    const auto facts = backend.runout_other_head_facts(0);
    REQUIRE(facts.has_value());
    CHECK(facts->runout_head == 0);
    CHECK(facts->paused);
    CHECK(facts->active_head == 0);
    CHECK(facts->auto_switch_enabled == false);
    REQUIRE(facts->original.has_value());
    CHECK(facts->original->colors == std::vector<std::string>{"FF0000"});
    REQUIRE(facts->heads.size() == 4);
    CHECK(facts->heads[1].nozzle_diameter == 0.4);
    CHECK(facts->heads[1].nozzle_flow == "high_flow");
    CHECK(facts->heads[1].loaded_by_feeder);
    REQUIRE(facts->heads[1].record.has_value());
    CHECK(facts->heads[1].record->subtype == "Silk");
    CHECK(facts->heads[1].record->colors == std::vector<std::string>{"00FF00", "0000FF"});
    CHECK(facts->heads[1].record->alpha == 128);
    CHECK(facts->heads[1].record->multi_mode == 1);
    CHECK_FALSE(facts->heads[2].loaded_by_feeder);
    CHECK_FALSE(facts->heads[2].record.has_value()); // NONE is no filament
    CHECK(facts->heads[3].loaded_by_feeder);
    CHECK(facts->heads[3].feeder_can_supply);
    CHECK_FALSE(facts->heads[1].feeder_can_supply); // finished a load; no port reading
    CHECK_FALSE(backend.runout_other_head_facts(4).has_value());
    CHECK_FALSE(facts->heads[3].load_failed);

    // A nozzle swapped on a head reaches the facts from the next frame, and a
    // frame that only moves the diameter keeps the flow type.
    nlohmann::json swapped;
    swapped["extruder1"] = {{"nozzle_diameter", 0.6}};
    int state_changes = 0;
    backend.set_event_callback([&](const std::string& ev, const std::string&) {
        if (ev == AmsBackend::EVENT_STATE_CHANGED)
            ++state_changes;
    });
    backend.fire_status(swapped);
    CHECK(state_changes == 1); // the nozzle rows redraw
    CHECK(backend.runout_other_head_facts(0)->heads[1].nozzle_diameter == 0.6);
    CHECK(backend.runout_other_head_facts(0)->heads[1].nozzle_flow == "high_flow");
    backend.fire_status(swapped);
    CHECK(state_changes == 1); // the same nozzle again is no change
    backend.set_event_callback(nullptr);

    // A load that failed on a head: the switch onto it is the filament system's fault.
    nlohmann::json failed_load;
    failed_load["filament_feed right"] = {
        {"extruder3", {{"channel_state", "load_fail"}, {"channel_error", "move_extrude"}}}};
    backend.fire_status(failed_load);
    CHECK(backend.runout_other_head_facts(0)->heads[3].load_failed);

    // A spool swapped in during the pause changes the live record only: the
    // firmware still compares against what ran out.
    backend.fire_status(frame({{"filament_vendor", {"Generic"}}, {"filament_type", {"PETG"}}}));
    CHECK(backend.runout_other_head_facts(0)->original->type == "PLA");
    nlohmann::json resumed;
    resumed["print_stats"] = {{"state", "printing"}};
    backend.fire_status(resumed);
    CHECK(backend.runout_other_head_facts(0)->original->type == "PETG");
}

TEST_CASE("a restart during a runout pause recovers the record the runout head printed",
          "[ams][snapmaker][runout_other_head][running_records]") {
    HelixTestFixture fixture;
    ScopedConfigWriteCounter store;
    helix::Config& config = *helix::Config::get_instance();
    const std::string key = config.df() + "snapmaker/running_records";
    config.set<nlohmann::json>(key, nullptr);

    {
        helix::test::StartedBackend<AmsBackendSnapmaker> before_restart;
        nlohmann::json printing = printing_on_head0();
        printing["print_stats"] = {
            {"state", "printing"}, {"filename", "cube.gcode"}, {"total_duration", 100.0}};
        before_restart.fire_status(printing);
        nlohmann::json paused = frame(cleared_head0());
        paused["print_stats"] = {{"state", "paused"}, {"total_duration", 130.0}};
        before_restart.fire_status(paused);
        REQUIRE(before_restart.runout_other_head_facts(0)->original.has_value());
    }

    // The new process starts into the pause with the record already cleared.
    helix::test::StartedBackend<AmsBackendSnapmaker> backend;
    nlohmann::json first = printing_on_head0();
    first.update(frame(cleared_head0()), /*merge_objects=*/true);

    SECTION("the same print") {
        first["print_stats"] = {
            {"state", "paused"}, {"filename", "cube.gcode"}, {"total_duration", 160.0}};
        backend.fire_status(first);
        const auto facts = backend.runout_other_head_facts(0);
        REQUIRE(facts.has_value());
        CHECK_FALSE(facts->heads[0].record.has_value());
        REQUIRE(facts->original.has_value());
        CHECK(facts->original->type == "ASA");
        CHECK(facts->original->colors == std::vector<std::string>{"FF8000"});

        // The end of the print forgets it, in the store too.
        nlohmann::json cancelled;
        cancelled["print_stats"] = {{"state", "cancelled"}};
        backend.fire_status(cancelled);
        const nlohmann::json* kept = config.try_get_json(key);
        CHECK((kept == nullptr || kept->is_null()));
    }
    SECTION("another file") {
        first["print_stats"] = {
            {"state", "paused"}, {"filename", "vase.gcode"}, {"total_duration", 160.0}};
        backend.fire_status(first);
        CHECK_FALSE(backend.runout_other_head_facts(0)->original.has_value());
    }
    SECTION("the same file printed again") {
        first["print_stats"] = {
            {"state", "paused"}, {"filename", "cube.gcode"}, {"total_duration", 40.0}};
        backend.fire_status(first);
        CHECK_FALSE(backend.runout_other_head_facts(0)->original.has_value());
    }
    config.set<nlohmann::json>(key, nullptr);
}

TEST_CASE("a restore a runout switch left pending survives in the printer's settings",
          "[ams][snapmaker][runout_other_head][running_records]") {
    HelixTestFixture fixture;
    ScopedConfigWriteCounter store;
    namespace roh = helix::runout_other_head;
    roh::write_pending_restore({});
    CHECK(roh::read_pending_restore().empty());
    roh::write_pending_restore("SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0");
    helix::Config& config = *helix::Config::get_instance();
    const nlohmann::json* kept =
        config.try_get_json(config.df() + "runout_other_head/pending_restore");
    REQUIRE(kept != nullptr);
    CHECK(*kept == "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0");
    CHECK(roh::read_pending_restore() == "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0");
    roh::write_pending_restore({});
    CHECK(roh::read_pending_restore().empty());
}

using namespace helix::printer;

using json = nlohmann::json;

namespace {

/// Head 0's feeder over an empty port, reading @p state: a feeder that is there, in automatic mode.
json feeder_over_empty_port(const std::string& state) {
    return json{{"filament_feed left",
                 {{"extruder0",
                   {{"filament_detected", false},
                    {"channel_state", state},
                    {"channel_error", "ok"},
                    {"module_exist", true},
                    {"disable_auto", false}}}}}};
}

// The toolhead switch of head 0 reading filament in the toolhead.
const json kHead0SwitchOn{
    {"filament_motion_sensor e0_filament", {{"enabled", true}, {"filament_detected", true}}}};

/// The tag reader's entry for head 0: PLA by Snapmaker, a 190-220°C nozzle range, a 60°C bed,
/// 1 kg, and @p colors colors where the tag carries more than one. The other heads have no entry.
json tag_on_head0(int colors = 1) {
    json entry{{"MAIN_TYPE", "PLA"},
               {"SUB_TYPE", "Basic"},
               {"MANUFACTURER", "Snapmaker"},
               {"VENDOR", "Snapmaker"},
               {"ARGB_COLOR", 0xFF202020},
               {"HOTEND_MIN_TEMP", 190},
               {"HOTEND_MAX_TEMP", 220},
               {"BED_TEMP", 60},
               {"WEIGHT", 1000},
               {"CARD_UID", json::array({1, 2, 3, 4})}};
    if (colors > 1) {
        entry["COLOR_NUMS"] = colors;
        entry["RGB_1"] = 0xFF0000;
        entry["RGB_2"] = 0x0000FF;
    }
    return json{{"filament_detect", {{"info", json::array({entry, nullptr, nullptr, nullptr})}}}};
}

// The tag reader naming no tag on any head.
const json kNoTagAnywhere{
    {"filament_detect",
     {{"info", json::array({json{{"MAIN_TYPE", "NONE"}}, json{{"MAIN_TYPE", "NONE"}},
                            json{{"MAIN_TYPE", "NONE"}}, json{{"MAIN_TYPE", "NONE"}}})}}}};

/// Head 0 showing a tag's two colors with the mode a person's edit named, once the lane has let
/// go of that edit: nothing states the mode any more, while the slot still shows it beside the
/// list the tag laid down.
void leave_an_unstated_mode_on_head0(
    helix::test::RegisteredWired<AmsBackendSnapmaker>& backend_reg) {
    auto& backend = *backend_reg;
    backend.fire_status(json{{"print_stats", {{"state", "standby"}}}});
    backend.fire_status(tag_on_head0(/*colors=*/2));
    REQUIRE(backend.get_slot_info(0).multi_color_hexes == "#FF0000,#0000FF");

    // A person keeps the tag's two colors and says only how they run.
    SlotInfo edit = backend.get_slot_info(0);
    edit.color_mode = "gradient";
    REQUIRE(backend.commit_user_edit(0, backend.get_slot_info(0), edit).success());
    REQUIRE(backend.get_slot_info(0).color_mode == "gradient");

    backend.clear_slot_override(0);
    const auto lane = backend.lane_id(0);
    REQUIRE_FALSE(helix::ams::lane_sources(lane).pending.has_value());
    REQUIRE_FALSE(helix::ams::lane_sources(lane).record.has_value());
    REQUIRE(backend.get_slot_info(0).color_mode == "gradient");
}

} // namespace

TEST_CASE("Snapmaker restart forgets which heads the last session saw fed by hand",
          "[ams][snapmaker][resume][load_unconfirmed]") {
    HelixTestFixture fixture;
    helix::test::StartedBackend<AmsBackendSnapmaker> backend;

    // The last session saw a hand push feed head 0 past its empty port. The
    // filament then left the toolhead before the link came back.
    backend.fire_status(feeder_over_empty_port("load_fail"));
    backend.fire_status(kHead0SwitchOn);
    REQUIRE(backend.head_filament_ops(0).load == FilamentOpSupport::Manual);
    backend.fire_status(
        json{{"filament_motion_sensor e0_filament", {{"filament_detected", false}}}});

    backend.stop();
    REQUIRE(backend.start().success());
    helix::ui::UpdateQueue::instance().drain();

    // This session's first frame finds the port and the toolhead both empty, so
    // nothing says the head was fed by hand: its feeder answers for it again.
    backend.fire_status(feeder_over_empty_port("wait_insert"));
    CHECK(backend.head_filament_ops(0).load == FilamentOpSupport::Automatic);
}

// The list on the slot was the tag's, so the mode that described it goes when the list does.
TEST_CASE("Snapmaker drops the mode an edit gave the tag's colors once the list goes",
          "[ams][snapmaker][rfid][filament_slot_override]") {
    HelixTestFixture fixture;
    helix::test::RegisteredWired<AmsBackendSnapmaker> backend_reg;
    auto& backend = *backend_reg;
    leave_an_unstated_mode_on_head0(backend_reg);

    SECTION("the tag names one color") {
        backend.fire_status(tag_on_head0());
    }
    SECTION("the reader names no tag") {
        backend.fire_status(kNoTagAnywhere);
    }

    const auto info = backend.get_slot_info(0);
    CHECK(info.multi_color_hexes.empty());
    CHECK(info.color_mode.empty());
}
