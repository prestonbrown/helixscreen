// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Which way a lane's spool turns and how fast is decided from plain inputs; a
// spool canvas shows that rotation by stepping its vents through phases.

#include "ui_spool_canvas.h"

#include "../lvgl_ui_test_fixture.h"
#include "spool_spin.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using namespace helix::ui;

namespace {

SpoolSpinInput printing_lane(int lane) {
    SpoolSpinInput in;
    in.lane = lane;
    in.current_slot = lane;
    in.printing = true;
    in.lane_active_loaded = true;
    in.animations_enabled = true;
    return in;
}

SpoolSpinInput moving(int lane, int current, int target, AmsAction action) {
    SpoolSpinInput in;
    in.lane = lane;
    in.current_slot = current;
    in.target_slot = target;
    in.action = action;
    in.animations_enabled = true;
    return in;
}

} // namespace

TEST_CASE("spool spin: which lane turns, which way", "[spool_spin][ace_motion]") {
    const SpoolSpin feed{1, 73};
    const SpoolSpin load{1, spool_spin_step_ms(kSpoolSpinLoadFeedMmS)};
    const SpoolSpin unload{-1, load.step_ms};
    const SpoolSpin still{};
    using Motion = helix::LaneMotion;
    const auto with_motion = [](SpoolSpinInput in, Motion motion) {
        in.motion_lane = 3;
        in.motion = motion;
        return in;
    };
    auto unloaded = printing_lane(2);
    unloaded.lane_active_loaded = false;
    auto paused = printing_lane(2);
    paused.printing = false;
    auto heating = printing_lane(2);
    heating.action = AmsAction::HEATING;
    auto load_in_print = moving(3, 1, 3, AmsAction::LOADING);
    load_in_print.printing = true;
    load_in_print.lane_active_loaded = true;
    const auto eject = [&](int lane) {
        auto in = with_motion(moving(lane, 0, -1, AmsAction::UNLOADING), Motion::TowardUnit);
        in.hidden_operation = true;
        return in;
    };
    auto anims_off = moving(0, 0, -1, AmsAction::LOADING);
    anims_off.animations_enabled = false;
    auto slow_board = printing_lane(0);
    slow_board.reduced_effects = true;

    struct Row {
        const char* what;
        SpoolSpinInput in;
        SpoolSpin want;
    };
    const Row rows[] = {
        {"the printing lane", printing_lane(2), feed},
        {"a lane not loaded", unloaded, still},
        {"not printing", paused, still},
        // Mid-print toolchange work stops the extruder for the print's own lane.
        {"heating mid-print", heating, still},
        {"loading the target", moving(3, 1, 3, AmsAction::LOADING), load},
        {"loading another lane", moving(1, 1, 3, AmsAction::LOADING), still},
        {"a load with no target is the current lane's", moving(1, 1, -1, AmsAction::LOADING), load},
        {"and no other's", moving(2, 1, -1, AmsAction::LOADING), still},
        {"unloading the current lane", moving(1, 1, 3, AmsAction::UNLOADING), unload},
        {"unloading, the target lane", moving(3, 1, 3, AmsAction::UNLOADING), still},
        {"a load wins over the print's slow turn", load_in_print, load},
        {"staged while idle", with_motion(moving(3, 0, -1, AmsAction::IDLE), Motion::TowardHub),
         load},
        {"not the staged lane", with_motion(moving(0, 0, -1, AmsAction::IDLE), Motion::TowardHub),
         still},
        // An eject reads as an unload, but the ejected lane winds back, not the loaded one.
        {"the ejected lane", eject(3), unload},
        {"the loaded lane during an eject", eject(0), still},
        {"lane 1 loading as 3 stages",
         with_motion(moving(1, 0, 1, AmsAction::LOADING), Motion::TowardHub), load},
        {"lane 3 staging as 1 loads",
         with_motion(moving(3, 0, 1, AmsAction::LOADING), Motion::TowardHub), load},
        {"a printing lane while another stages", with_motion(printing_lane(1), Motion::TowardHub),
         feed},
        {"idle", moving(1, 1, 1, AmsAction::IDLE), still},
        {"selecting", moving(1, 1, 1, AmsAction::SELECTING), still},
        {"heating", moving(1, 1, 1, AmsAction::HEATING), still},
        {"cutting", moving(1, 1, 1, AmsAction::CUTTING), still},
        {"purging", moving(1, 1, 1, AmsAction::PURGING), still},
        {"error", moving(1, 1, 1, AmsAction::ERROR), still},
        {"animations off", anims_off, still},
        {"a slow board", slow_board, still},
    };
    for (const Row& r : rows) {
        INFO(r.what);
        CHECK(decide_spool_spin(r.in) == r.want);
    }
}

namespace {

std::vector<uint8_t> buffer_of(lv_obj_t* canvas) {
    const lv_draw_buf_t* buf = lv_canvas_get_draw_buf(canvas);
    REQUIRE(buf != nullptr);
    return {buf->data, buf->data + buf->data_size};
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "spool canvas: a spin moves the vents, stopping holds them",
                 "[spool_spin][ui]") {
    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), 64);
    REQUIRE(canvas != nullptr);
    ui_spool_canvas_set_color(canvas, lv_color_hex(0xCC2020));
    lv_obj_update_layout(canvas);
    process_lvgl(10);
    const auto rest = buffer_of(canvas);

    spool_canvas_set_spin(canvas, SpoolSpin{1, 40});
    process_lvgl(200);
    const auto moved = buffer_of(canvas);
    const bool same = moved == rest;
    CHECK_FALSE(same);

    spool_canvas_set_spin(canvas, SpoolSpin{});
    const auto stopped = buffer_of(canvas);
    process_lvgl(200);
    const bool held = buffer_of(canvas) == stopped;
    CHECK(held);

    // A running spin dies with its widget; the next ticks must find nothing to run.
    spool_canvas_set_spin(canvas, SpoolSpin{-1, 40});
    lv_obj_delete(canvas);
    process_lvgl(200);
}
