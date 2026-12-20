// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_toolchanger_lane_scan.cpp
 * @brief The lane scan never elects a current lane on a machine with a carriage (#2359).
 *
 * The rig: four lanes direct to T0-T3 on extruder..extruder3, each lane seated in
 * its own head (tool_loaded true on all four), klipper-toolchanger tools, and an
 * AFC.current_load that is null. Which head is mounted is the carriage's to say:
 * the scan's "first LOADED lane" is always a low lane whatever is on the shuttle.
 */

#include "ams_backend_afc.h"
#include "ams_types.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr int kHeads = 4;

std::string rig_lane(int i) {
    return "lane" + std::to_string(i + 1);
}

std::string rig_head(int i) {
    return i == 0 ? "extruder" : "extruder" + std::to_string(i);
}

/// A full frame: every lane seated in its own head, nothing on the shuttle.
nlohmann::json carriage_frame(int heads, const std::string& tc_status, int tool_number) {
    nlohmann::json s;
    s["AFC"] = {{"current_load", nullptr}, {"current_lane", nullptr}, {"current_state", "Idle"}};
    const std::string unit = heads > 1 ? "Toolchanger Tools" : "Box_Turtle Turtle_1";
    s["AFC"]["units"] = nlohmann::json::array({unit});
    s["AFC"]["lanes"] = nlohmann::json::array();
    s["AFC"]["extruders"] = nlohmann::json::array();
    for (int i = 0; i < kHeads; ++i) {
        s["AFC"]["lanes"].push_back(rig_lane(i));
        const std::string head = heads > 1 ? rig_head(i) : "extruder";
        if (i < heads) {
            s["AFC"]["extruders"].push_back(rig_head(i));
        }
        s["AFC_lane " + rig_lane(i)] = {{"name", rig_lane(i)}, {"extruder", head},
                                        {"hub", "direct"},     {"map", "T" + std::to_string(i)},
                                        {"tool_loaded", true}, {"prep", true},
                                        {"load", true}};
    }
    s[heads > 1 ? "AFC_Toolchanger Tools" : "AFC_BoxTurtle Turtle_1"] = {
        {"lanes", s["AFC"]["lanes"]}, {"extruders", s["AFC"]["extruders"]}};
    for (int i = 0; i < heads; ++i) {
        s["AFC_extruder " + rig_head(i)] = {
            {"lane_loaded", rig_lane(i)}, {"on_shuttle", false}, {"lanes", {rig_lane(i)}}};
    }
    if (heads > 1) {
        s["toolchanger"] = {{"status", tc_status}, {"tool_number", tool_number}};
    }
    return s;
}

nlohmann::json on_shuttle(nlohmann::json frame, int head) {
    frame["AFC_extruder " + rig_head(head)]["on_shuttle"] = true;
    return frame;
}

/// A frame that touches one lane and nothing else, as AFC sends every ~10 s.
nlohmann::json lane_only_frame(int lane) {
    return {{"AFC_lane " + rig_lane(lane), {{"tool_loaded", true}}}};
}

} // namespace

namespace helix {

class AfcLaneScanHelper : public AmsBackendAfc {
  public:
    AfcLaneScanHelper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> lanes;
        for (int i = 0; i < kHeads; ++i) {
            lanes.push_back(rig_lane(i));
        }
        set_discovered_lanes(lanes, {});
    }

    void feed(const nlohmann::json& status) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({status, 0.0});
        handle_status_update(notification);
    }

    /// The first frames create the slots; lane data parsed before they exist is lost.
    void settle(const nlohmann::json& status) {
        for (int i = 0; i < 3; ++i) {
            feed(status);
        }
    }
};

} // namespace helix

TEST_CASE("AFC carriage: a lane frame after a restart elects no lane while nothing is mounted",
          "[ams][afc][2359][toolchanger]") {
    for (const char* status : {"uninitialized", "initializing"}) {
        DYNAMIC_SECTION("toolchanger status " << status) {
            AfcLaneScanHelper afc;
            afc.settle(carriage_frame(kHeads, status, -1));
            afc.feed(lane_only_frame(0));
            afc.feed(lane_only_frame(1));

            const AmsSystemInfo info = afc.get_system_info();
            CHECK(info.current_slot == -1);
            CHECK_FALSE(info.filament_loaded);
        }
    }
}

TEST_CASE("AFC carriage: a restart does not hide the head on the shuttle",
          "[ams][afc][2359][toolchanger]") {
    AfcLaneScanHelper afc;
    afc.settle(on_shuttle(carriage_frame(kHeads, "initializing", -1), 2));
    afc.feed(lane_only_frame(0));

    const AmsSystemInfo info = afc.get_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.filament_loaded);
}

TEST_CASE("AFC carriage: no lane is elected while a swap is in flight",
          "[ams][afc][2359][toolchanger]") {
    AfcLaneScanHelper afc;
    afc.settle(carriage_frame(kHeads, "ready", -1));
    REQUIRE(afc.get_system_info().current_slot == -1);

    // Klipper has advanced tool_number to the tool being swapped, and the lanes
    // all read seated. Neither the first lane nor that tool's lane is on the shuttle.
    afc.feed(carriage_frame(kHeads, "changing", 1));
    {
        const AmsSystemInfo info = afc.get_system_info();
        CHECK(info.current_slot == -1);
        CHECK_FALSE(info.filament_loaded);
    }

    afc.feed(lane_only_frame(0));
    const AmsSystemInfo info = afc.get_system_info();
    CHECK(info.current_slot == -1);
    CHECK_FALSE(info.filament_loaded);
}

TEST_CASE("AFC carriage: a lane frame with T3 mounted changes nothing",
          "[ams][afc][2359][toolchanger]") {
    AfcLaneScanHelper afc;
    afc.settle(on_shuttle(carriage_frame(kHeads, "ready", 3), 3));
    REQUIRE(afc.get_system_info().current_slot == 3);

    afc.feed(lane_only_frame(0));
    afc.feed(lane_only_frame(1));

    const AmsSystemInfo info = afc.get_system_info();
    CHECK(info.current_slot == 3);
    CHECK(info.filament_loaded);
}

TEST_CASE("AFC carriage: an error status keeps the head that was mounted",
          "[ams][afc][2359][toolchanger]") {
    AfcLaneScanHelper afc;
    afc.settle(on_shuttle(carriage_frame(kHeads, "ready", 1), 1));
    REQUIRE(afc.get_system_info().current_slot == 1);

    afc.feed(on_shuttle(carriage_frame(kHeads, "error", 1), 1));
    afc.feed(lane_only_frame(0));

    CHECK(afc.get_system_info().current_slot == 1);
}

TEST_CASE("AFC single extruder: the lane scan still picks the loaded lane", "[ams][afc][2359]") {
    AfcLaneScanHelper afc;
    nlohmann::json frame = carriage_frame(1, "", -1);
    for (int i = 0; i < kHeads; ++i) {
        frame["AFC_lane " + rig_lane(i)]["tool_loaded"] = (i == 2);
        frame["AFC_lane " + rig_lane(i)]["load"] = (i == 2);
        frame["AFC_lane " + rig_lane(i)]["prep"] = (i == 2);
    }
    afc.settle(frame);
    afc.feed({{"AFC_lane lane3", {{"tool_loaded", true}}}});

    const AmsSystemInfo info = afc.get_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.filament_loaded);
}
