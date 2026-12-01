// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_ace_motion.cpp
 * @brief Filament an ACE run through AFC moves on its own (staging, an eject) reaches each
 *        lane's LaneMotion, and the path canvas streams along the moving lane.
 */

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "test_helpers/registered_backend.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

class AfcMotionHelper : public AmsBackendAfc {
  public:
    explicit AfcMotionHelper(const std::vector<std::string>& names)
        : AmsBackendAfc(nullptr, nullptr) {
        set_discovered_lanes(names, {});
    }

    void feed(const nlohmann::json& params) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }
};

} // namespace helix

TEST_CASE("AFC ACE action: which way filament moves along a lane on its own", "[afc][ace_motion]") {
    const auto feeding = afc::parse_ace_action("feeding(slot 0)");
    REQUIRE(feeding.has_value());
    CHECK(feeding->verb == "feeding");
    CHECK(feeding->slot == 0);
    CHECK(afc::parse_ace_action("rollback(slot 3)")->slot == 3);
    CHECK(afc::parse_ace_action("preload")->slot == -1);
    CHECK_FALSE(afc::parse_ace_action("").has_value());

    // A busy ACE feeding a lane that holds filament moves it toward the hub; rewinding one being
    // ejected draws it back; rewinding an empty slot moves nothing along a lane.
    CHECK(afc::lane_motion(false, true, feeding, 0) == LaneMotion::TowardHub);
    CHECK(afc::lane_motion(true, true, afc::parse_ace_action("rollback(slot 0)"), 0) ==
          LaneMotion::TowardUnit);
    CHECK(afc::lane_motion(false, false, afc::parse_ace_action("rollback(slot 0)"), 0) ==
          LaneMotion::None);
    // Another slot's action is not this lane's; an eject draws back whatever the ACE does.
    CHECK(afc::lane_motion(false, true, feeding, 1) == LaneMotion::None);
    CHECK(afc::lane_motion(true, false, std::nullopt, 0) == LaneMotion::TowardUnit);
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: a lane the ACE moves reports its motion",
                 "[afc][ace_motion][ams]") {
    helix::test::RegisteredBackend<AfcMotionHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcMotionHelper& afc = *reg;
    const auto unit = [](const char* status, const char* action) {
        return nlohmann::json{{"AFC_ACE Ace_1",
                               {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                                {"extruders", {"extruder"}},
                                {"hubs", {"Ace_1"}},
                                {"buffers", nlohmann::json::array()},
                                {"ace_status", status},
                                {"ace_action", action}}}};
    };
    nlohmann::json first = unit("ready", "");
    first["AFC"] = {{"units", {"ACE Ace_1"}}, {"current_state", "Idle"}};
    afc.feed(first);
    // lane1 holds a spool pushed in (prep only); lane4's slot is empty.
    afc.feed(
        {{"AFC_lane lane1", {{"lane", 1}, {"prep", true}, {"load", false}, {"status", "Loaded"}}},
         {"AFC_lane lane4", {{"lane", 4}, {"prep", false}, {"load", false}, {"status", "None"}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);

    // Staging: the ACE feeds lane1's slot toward the hub, and stops.
    afc.feed(unit("busy", "feeding(slot 0)"));
    CHECK(afc.get_slot_info(0).motion == LaneMotion::TowardHub);
    afc.feed(unit("ready", ""));
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);

    // The firmware rewinding the empty slot moves nothing along lane4.
    afc.feed(unit("busy", "rollback(slot 3)"));
    CHECK(afc.get_slot_info(3).motion == LaneMotion::None);
    afc.feed(unit("ready", ""));

    // An eject run from the console: AFC marks lane1 Ejecting, the ACE winds it back, and
    // lane1 is the lane the operation works.
    afc.feed({{"AFC", {{"current_state", "Ejecting"}}},
              {"AFC_lane lane1", {{"status", "Ejecting"}, {"load", true}}}});
    afc.feed(unit("busy", "rollback(slot 0)"));
    CHECK(afc.get_slot_info(0).motion == LaneMotion::TowardUnit);
    CHECK(afc.get_system_info().operation_working_slot == 0);
    afc.feed({{"AFC", {{"current_state", "Idle"}}}});
    afc.feed({{"AFC_lane lane1", {{"status", "None"}, {"load", false}}}});
    afc.feed(unit("ready", ""));
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a lane the unit moves on its own streams along its run",
                 "[filament-path][ace_motion]") {
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, 400, 400);
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::HUB));
    lv_obj_update_layout(test_screen());
    process_lvgl(50);
    auto* d = helix::ui::fpath::get_data(w);
    REQUIRE(d);
    // No operation runs: nothing streams.
    REQUIRE_FALSE(helix::ui::fpath::flow_visible(*d));

    ui_filament_path_canvas_set_lane_motion(w, 1, static_cast<int>(LaneMotion::TowardHub));
    process_lvgl(50);
    CHECK(helix::ui::fpath::flow_visible(*d));
    CHECK_FALSE(helix::ui::fpath::stream_flows(*d));
    CHECK(d->anim.lane_motion_slot == 1);
    CHECK_FALSE(d->anim.lane_motion_back);
    // The lane's own run to the hub inlet is what streams.
    CHECK(d->path_cache.motion_path.count > 0);

    ui_filament_path_canvas_set_lane_motion(w, 1, static_cast<int>(LaneMotion::TowardUnit));
    CHECK(d->anim.lane_motion_back);

    ui_filament_path_canvas_set_lane_motion(w, -1, static_cast<int>(LaneMotion::None));
    process_lvgl(50);
    CHECK_FALSE(helix::ui::fpath::flow_visible(*d));
    lv_obj_delete(w);
}
