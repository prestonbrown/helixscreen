// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_feature_level.cpp
 * @brief AFC v1.2.0 feature detection for the upgrade advisory.
 *
 * The trigger for the "upgrade your AFC" toast is capability, never a version
 * string. AFC has no trustworthy version signal — the `afc-install` namespace
 * has been an orphan since their 7d20db7, `AFC_VERSION` is hand-bumped and sat
 * at 1.1.37 through the whole v1.2.0 release, and v1.2.0's get_status()
 * publishes no version key at all. A live BoxTurtle reported "1.0.0" while
 * actually running v1.1.0.
 *
 * The payloads below are real, captured from one physical 4-lane BoxTurtle
 * (Turtle_1) on 2026-08-09 either side of a v1.1.0 -> v1.2.0 upgrade. That is
 * what makes this a regression test rather than a restatement of the
 * implementation: the expectations come from firmware, not from the parser.
 */

#include "ams_backend_afc.h"
#include "test_helpers/afc_test_access.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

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
