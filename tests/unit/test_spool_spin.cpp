// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Which way a lane's spool turns and how fast is decided from plain inputs; a
// spool canvas shows that rotation by stepping its vents through phases.

#include "ui_spool_canvas.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "spool_spin.h"
#include "spool_vents.h"

#include <cmath>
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

constexpr SpoolSpin kStill{};

/// Seconds per whole turn at @p spin's pace.
float turn_s(const SpoolSpin& spin) {
    return static_cast<float>(spin.step_ms) * kSpoolSpinPhasesPerTurn / 1000.0f;
}

/// A feed fast enough to clear the floor and slow enough to stay under the cap.
constexpr float kMidFeedMmS = 200.0f;

} // namespace

TEST_CASE("spool spin: a feeding spool turns at least once per floor period", "[spool_spin]") {
    // A real spool at print flow turns once in minutes; the drawn one never slower than the floor.
    for (float feed : {0.0f, 0.5f, 4.0f, 20.0f}) {
        CAPTURE(feed);
        CHECK(turn_s(SpoolSpin{1, spool_spin_step_ms(feed)}) <=
              Catch::Approx(kSpoolSpinFloorTurnS).margin(0.03f));
    }
    CHECK(spool_spin_step_ms(0.0f) == 73); // 3.5 s a turn over 48 phases
}

TEST_CASE("spool spin: a fast feed is capped so the vents never strobe", "[spool_spin]") {
    for (float feed : {600.0f, 2000.0f, 1e6f}) {
        CAPTURE(feed);
        CHECK(turn_s(SpoolSpin{1, spool_spin_step_ms(feed)}) >=
              Catch::Approx(kSpoolSpinCapTurnS).margin(0.03f));
    }
}

TEST_CASE("spool spin: between floor and cap a spool turns the multiplier faster than real",
          "[spool_spin]") {
    const float real_turn_s = 2.0f * 3.14159265f * kSpoolSpinWoundRadiusMm / kMidFeedMmS;
    const float drawn = turn_s(SpoolSpin{1, spool_spin_step_ms(kMidFeedMmS)});
    REQUIRE(drawn < kSpoolSpinFloorTurnS);
    REQUIRE(drawn > kSpoolSpinCapTurnS);
    CHECK(drawn == Catch::Approx(real_turn_s / kSpoolSpinVisualMultiplier).margin(0.03f));
    // 200 mm/s off an 80 mm radius is 2.51 s a real turn; drawn twice as fast, 26 ms a phase.
    CHECK(spool_spin_step_ms(kMidFeedMmS) == 26);
}

TEST_CASE("spool spin: a printing lane turns at the shared rule's pace for its flow",
          "[spool_spin]") {
    auto in = printing_lane(2);
    CHECK(decide_spool_spin(in) == SpoolSpin{1, spool_spin_step_ms(0.0f)});
    in.extruder_velocity_centimm = 400; // 4 mm/s, a typical print
    CHECK(decide_spool_spin(in) == SpoolSpin{1, spool_spin_step_ms(4.0f)});
    in.extruder_velocity_centimm = 20000;
    CHECK(decide_spool_spin(in) == SpoolSpin{1, spool_spin_step_ms(200.0f)});
    // A retract reads negative: the spool keeps its slowest forward pace rather than twitching.
    in.extruder_velocity_centimm = -2500;
    CHECK(decide_spool_spin(in) == SpoolSpin{1, spool_spin_step_ms(0.0f)});
}

namespace {
const SpoolSpin kLoad{1, spool_spin_step_ms(kSpoolSpinLoadFeedMmS)};
const SpoolSpin kUnload{-1, spool_spin_step_ms(kSpoolSpinLoadFeedMmS)};
} // namespace

TEST_CASE("spool spin: only the lane feeding a running print turns", "[spool_spin]") {
    auto other = printing_lane(2);
    other.lane_active_loaded = false;
    CHECK(decide_spool_spin(other) == kStill);

    auto paused = printing_lane(2);
    paused.printing = false;
    CHECK(decide_spool_spin(paused) == kStill);

    // Mid-print toolchange work stops the extruder for the print's own lane.
    auto heating = printing_lane(2);
    heating.action = AmsAction::HEATING;
    CHECK(decide_spool_spin(heating) == kStill);
}

