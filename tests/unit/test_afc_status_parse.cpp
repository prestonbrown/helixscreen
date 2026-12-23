// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_material_provider.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "test_helpers/afc_test_access.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE("AFC lane status parse reads the sensor and spool fields a frame carries",
          "[afc][status_parse]") {
    const auto d = afc::parse_lane_status(json{{"prep", true},
                                               {"buffer_status", "Advancing"},
                                               {"dist_hub", 200.0},
                                               {"selector", false},
                                               {"td1_td", ""},
                                               {"multi_color_hexes", {"FF0000", "", "#00FF00"}},
                                               {"bed_temp", 59.6},
                                               {"extruder_temp", nullptr},
                                               {"weight", 931.7},
                                               {"runout_lane", nullptr}});
    CHECK(d.prep == true);
    CHECK_FALSE(d.load);
    CHECK(d.buffer_status == "Advancing");
    CHECK(d.dist_hub == Catch::Approx(200.0f));
    CHECK(d.selector == false);
    CHECK(d.td1_td == -1.0f);
    CHECK(d.multi_color_hexes == "#FF0000,#00FF00");
    REQUIRE(d.bed_temp);
    CHECK(*d.bed_temp == 60);
    REQUIRE(d.extruder_temp);
    CHECK_FALSE(d.extruder_temp->has_value());
    CHECK(d.weight == Catch::Approx(931.7f));
    REQUIRE(d.runout_lane);
    CHECK_FALSE(d.runout_lane->has_value());
    CHECK_FALSE(d.map);
    CHECK(d.presence_reading);

    // A weight-only delta says nothing about presence, a prep key of any type does.
    CHECK_FALSE(afc::parse_lane_status(json{{"weight", 10}}).presence_reading);
    CHECK(afc::parse_lane_status(json{{"load", nullptr}}).presence_reading);
    CHECK(afc::parse_lane_status(json{{"status", "None"}}).presence_reading);
}

TEST_CASE("AFC lane status vocabulary maps to slot status", "[afc][status_parse]") {
    CHECK(afc::lane_slot_status(true, "", false, false) == SlotStatus::LOADED);
    CHECK(afc::lane_slot_status(false, "Tooled", false, false) == SlotStatus::LOADED);
    CHECK(afc::lane_slot_status(false, "Tool Loaded", false, false) == SlotStatus::LOADED);
    // "Loaded" is hub-loaded.
    CHECK(afc::lane_slot_status(false, "Loaded", false, false) == SlotStatus::AVAILABLE);
    CHECK(afc::lane_slot_status(false, "", true, false) == SlotStatus::AVAILABLE);
    CHECK(afc::lane_slot_status(false, "", false, true) == SlotStatus::AVAILABLE);
    CHECK(afc::lane_slot_status(false, "None", false, false) == SlotStatus::EMPTY);
    CHECK(afc::lane_slot_status(false, "Error", false, false) == SlotStatus::EMPTY);
}

TEST_CASE("AFC lane_data parse keeps object records and reads only stated presence",
          "[afc][status_parse][lane_data]") {
    const auto records = afc::parse_lane_data(json{
        // AFC's real record shape: metadata only, no presence keys.
        {"lane1", {{"color", "#000000"}, {"material", "ASA"}, {"bed_temp", nullptr}}},
        {"lane2", {{"empty", true}}},
        {"lane3", {{"available", true}}},
        {"lane4", {{"loaded", true}}},
        {"T5", {{"tool_loaded", true}}},
        {"junk", "not a record"},
    });
    REQUIRE(records.size() == 5);
    CHECK(records[0].key == "T5");
    CHECK(records[0].tool == 5);
    CHECK(records[0].status == SlotStatus::LOADED);
    CHECK(records[1].key == "lane1");
    CHECK(records[1].tool == -1);
    CHECK_FALSE(records[1].status);
    CHECK(records[1].identity.material == "ASA");
    CHECK(records[2].status == SlotStatus::EMPTY);
    CHECK(records[3].status == SlotStatus::AVAILABLE);
    CHECK(records[4].status == SlotStatus::AVAILABLE);

    CHECK(afc::lane_data_tool_key("T0") == 0);
    CHECK(afc::lane_data_tool_key("T64") == 64);
    CHECK(afc::lane_data_tool_key("T65") == -1);
    CHECK(afc::lane_data_tool_key("T1a") == -1);
    CHECK(afc::lane_data_tool_key("lane1") == -1);
    CHECK(afc::parse_lane_data(json::array()).empty());
}

