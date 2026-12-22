// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_afc_per_slot_loaded.cpp
 * @brief AFC per-lane load authority (#1194).
 *
 * AmsBackend::slot_is_actively_loaded()'s legacy default derives a per-slot
 * answer from the aggregate pair (current_slot, filament_loaded). AFC publishes
 * the truth per lane — AFC_stepper.<lane>.tool_loaded — and the two disagree
 * whenever our derivation of the aggregate lags or names the wrong lane. Load,
 * Recover and every other affordance built on the predicate needs the lane's own
 * answer (#1183).
 */

#include "ams_backend_afc.h"
#include "ams_tool_topology.h"
#include "ams_types.h"
#include "test_helpers/afc_test_access.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

/// Feeds the real Moonraker status path so the parse chain under test is the
/// production one (apply_afc_state -> apply_lane_status -> apply_extruder_object).
class AfcPerSlotLoadedHelper : public AmsBackendAfc {
  public:
    AfcPerSlotLoadedHelper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> names{"lane1", "lane2", "lane3", "lane4"};
        AfcTestAccess::initialize_slots(*this, names);
    }

    void feed(const nlohmann::json& params_inner) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params_inner, 0.0});
        handle_status_update(notification);
    }

    void feed_stepper(const std::string& lane, const nlohmann::json& data) {
        nlohmann::json params;
        params["AFC_stepper " + lane] = data;
        feed(params);
    }

    /// The aggregate pair the legacy default reads. Set directly so a test can
    /// stage a disagreement without needing a status frame that produces one.
    void force_aggregate(int slot, bool loaded) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.current_slot = slot;
        system_info_.filament_loaded = loaded;
    }
};
} // namespace helix

namespace {

/// A lane AFC has seated at the extruder.
nlohmann::json tooled_lane() {
    return nlohmann::json{{"tool_loaded", true},
                          {"status", "Tooled"},
                          {"prep", true},
                          {"load", true},
                          {"hub", "Turtle_1"}};
}

/// A lane holding filament that has NOT reached the extruder. AFC's own
/// "Loaded" means loaded-to-hub, which is why tool_loaded is the only signal
/// that answers "is this lane at the toolhead".
nlohmann::json hub_loaded_lane() {
    return nlohmann::json{{"tool_loaded", false}, {"status", "Loaded"},    {"prep", true},
                          {"load", true},         {"loaded_to_hub", true}, {"hub", "Turtle_1"}};
}

/// An idle lane with filament parked at prep, as the live BoxTurtle reports it.
nlohmann::json idle_lane() {
    return nlohmann::json{{"tool_loaded", false},
                          {"status", "None"},
                          {"prep", true},
                          {"load", true},
                          {"hub", "Turtle_1"}};
}

} // namespace

TEST_CASE("AFC per-lane loaded and at-toolhead answers come from the lane and its head",
          "[ams][afc][1194][1183]") {
    struct Row {
        const char* name;
        nlohmann::json lane1;
        nlohmann::json extruder; // AFC_extruder frame, null when none arrives
        int current_slot;        // the aggregate, which must not decide the answer
        bool filament_loaded;
        int loaded_slot; // the only lane actively loaded, -1 for none
        int head_slot;   // the only lane with filament at the head, -1 for none
    };
    auto head = [](bool start, bool end, const nlohmann::json& lane) {
        return nlohmann::json{
            {"tool_start_status", start}, {"tool_end_status", end}, {"lane_loaded", lane}};
    };
    const nlohmann::json none;
    const Row rows[] = {
        {"aggregate agrees", tooled_lane(), none, 0, true, 0, -1},
        {"aggregate names the wrong lane", tooled_lane(), none, 2, true, 0, -1},
        {"aggregate stale-empty", tooled_lane(), none, -1, false, 0, -1},
        {"hub-loaded is not at the toolhead", hub_loaded_lane(), none, 0, true, -1, -1},
        {"unloaded before the aggregate caught up", idle_lane(), none, 0, true, -1, -1},
        {"both sensors", tooled_lane(), head(true, true, "lane1"), 0, true, 0, 0},
        {"entry sensor alone", tooled_lane(), head(true, false, "lane1"), 0, true, 0, 0},
        {"exit sensor alone", tooled_lane(), head(false, true, "lane1"), 0, true, 0, 0},
        {"both clear", tooled_lane(), head(false, false, "lane1"), 0, true, 0, -1},
        {"no lane named", tooled_lane(), head(true, true, nullptr), 0, true, 0, -1},
        {"unknown lane named", tooled_lane(), head(true, true, "lane9"), 0, true, 0, -1},
        {"head names another lane", tooled_lane(), head(true, true, "lane2"), 0, true, 0, 1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AfcPerSlotLoadedHelper afc;
        afc.feed_stepper("lane1", row.lane1);
        for (const char* lane : {"lane2", "lane3", "lane4"}) {
            afc.feed_stepper(lane, idle_lane());
        }
        if (!row.extruder.is_null()) {
            nlohmann::json params;
            params["AFC_extruder extruder"] = row.extruder;
            afc.feed(params);
        }
        afc.force_aggregate(row.current_slot, row.filament_loaded);
        for (int slot : {-1, 0, 1, 2, 3, 99}) {
            CAPTURE(slot);
            // -1 marks "no lane" in a row, and slot -1 itself answers false.
            CHECK(afc.slot_is_actively_loaded(slot) == (slot >= 0 && slot == row.loaded_slot));
            CHECK(afc.slot_has_filament_at_toolhead(slot) == (slot >= 0 && slot == row.head_slot));
        }
    }
}

// slot_has_filament_at_toolhead — the extruder sensors, attributed by lane

// Which lane each head holds (prestonbrown/helixscreen#1811)

TEST_CASE("AFC topology marks the lane seated in each head, mounted or parked",
          "[ams][afc][ams-topology][seated-lane]") {
    // lane1 feeds extruder directly; lanes 2-4 feed extruder1 through a hub.
    // extruder is mounted on lane1, and the parked extruder1 holds lane3.
    AfcPerSlotLoadedHelper afc;
    auto on = [](nlohmann::json lane, const char* extruder) {
        lane["extruder"] = extruder;
        return lane;
    };
    afc.feed_stepper("lane1", on(tooled_lane(), "extruder"));
    afc.feed_stepper("lane2", on(idle_lane(), "extruder1"));
    afc.feed_stepper("lane3", on(tooled_lane(), "extruder1"));
    afc.feed_stepper("lane4", on(hub_loaded_lane(), "extruder1"));

    auto topo = helix::build_ams_topology(&afc);
    REQUIRE(topo.has_value());
    REQUIRE(topo->tool_extruder ==
            std::vector<std::string>{"extruder", "extruder1", "extruder1", "extruder1"});
    CHECK(topo->tool_seated == std::vector<bool>{true, false, true, false});

    SECTION("a lane leaving its head leaves the head holding nothing") {
        afc.feed_stepper("lane3", on(idle_lane(), "extruder1"));
        topo = helix::build_ams_topology(&afc);
        REQUIRE(topo.has_value());
        CHECK(topo->tool_seated == std::vector<bool>{true, false, false, false});
    }
}