TEST_CASE("spool spin: a load spins the moving lane fast and forward", "[spool_spin]") {
    CHECK(decide_spool_spin(moving(3, 1, 3, AmsAction::LOADING)) == kLoad);
    CHECK(decide_spool_spin(moving(1, 1, 3, AmsAction::LOADING)) == kStill);
    // A load that names no target is the current lane's.
    CHECK(decide_spool_spin(moving(1, 1, -1, AmsAction::LOADING)) == kLoad);
    CHECK(decide_spool_spin(moving(2, 1, -1, AmsAction::LOADING)) == kStill);
}

TEST_CASE("spool spin: an unload spins the current lane fast and backward", "[spool_spin]") {
    CHECK(decide_spool_spin(moving(1, 1, 3, AmsAction::UNLOADING)) == kUnload);
    CHECK(decide_spool_spin(moving(3, 1, 3, AmsAction::UNLOADING)) == kStill);
}

TEST_CASE("spool spin: the lane the unit moves turns, with or without an operation",
          "[spool_spin][ace_motion]") {
    const auto with_motion = [](SpoolSpinInput in, int lane, helix::LaneMotion motion) {
        in.motion_lane = lane;
        in.motion = motion;
        return in;
    };
    // A spool staged while AFC is idle: only that lane, paying out.
    CHECK(decide_spool_spin(with_motion(moving(3, 0, -1, AmsAction::IDLE), 3,
                                        helix::LaneMotion::TowardHub)) == kLoad);
    CHECK(decide_spool_spin(with_motion(moving(0, 0, -1, AmsAction::IDLE), 3,
                                        helix::LaneMotion::TowardHub)) == kStill);
    // An eject reads as an unload, but it is the ejected lane that winds back, not the loaded one.
    const auto eject = [&](int lane) {
        SpoolSpinInput in = with_motion(moving(lane, 0, -1, AmsAction::UNLOADING), 3,
                                        helix::LaneMotion::TowardUnit);
        in.hidden_operation = true;
        return in;
    };
    CHECK(decide_spool_spin(eject(3)) == kUnload);
    CHECK(decide_spool_spin(eject(0)) == kStill);
    // A spool pushed into lane 3 while lane 1 loads: both turn.
    CHECK(decide_spool_spin(with_motion(moving(1, 0, 1, AmsAction::LOADING), 3,
                                        helix::LaneMotion::TowardHub)) == kLoad);
    CHECK(decide_spool_spin(with_motion(moving(3, 0, 1, AmsAction::LOADING), 3,
                                        helix::LaneMotion::TowardHub)) == kLoad);
    // A printing lane keeps its slow turn while another lane stages.
    CHECK(decide_spool_spin(with_motion(printing_lane(1), 3, helix::LaneMotion::TowardHub))
              .direction == 1);
    // Motion cleared: the lane stands still again.
    CHECK(decide_spool_spin(moving(3, 0, -1, AmsAction::IDLE)) == kStill);
}

TEST_CASE("spool spin: a load during a print wins over the print's slow turn", "[spool_spin]") {
    auto in = moving(3, 1, 3, AmsAction::LOADING);
    in.printing = true;
    in.lane_active_loaded = true;
    CHECK(decide_spool_spin(in) == kLoad);
}

TEST_CASE("spool spin: every other action leaves the lane still", "[spool_spin]") {
    for (AmsAction action : {AmsAction::IDLE, AmsAction::SELECTING, AmsAction::HEATING,
                             AmsAction::CUTTING, AmsAction::PURGING, AmsAction::ERROR}) {
        CHECK(decide_spool_spin(moving(1, 1, 1, action)) == kStill);
    }
}

TEST_CASE("spool spin: animations off or a slow board stops everything", "[spool_spin]") {
    auto print = printing_lane(0);
    auto load = moving(0, 0, -1, AmsAction::LOADING);

    print.animations_enabled = load.animations_enabled = false;
    CHECK(decide_spool_spin(print) == kStill);
    CHECK(decide_spool_spin(load) == kStill);

    print.animations_enabled = load.animations_enabled = true;
    print.reduced_effects = load.reduced_effects = true;
    CHECK(decide_spool_spin(print) == kStill);
    CHECK(decide_spool_spin(load) == kStill);
}