TEST_CASE("AFC state parse reads units, system extruders and name lists", "[afc][status_parse]") {
    const auto d = afc::parse_state(
        json{{"units",
              {"Box_Turtle Turtle_1",
               "ViViD V1",
               "nospace",
               {{"name", "AMS_1"}, {"lanes", {"lane5"}}, {"connected", true}}}},
             {"hubs", {"Turtle_1", 3}},
             {"system",
              {{"num_extruders", 2},
               {"extruders",
                {{"extruder1", {{"lane_loaded", nullptr}, {"tool_stn", 42.0}}},
                 {"extruder", {{"lane_loaded", "lane1"}, {"lanes", {"lane1", "lane2"}}}}}}}}});
    REQUIRE(d.units);
    REQUIRE(d.units->refs.size() == 2);
    CHECK(d.units->refs[0].klipper_key == "AFC_BoxTurtle Turtle_1");
    CHECK(d.units->refs[1].klipper_key == "AFC_vivid V1");
    REQUIRE(d.units->entries.size() == 4);
    CHECK_FALSE(d.units->entries[0]);
    REQUIRE(d.units->entries[3]);
    CHECK(d.units->entries[3]->connected == true);
    CHECK(d.units->lane_map.at("AMS_1") == std::vector<std::string>{"lane5"});
    CHECK(d.hubs == std::vector<std::string>{"Turtle_1"});
    CHECK(d.num_extruders == 2);
    REQUIRE(d.system_extruders);
    REQUIRE(d.system_extruders->size() == 2);
    CHECK((*d.system_extruders)[0].name == "extruder");
    CHECK((*d.system_extruders)[0].available_lanes.size() == 2);
    CHECK((*d.system_extruders)[1].lane_loaded.empty());
    CHECK((*d.system_extruders)[1].tool_stn == Catch::Approx(42.0f));
}

TEST_CASE("AFC buffer parse reads an FPS_PSF frame into a pressure reading",
          "[afc][status_parse][buffer]") {
    // Built from AFCFPSBuffer.get_status() in AFC-Klipper-Add-On v1.2.0 (a06f14d):
    // the base AFCBuffer keys plus fps_value, smoothed_fps (both rounded to 3
    // places) and set_point. distance_to_fault is None until a fault is tracked.
    const json frame{{"state", "Neutral"},
                     {"lanes", {"lane1", "lane2"}},
                     {"enabled", true},
                     {"rotation_distance", 22.678},
                     {"active_lane", "lane1"},
                     {"multiplier_high", 1.1},
                     {"multiplier_low", 0.9},
                     {"multiplier", 1.0},
                     {"fault_detection_enabled", false},
                     {"error_sensitivity", 0.0},
                     {"fault_timer", nullptr},
                     {"distance_to_fault", nullptr},
                     {"fps_value", 0.512},
                     {"smoothed_fps", -0.004},
                     {"set_point", 0.5}};
    BufferHealth health;
    afc::apply_buffer_delta(health, afc::parse_buffer(frame));
    CHECK(health.has_fps());
    CHECK(health.fps_reported);
    // Slightly below zero is max tension, still a reading.
    CHECK(health.smoothed_fps == Catch::Approx(-0.004f));
    CHECK(health.fps_value == Catch::Approx(0.512f));
    CHECK(health.fps_set_point == Catch::Approx(0.5f));
    CHECK(health.motion == BufferMotion::Unknown);
    CHECK(health.active_lane == "lane1");
    CHECK(health.distance_to_fault == -1.0f);
}

