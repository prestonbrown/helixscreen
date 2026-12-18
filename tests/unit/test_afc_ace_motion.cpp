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
#include "ams_step_model.h"
#include "misc/lv_timer_private.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/registered_backend.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

class AfcMotionHelper : public AmsBackendAfc {
  public:
    explicit AfcMotionHelper(const std::vector<std::string>& names)
        : AmsBackendAfc(nullptr, nullptr) {
        // start()'s discovery bootstrap: the lanes exist before the first status frame.
        set_discovered_lanes(names, {});
        AfcTestAccess::initialize_slots(*this, names);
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

    // An AFC lane's drive: an eject retracts, HUB Loading feeds, a busy ACE on the lane's slot
    // feeds or rewinds, a lane motor staging a spool just inserted feeds.
    CHECK(afc::lane_drive("Loaded", false, feeding, 0) == LaneDrive::Feeding);
    CHECK(afc::lane_drive("Ejecting", false, std::nullopt, 0) == LaneDrive::Retracting);
    CHECK(afc::lane_drive("HUB Loading", false, std::nullopt, 0) == LaneDrive::Feeding);
    CHECK(afc::lane_drive("None", false, afc::parse_ace_action("rollback(slot 0)"), 0) ==
          LaneDrive::Retracting);
    CHECK(afc::lane_drive("Loaded", true, std::nullopt, -1) == LaneDrive::Feeding);
    // Another slot's action is not this lane's.
    CHECK(afc::lane_drive("Loaded", false, feeding, 1) == LaneDrive::Idle);

    // The shared rule: a drive moves filament only along a lane that holds some, so a unit
    // rewinding an empty slot moves no lane.
    CHECK(lane_motion_for(LaneDrive::Feeding, true) == LaneMotion::TowardHub);
    CHECK(lane_motion_for(LaneDrive::Retracting, true) == LaneMotion::TowardUnit);
    CHECK(lane_motion_for(LaneDrive::Retracting, false) == LaneMotion::None);
    CHECK(lane_motion_for(LaneDrive::Idle, true) == LaneMotion::None);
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
    // The status and the action can arrive in separate deltas.
    afc.feed({{"AFC_ACE Ace_1", {{"ace_status", "busy"}, {"ace_action", ""}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);
    afc.feed({{"AFC_ACE Ace_1", {{"ace_action", "feeding(slot 0)"}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::TowardHub);
    afc.feed({{"AFC_ACE Ace_1", {{"ace_status", "ready"}}}});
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

TEST_CASE_METHOD(LVGLTestFixture, "AFC Box Turtle: a lane motor staging or ejecting reports it",
                 "[afc][ace_motion][ams]") {
    helix::test::RegisteredBackend<AfcMotionHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcMotionHelper& afc = *reg;
    afc.feed({{"AFC",
               {{"units", {"Box_Turtle Turtle_1"}},
                {"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                {"current_state", "Idle"}}},
              {"AFC_BoxTurtle Turtle_1",
               {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                {"extruders", {"extruder"}},
                {"hubs", {"Turtle_1"}},
                {"buffers", nlohmann::json::array()}}},
              {"AFC_stepper lane1", {{"prep", false}, {"load", false}, {"status", "None"}}},
              {"AFC_stepper lane2", {{"prep", false}, {"load", false}, {"status", "None"}}},
              {"AFC_stepper lane3", {{"prep", true}, {"load", false}, {"status", "Ready"}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);
    // Prepped before we connected: nothing is moving it now.
    CHECK(afc.get_slot_info(2).motion == LaneMotion::None);

    // A spool pushed in: the prep sensor comes up and the lane motor drives it to the load
    // sensor, AFC saying nothing else about the move.
    afc.feed({{"AFC_stepper lane1", {{"prep", true}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::TowardHub);
    afc.feed({{"AFC_stepper lane1", {{"load", true}, {"status", "Loaded"}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);
    // A staging that failed stops: AFC puts the lane in error.
    afc.feed({{"AFC_stepper lane2", {{"prep", true}, {"load", false}, {"status", "Error"}}}});
    CHECK(afc.get_slot_info(1).motion == LaneMotion::None);

    // HUB_LOAD feeds the lane to the hub; LANE_UNLOAD winds it back.
    afc.feed({{"AFC_stepper lane1", {{"status", "HUB Loading"}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::TowardHub);
    afc.feed({{"AFC", {{"current_state", "Ejecting"}}},
              {"AFC_stepper lane1", {{"status", "Ejecting"}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::TowardUnit);
    // An eject that stopped short leaves the lane Ejecting with AFC idle: nothing winds it.
    afc.feed({{"AFC", {{"current_state", "Idle"}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);
    afc.feed({{"AFC_stepper lane1", {{"status", "None"}, {"prep", false}, {"load", false}}}});
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);
}

namespace {
/// Moves @p lane's prep rise @p ago into the past, as if that much time had gone by.
void prep_rose_ago(AfcMotionHelper& afc, const char* lane, std::chrono::milliseconds ago) {
    std::lock_guard<std::mutex> lock(AfcTestAccess::mutex(afc));
    auto& sensors = AfcTestAccess::lane_sensors(afc).at(lane);
    REQUIRE(sensors.prep_since);
    sensors.prep_since = std::chrono::steady_clock::now() - ago;
}

/// The staging one-shot's period, 0 when none is armed.
uint32_t staging_timer_ms(AfcMotionHelper& afc) {
    helix::ui::UpdateQueue::instance().drain();
    lv_timer_t* t = AfcTestAccess::prep_staging_timer(afc);
    return t ? t->period : 0;
}

void boxturtle_lanes(AfcMotionHelper& afc) {
    afc.feed({{"AFC",
               {{"units", {"Box_Turtle Turtle_1"}},
                {"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                {"current_state", "Idle"}}},
              {"AFC_BoxTurtle Turtle_1",
               {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                {"extruders", {"extruder"}},
                {"hubs", {"Turtle_1"}},
                {"buffers", nlohmann::json::array()}}},
              {"AFC_stepper lane1", {{"prep", false}, {"load", false}, {"status", "None"}}},
              {"AFC_stepper lane2", {{"prep", false}, {"load", false}, {"status", "None"}}},
              {"AFC_stepper lane3", {{"prep", true}, {"load", false}, {"status", "None"}}}});
}
} // namespace

// A lane motor's staging that never reaches the load sensor stops showing when its own window
// (kPrepStagingWindow, from its prep rise) ends, whatever another lane started since.
TEST_CASE_METHOD(LVGLTestFixture, "AFC Box Turtle: each lane's staging ends with its own window",
                 "[afc][ace_motion][ams]") {
    using std::chrono::milliseconds;
    helix::test::RegisteredBackend<AfcMotionHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcMotionHelper& afc = *reg;
    boxturtle_lanes(afc);
    const auto window = AfcTestAccess::prep_staging_window(afc);

    afc.feed({{"AFC_stepper lane1", {{"prep", true}}}});
    REQUIRE(afc.get_slot_info(0).motion == LaneMotion::TowardHub);
    CHECK(staging_timer_ms(afc) >= window.count());

    // Lane 2 rises with 5 s left of lane 1's window: the one-shot keeps lane 1's end.
    prep_rose_ago(afc, "lane1", window - milliseconds(5000));
    afc.feed({{"AFC_stepper lane2", {{"prep", true}}}});
    REQUIRE(afc.get_slot_info(1).motion == LaneMotion::TowardHub);
    const uint32_t first = staging_timer_ms(afc);
    CHECK(first >= 4800);
    CHECK(first <= 5200);

    // Lane 1's window ends: it stops, lane 2 goes on, and the one-shot turns to lane 2's end.
    prep_rose_ago(afc, "lane1", window + milliseconds(100));
    prep_rose_ago(afc, "lane2", window - milliseconds(3000));
    process_lvgl(static_cast<int>(first) + 50);
    CHECK(afc.get_slot_info(0).motion == LaneMotion::None);
    CHECK(afc.get_slot_info(1).motion == LaneMotion::TowardHub);
    const uint32_t second = staging_timer_ms(afc);
    CHECK(second >= 2800);
    CHECK(second <= 3200);

    prep_rose_ago(afc, "lane2", window + milliseconds(100));
    process_lvgl(static_cast<int>(second) + 50);
    CHECK(afc.get_slot_info(1).motion == LaneMotion::None);
    CHECK(staging_timer_ms(afc) == 0);
}

// Lanes set up again (a new lane list) state their sensors as they stand: a prep already up
// is no spool being staged.
TEST_CASE_METHOD(LVGLTestFixture, "AFC Box Turtle: lanes set up again read their prep as standing",
                 "[afc][ace_motion][ams]") {
    helix::test::RegisteredBackend<AfcMotionHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcMotionHelper& afc = *reg;
    boxturtle_lanes(afc);
    {
        std::lock_guard<std::mutex> lock(AfcTestAccess::mutex(afc));
        AfcTestAccess::initialize_slots(
            afc, std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"});
    }
    afc.feed({{"AFC_stepper lane3", {{"prep", true}, {"load", false}, {"status", "None"}}}});
    CHECK(afc.get_slot_info(2).motion == LaneMotion::None);
}

// LANE_UNLOAD from the console: AFC reports Ejecting, which reads as an unload, while lane 4
// winds back to the unit and lane 1 stays in the toolhead.
TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC eject on its own: no heat-first step bar; the card shows the ejected lane",
                 "[afc][ace_motion][ams][eject]") {
    helix::test::RegisteredBackend<AfcMotionHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcMotionHelper& afc = *reg;
    const auto lane = [](const char* status, bool tooled, const char* color) {
        return nlohmann::json{{"prep", true},          {"load", true},      {"status", status},
                              {"tool_loaded", tooled}, {"material", "PLA"}, {"color", color}};
    };
    afc.feed({{"AFC",
               {{"units", {"Box_Turtle Turtle_1"}},
                {"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                {"current_load", "lane1"},
                {"current_state", "Idle"}}},
              {"AFC_BoxTurtle Turtle_1",
               {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                {"extruders", {"extruder"}},
                {"hubs", {"Turtle_1"}},
                {"buffers", nlohmann::json::array()}}},
              {"AFC_stepper lane1", lane("Tooled", true, "#FF0000")},
              {"AFC_stepper lane4", lane("Loaded", false, "#0000FF")}});
    AmsState& ams = AmsState::instance();
    const auto card_color = [&] {
        ams.sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
        return static_cast<uint32_t>(lv_subject_get_int(ams.get_current_color_subject())) &
               0xFFFFFF;
    };
    REQUIRE(card_color() == 0xFF0000);

    afc.feed({{"AFC", {{"current_state", "Ejecting"}}},
              {"AFC_stepper lane4", {{"status", "Ejecting"}}}});
    const AmsSystemInfo info = afc.get_system_info();
    REQUIRE(info.operation_working_slot == 3);
    CHECK(info.hidden_operation);
    CHECK(operation_step_model(afc, StepOperationType::UNLOAD).suppressed);
    CHECK(card_color() == 0x0000FF);

    // Ejected: the card is the toolhead's again.
    afc.feed({{"AFC", {{"current_state", "Idle"}}},
              {"AFC_stepper lane4", {{"status", "None"}, {"prep", false}, {"load", false}}}});
    CHECK_FALSE(afc.get_system_info().hidden_operation);
    CHECK(card_color() == 0xFF0000);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a lane the unit moves on its own streams along its run",
                 "[filament-path][ace_motion]") {
    const auto topology = GENERATE(helix::PathTopology::HUB, helix::PathTopology::PARALLEL,
                                   helix::PathTopology::MIXED);
    CAPTURE(static_cast<int>(topology));
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, 400, 400);
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(topology));
    lv_obj_update_layout(test_screen());
    process_lvgl(50);
    auto* d = helix::ui::fpath::get_data(w);
    REQUIRE(d);
    // No operation runs: nothing streams.
    REQUIRE_FALSE(helix::ui::fpath::flow_visible(*d));
    lv_draw_buf_t* still = lv_snapshot_take(w, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(still != nullptr);

    ui_filament_path_canvas_set_lane_motion(w, 1, static_cast<int>(LaneMotion::TowardHub));
    process_lvgl(50);
    CHECK(helix::ui::fpath::flow_visible(*d));
    CHECK_FALSE(helix::ui::fpath::stream_flows(*d));
    CHECK(d->anim.lane_motion_slot == 1);
    CHECK_FALSE(d->anim.lane_motion_back);
    // The lane's own run is what streams, and its chevrons are drawn.
    CHECK(d->path_cache.motion_path.count > 0);
    lv_draw_buf_t* moving = lv_snapshot_take(w, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(moving != nullptr);
    REQUIRE(moving->data_size == still->data_size);
    // What changed lies along lane 1's run, inside its box (with room for the chevrons).
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    const auto grow = [&](float x, float y, float r) {
        x0 = std::min(x0, x - r);
        y0 = std::min(y0, y - r);
        x1 = std::max(x1, x + r);
        y1 = std::max(y1, y + r);
    };
    for (int i = 0; i < d->path_cache.motion_path.count; ++i) {
        const auto& seg = d->path_cache.motion_path.segs[i];
        if (seg.type == helix::ui::pathgeo::PathSeg::ARC) {
            grow(seg.center.x, seg.center.y, seg.radius);
        } else {
            grow(seg.p0.x, seg.p0.y, 0);
            grow(seg.p1.x, seg.p1.y, 0);
        }
    }
    const float margin = 10.0f;
    const int32_t ext = ((int32_t)still->header.w - lv_obj_get_width(w)) / 2;
    REQUIRE(ext == ((int32_t)still->header.h - lv_obj_get_height(w)) / 2);
    int changed = 0, outside = 0;
    for (int32_t y = 0; y < (int32_t)still->header.h; ++y)
        for (int32_t x = 0; x < (int32_t)still->header.w; ++x) {
            if (std::memcmp(lv_draw_buf_goto_xy(still, x, y), lv_draw_buf_goto_xy(moving, x, y),
                            4) == 0)
                continue;
            ++changed;
            // The snapshot reaches the canvas's extra draw area round it; the run is cached
            // where the canvas stood when it was painted.
            const float sx = (float)(x - ext + d->path_cache.origin.x);
            const float sy = (float)(y - ext + d->path_cache.origin.y);
            if (sx < x0 - margin || sx > x1 + margin || sy < y0 - margin || sy > y1 + margin)
                ++outside;
        }
    CHECK(changed > 0);
    CHECK(outside == 0);
    // And that run is lane 1's: it starts in lane 1's column, clear of its neighbors'.
    const helix::ui::fpath::BaseGeometry g = helix::ui::fpath::compute_base_geometry(w, d);
    REQUIRE(d->path_cache.motion_path.count > 0);
    const float start_x = d->path_cache.motion_path.segs[0].p0.x;
    CAPTURE(start_x, g.slot_x[0], g.slot_x[1], g.slot_x[2]);
    CHECK(std::abs(start_x - (float)g.slot_x[1]) < std::abs(start_x - (float)g.slot_x[0]));
    CHECK(std::abs(start_x - (float)g.slot_x[1]) < std::abs(start_x - (float)g.slot_x[2]));
    lv_draw_buf_destroy(moving);
    lv_draw_buf_destroy(still);

    ui_filament_path_canvas_set_lane_motion(w, 1, static_cast<int>(LaneMotion::TowardUnit));
    CHECK(d->anim.lane_motion_back);

    ui_filament_path_canvas_set_lane_motion(w, -1, static_cast<int>(LaneMotion::None));
    process_lvgl(50);
    CHECK_FALSE(helix::ui::fpath::flow_visible(*d));
    lv_obj_delete(w);
}