TEST_CASE("spool vents: a full phase cycle returns the vents to where they started",
          "[spool_spin]") {
    for (const auto detail : {SpoolVentDetail::Slots, SpoolVentDetail::SlotsAndDots}) {
        const int phases = spool_vent_phase_count(detail);
        REQUIRE(phases > 1);

        SpoolVentFace rest{100.0f, 100.0f, 200.0f, 1.0f, detail};
        SpoolVentFace turned = rest;
        spool_vent_face_set_phase(turned, 1);
        SpoolVentFace wrapped = rest;
        spool_vent_face_set_phase(wrapped, phases);

        int moved = 0;
        helix::test::SampleChecks samples;
        std::size_t probed = 0;
        for (float y = 20.0f; y < 180.0f; y += 3.1f) {
            for (float x = 20.0f; x < 180.0f; x += 3.1f) {
                const float at_rest = spool_vent_coverage(rest, x, y);
                ++probed;
                SAMPLE_CHECK(samples,
                             spool_vent_coverage(wrapped, x, y) ==
                                 Catch::Approx(at_rest).margin(0.02f),
                             std::to_string(x) + "," + std::to_string(y));
                if (std::abs(spool_vent_coverage(turned, x, y) - at_rest) > 0.5f)
                    ++moved;
            }
        }
        samples.done(probed);
        CHECK(moved > 20);
    }
}

TEST_CASE("spool vents: a solid flange has a single phase", "[spool_spin]") {
    CHECK(spool_vent_phase_count(SpoolVentDetail::None) == 1);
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

TEST_CASE_METHOD(LVGLUITestFixture, "spool canvas: a hidden spool does not step its vents",
                 "[spool_spin][ui]") {
    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), 64);
    REQUIRE(canvas != nullptr);
    ui_spool_canvas_set_color(canvas, lv_color_hex(0x20CC20));
    lv_obj_update_layout(canvas);
    process_lvgl(10);
    lv_obj_set_hidden(canvas, true);
    const auto rest = buffer_of(canvas);

    spool_canvas_set_spin(canvas, SpoolSpin{1, 40});
    process_lvgl(200);
    const bool unchanged = buffer_of(canvas) == rest;
    CHECK(unchanged);
    lv_obj_delete(canvas);
}

TEST_CASE_METHOD(LVGLTestFixture, "A hidden spool does not keep an animation running",
                 "[spool_spin]") {
    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), 64);
    REQUIRE(canvas != nullptr);
    lv_obj_set_hidden(canvas, true);
    process_lvgl(20);
    const auto before = lv_anim_count_running();
    spool_canvas_set_spin(canvas, helix::ui::SpoolSpin{1, 40});
    CHECK(lv_anim_count_running() == before);
}

TEST_CASE("spool spin: paying out turns the side facing the outlet toward it", "[spool_spin]") {
    // Faces drawn with the unit's back at +u and up at +v; +1 turns u toward v.
    CHECK(spool_payout_turn(-1.0f, -1.0f) == 1); // outlet front and below: front edge goes down
    CHECK(spool_payout_turn(1.0f, -1.0f) == -1); // back and below: back edge goes down
    CHECK(spool_payout_turn(-1.0f, 1.0f) == -1); // front and above: front edge goes up
    CHECK(spool_payout_turn(1.0f, 1.0f) == 1);   // back and above: back edge goes up
    // Level in front counts as below, and plumb under the axis as in front, either side of 0.
    CHECK(spool_payout_turn(-1.6f, 0.01f) == 1);
    CHECK(spool_payout_turn(0.01f, -1.0f) == 1);
    CHECK(spool_payout_turn(-0.01f, -1.0f) == 1);
}

TEST_CASE("spool spin: a tray spool pays out toward its front wall and winds back away from it",
          "[spool_spin]") {
    // A vent phase turns the tray face clockwise on screen, its back to the right: feeding
    // steps the phases down, so the front edge falls toward the tray's outlets.
    CHECK(spool_canvas_phase_step(SpoolSpin{1, 40}) == -1);
    CHECK(spool_canvas_phase_step(SpoolSpin{-1, 40}) == 1);
    CHECK(spool_canvas_phase_step(SpoolSpin{}) == 0);
}