TEST_CASE("AFC buffer delta overlays what it carries and clears what goes null",
          "[afc][status_parse][buffer][1149]") {
    BufferHealth health;
    afc::apply_buffer_delta(health, afc::parse_buffer(json{{"state", "Trailing"},
                                                           {"active_lane", "lane2"},
                                                           {"rotation_distance", 22.678},
                                                           {"multiplier", 1},
                                                           {"multiplier_low", 0.9},
                                                           {"error_sensitivity", 7},
                                                           {"fault_timer", 1.5},
                                                           {"distance_to_fault", 25.5}}));
    CHECK(health.motion == BufferMotion::Compressed);
    CHECK(health.multiplier == Catch::Approx(1.0f));
    CHECK_FALSE(health.has_fps());

    // A state-only delta leaves the rest standing.
    afc::apply_buffer_delta(health, afc::parse_buffer(json{{"state", "Advancing"}}));
    CHECK(health.motion == BufferMotion::Expanded);
    CHECK(health.active_lane == "lane2");
    CHECK(health.multiplier_low == Catch::Approx(0.9f));
    CHECK(health.error_sensitivity == Catch::Approx(7.0f));
    CHECK(health.distance_to_fault == Catch::Approx(25.5f));

    // AFC nulls these while the buffer is idle: the not-reported sentinel.
    afc::apply_buffer_delta(health, afc::parse_buffer(json{{"active_lane", nullptr},
                                                           {"rotation_distance", nullptr},
                                                           {"fault_timer", nullptr}}));
    CHECK(health.active_lane.empty());
    CHECK(health.rotation_distance == -1.0f);
    CHECK(health.fault_timer == -1.0f);
}

// AFC status-object fields: `extruder_temp`, and `AFC.version`, which must stay
//        inert until upstream ships it.
//
// AFC_lane.get_status() publishes `extruder_temp` from Spoolman's
// `settings_extruder_temp`: the spool's one recommended print temperature. Writing it to
// both ends of SlotInfo's nozzle pair makes the recommended preheat exactly that.
//
// `AFC.version` exists only on upstream DEV, so its absence must not clobber what the
// database lookup found.

using json = nlohmann::json;

namespace helix {

/// Drives the real status parser with no client, the way the fixture-contract
/// test does, and exposes the version member the readers under test write.
class AfcStatusFieldHelper : public AmsBackendAfc {
  public:
    // A message frame queues its toast decision for the main thread.
    ~AfcStatusFieldHelper() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    AfcStatusFieldHelper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> names{"lane1", "lane2"};
        AfcTestAccess::initialize_slots(*this, names);
    }

    void feed_lane(const json& data) {
        json params;
        params["AFC_stepper lane1"] = data;
        json notification;
        notification["params"] = json::array({params, 0.0});
        handle_status_update(notification);
    }

    void feed_afc(const json& data) {
        json params;
        params["AFC"] = data;
        json notification;
        notification["params"] = json::array({params, 0.0});
        handle_status_update(notification);
    }

    bool apply_db_version(const json& response) {
        return AfcTestAccess::apply_afc_version_response(*this, response);
    }

    std::string version() const {
        return AfcTestAccess::afc_version(*this);
    }
};
} // namespace helix

namespace {

/// The envelope Moonraker sends for server.database.get_item.
json db_envelope(const json& value) {
    return {{"jsonrpc", "2.0"},
            {"id", 1},
            {"result", {{"namespace", "afc-install"}, {"value", value}}}};
}

/// A clean AFC status object shaped like the live v1.1.0 capture — note it
/// carries no "version" key, because no released AFC emits one.
json pre_807_state() {
    return json{{"current_load", "lane1"},
                {"current_lane", nullptr},
                {"current_state", "Idle"},
                {"error_state", false},
                {"bypass_state", false},
                {"lanes", json::array({"lane1", "lane2"})},
                {"message", {{"message", ""}, {"type", ""}}}};
}

} // namespace

// #1149 — extruder_temp

TEST_CASE("AFC's per-lane extruder_temp is what the slot preheats to", "[ams][afc][1149]") {
    AfcStatusFieldHelper afc;

    // The DB value this must displace is not already 250.
    auto db = filament::find_material("PETG");
    REQUIRE(db.has_value());
    REQUIRE(db->nozzle_recommended() != 250);

    afc.feed_lane({{"material", "PETG"}, {"extruder_temp", 250.0}});
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 250);
    CHECK(afc.get_slot_info(0).nozzle_temp_max == 250);
    CHECK(build_active_material(afc.get_slot_info(0)).material_info.nozzle_recommended() == 250);

    // Status updates are deltas: an omitted key means unchanged.
    afc.feed_lane({{"weight", 812.5}});
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 250);
    CHECK(afc.get_slot_info(0).nozzle_temp_max == 250);

    afc.feed_lane({{"extruder_temp", 244.6}}); // rounds, not truncates
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 245);

    // AFC_spool.clear_values() sets it to None on eject.
    afc.feed_lane({{"extruder_temp", nullptr}});
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 0);
    CHECK(afc.get_slot_info(0).nozzle_temp_max == 0);
}

// #1175 — AFC.version, which no released AFC publishes

TEST_CASE("AFC version survives frames without one and follows a frame that has it",
          "[ams][afc][1175]") {
    AfcStatusFieldHelper afc;
    // detect_afc_version() reads the afc-install database namespace.
    REQUIRE(afc.apply_db_version(db_envelope({{"version", "1.0.40"}})));
    REQUIRE(afc.version() == "1.0.40");

    afc.feed_afc(pre_807_state());
    CHECK(afc.version() == "1.0.40");

    // An empty string is upstream saying nothing, not saying "".
    json state = pre_807_state();
    state["version"] = "";
    afc.feed_afc(state);
    CHECK(afc.version() == "1.0.40");

    state["version"] = "1.2.1";
    afc.feed_afc(state);
    CHECK(afc.version() == "1.2.1");
}

// AFC state and console strings are matched after normalizing case and
// separators, and a state never seen before is shown as words.

namespace helix {

class AfcStateStringHelper : public AmsBackendAfc {
  public:
    AfcStateStringHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void initialize_test_lanes(int count) {
        std::vector<std::string> names;
        for (int i = 0; i < count; ++i) {
            names.push_back("lane" + std::to_string(i + 1));
        }
        AfcTestAccess::initialize_slots(*this, names);
    }

    void feed_afc_state(const nlohmann::json& afc_data) {
        nlohmann::json notification;
        nlohmann::json params;
        params["AFC"] = afc_data;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    const AmsSystemInfo& info() const {
        return system_info_;
    }

    using AmsBackendAfc::match_narration_phase;
};
} // namespace helix

// operation_detail reaches the UI verbatim, so a raw wire token must not.

TEST_CASE("AFC state is shown as words, not as the wire token", "[afc][state][resilience]") {
    struct Row {
        const char* state;
        const char* shown;
        AmsAction action;
    };
    const Row rows[] = {
        {"ToolSwap", "Tool swap", AmsAction::SELECTING},
        {"SomeFutureState", "Some future state", AmsAction::IDLE},
        {"SOME_LOUD_STATE", "Some loud state", AmsAction::IDLE},
        {"purging_bucket", "Purging bucket", AmsAction::PURGING},
        {"Loading", "Loading", AmsAction::LOADING},
        {"Unloading", "Unloading", AmsAction::UNLOADING},
    };
    for (const Row& row : rows) {
        CAPTURE(row.state);
        AfcStateStringHelper afc;
        afc.initialize_test_lanes(4);
        afc.feed_afc_state({{"current_state", row.state}});
        CHECK(afc.info().operation_detail == row.shown);
        CHECK(afc.info().action == row.action);
    }
}

// Console narration to step-bar phase

TEST_CASE("AFC console lines map to a narration phase", "[afc][narration][resilience]") {
    struct Row {
        const char* line;
        const char* phase; ///< nullptr: no phase
    };
    const Row rows[] = {
        {"AFC_Brush: Clean Nozzle", "brush"}, // config/macros/Brush.cfg
        {"AFC Brush - Clean nozzle", "brush"},
        {"afc_brush:clean", "brush"},
        {"[AFC_Brush] Clean Nozzle!", "brush"},
        {"AFC_Brush: Move to Brush.", "brush"},
        {"lane1 is now loaded in toolhead", "load"}, // beats a generic "loading"
        {"Loading lane: lane2", "feed"},
        {"Moving to hub", "feed"},
        {"Unloading lane1", "unload"}, // contains "loading lane"
        {"AFC_Poop: Starting poop", "poop"},
        {"Purging filament", "poop"},
        {"AFC_Kick: Starting Filament Kick", "kick"},
        {"AFC_Cut: Cut Filament", "cut"},
        {"Klipper state: ready", nullptr},
        {"", nullptr},
    };
    AfcStateStringHelper afc;
    for (const Row& row : rows) {
        CAPTURE(row.line);
        const auto phase = afc.match_narration_phase(row.line);
        REQUIRE(phase.has_value() == (row.phase != nullptr));
        if (row.phase) {
            CHECK(*phase == row.phase);
        }
    }
}

// AFC's server.database.get_item replies, applied through the backend.
//
// send_jsonrpc hands its callback the full JSON-RPC envelope, so the payload
// lives at result.value (prestonbrown/helixscreen#1148). The mock does not implement
// server.database.get_item, so these cases drive the reply handlers directly.

using json = nlohmann::json;

namespace {

/// The envelope Moonraker actually sends for server.database.get_item.
json envelope(const char* ns, const json& value) {
    return {{"jsonrpc", "2.0"}, {"id", 1}, {"result", {{"namespace", ns}, {"value", value}}}};
}

bool apply_version(AmsBackendAfc& afc, const json& response) {
    return AfcTestAccess::apply_afc_version_response(afc, response);
}

bool apply_lanes(AmsBackendAfc& afc, const json& response) {
    return AfcTestAccess::apply_lane_data_response(afc, response);
}

std::string version(AmsBackendAfc& afc) {
    return AfcTestAccess::afc_version(afc);
}

} // namespace

// lane_data is not gated on a version: AFC stopped writing the afc-install
// namespace (#451), so the version string is absent or frozen. A real BoxTurtle
// reported "1.0.0" while its lane_data namespace was fully populated.
TEST_CASE("lane_data does not depend on the reported version", "[afc][database]") {
    AmsBackendAfc afc(nullptr, nullptr);
    REQUIRE(apply_version(afc, envelope("afc-install", {{"version", "1.0.0"}})));

    const json lanes = {{"lane1", {{"material", "ASA"}, {"color", "#c1c1c1"}, {"spool_id", 127}}}};
    REQUIRE(apply_lanes(afc, envelope("lane_data", lanes)));
    CHECK(afc.get_slot_info(0).material == "ASA");
    CHECK(afc.get_slot_info(0).color_rgb == 0xc1c1c1);
    CHECK(afc.get_slot_info(0).spoolman_id == 127);
}

// AFC's real lane_data payload carries no presence keys. Absent means unchanged:
// a default would clobber the status AFC_stepper derived.
TEST_CASE("lane_data does not clobber slot status when it carries none",
          "[afc][database][regression]") {
    AmsBackendAfc afc(nullptr, nullptr);
    REQUIRE(apply_lanes(afc, envelope("lane_data", {{"lane1", {{"empty", true}}}})));
    REQUIRE(afc.get_slot_info(0).status == SlotStatus::EMPTY);

    REQUIRE(apply_lanes(
        afc, envelope("lane_data", {{"lane1", {{"material", "ASA"}, {"spool_id", 86}}}})));
    CHECK(afc.get_slot_info(0).status == SlotStatus::EMPTY);
    CHECK(afc.get_slot_info(0).material == "ASA");

    REQUIRE(apply_lanes(afc, envelope("lane_data", {{"lane1", {{"tool_loaded", true}}}})));
    CHECK(afc.get_slot_info(0).status == SlotStatus::LOADED);
}

// AFC v1.2.0 feature detection for the upgrade advisory.
//
// The trigger for the "upgrade your AFC" toast is capability, never a version
// string. AFC has no trustworthy version signal — the `afc-install` namespace
// has been an orphan since their 7d20db7, `AFC_VERSION` is hand-bumped and sat
// at 1.1.37 through the whole v1.2.0 release, and v1.2.0's get_status()
// publishes no version key at all. A live BoxTurtle reported "1.0.0" while
// actually running v1.1.0.
//
// The payloads below are real, captured from one physical 4-lane BoxTurtle
// (Turtle_1) on 2026-08-09 either side of a v1.1.0 -> v1.2.0 upgrade. That is
// what makes this a regression test rather than a restatement of the
// implementation: the expectations come from firmware, not from the parser.

namespace {

/// Turtle_1 lane2, loaded and Spoolman-linked, on AFC v1.1.0-4-g2921371.
nlohmann::json lane_v1_1_0_loaded() {
    return nlohmann::json{{"name", "lane2"},   {"unit", "Turtle_1"},   {"hub", "Turtle_1"},
                          {"lane", 2},         {"map", "T1"},          {"load", true},
                          {"prep", true},      {"tool_loaded", false}, {"loaded_to_hub", true},
                          {"material", "ASA"}, {"spool_id", 5},        {"color", "#00AEFF"},
                          {"weight", 915.22},  {"extruder_temp", 260}, {"status", "None"}};
}

/// The same lane after upgrading that machine to v1.2.0 (a06f14d).
nlohmann::json lane_v1_2_0_loaded() {
    auto j = lane_v1_1_0_loaded();
    j["filament_name"] = "PolyLite™ ASA Pop Blue";
    j["initial_weight"] = 1000.0;
    j["multi_color_hexes"] = nlohmann::json::array();
    j["bed_temp"] = 100;
    return j;
}

/// Turtle_1 lane4 on v1.2.0 — EMPTY. Every new field is still published.
nlohmann::json lane_v1_2_0_empty() {
    return nlohmann::json{{"name", "lane4"},
                          {"lane", 4},
                          {"load", false},
                          {"prep", false},
                          {"material", ""},
                          {"spool_id", nullptr},
                          {"color", ""},
                          {"weight", 0},
                          {"filament_name", ""},
                          {"initial_weight", 1000},
                          {"multi_color_hexes", nlohmann::json::array()}};
}

} // namespace

TEST_CASE("AFC feature detection keys on the v1.2.0 field block", "[ams][afc][feature-level]") {
    auto rich_legacy = lane_v1_1_0_loaded();
    rich_legacy["td1_td"] = "";
    rich_legacy["endstops"] = "load,hub,tool_start";
    rich_legacy["buffer_status"] = "Advancing";
    struct Row {
        const char* name;
        nlohmann::json lane;
        bool modern;
    };
    // AFC emits filament_name, multi_color_hexes and initial_weight together, so any
    // one proves the block. Publishing the key is the signal, whatever it holds.
    const Row rows[] = {
        {"v1.1.0, loaded", lane_v1_1_0_loaded(), false},
        {"v1.1.0 with plenty of other data", rich_legacy, false},
        {"empty object", nlohmann::json::object(), false},
        {"v1.2.0, loaded", lane_v1_2_0_loaded(), true},
        // Spool-gated fields would nag a printer with every lane empty forever.
        {"v1.2.0, empty lane", lane_v1_2_0_empty(), true},
        {"filament_name alone", {{"name", "lane1"}, {"filament_name", "x"}}, true},
        {"empty filament_name alone", {{"name", "lane4"}, {"filament_name", ""}}, true},
        {"initial_weight alone", {{"name", "lane1"}, {"initial_weight", 1000}}, true},
        {"multi_color_hexes alone",
         {{"name", "lane1"}, {"multi_color_hexes", nlohmann::json::array()}},
         true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(AmsBackendAfc::status_has_modern_fields(row.lane) == row.modern);
    }
}

namespace helix {

/// Drives the real status path so the prefix learner can be asserted.
class AfcFeatureLevelHelper : public AmsBackendAfc {
  public:
    AfcFeatureLevelHelper() : AmsBackendAfc(nullptr, nullptr) {}

    /// Feed a whole status frame, exactly as the subscription delivers it.
    void feed_frame(const nlohmann::json& objects) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({objects, 0.0});
        handle_status_update(notification);
    }

    [[nodiscard]] std::string prefix() const {
        return AfcTestAccess::lane_object_prefix(*this);
    }
};
} // namespace helix

TEST_CASE("AFC feature probe learns the lane prefix from a status frame",
          "[ams][afc][feature-level]") {
    // A frame only says which object name the firmware uses: the subscription is
    // field-scoped, so which fields exist comes from probe_feature_level()'s query.
    struct Row {
        const char* object; ///< BoxTurtle publishes AFC_stepper, OpenAMS AFC_lane
        const char* prefix;
    };
    const Row rows[] = {
        {"AFC_stepper lane1", "AFC_stepper "},
        {"AFC_lane lane1", "AFC_lane "},
        {"AFC", ""},
    };
    for (const Row& row : rows) {
        INFO(row.object);
        AfcFeatureLevelHelper afc; // no slot registry: discovery has not run
        afc.feed_frame(nlohmann::json{{row.object, lane_v1_1_0_loaded()}});
        CHECK(afc.prefix() == row.prefix);
    }
}
