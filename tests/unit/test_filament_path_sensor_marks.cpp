// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the path's sensors add to a lane's drawing: a disabled sensor's band fades, the band of
// one that contradicts the tracked position turns amber with a "!" tap target beside it, and a
// homing move's target band pulses.

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "ams_path_sensors.h"
#include "lvgl/lvgl.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"

#include <cmath>
#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::fpath;
using helix::PathSegment;

namespace {

uint8_t bit(PathSegment s) {
    return static_cast<uint8_t>(1u << static_cast<unsigned>(s));
}

/// The HUB detail frame of test_filament_path_plan.cpp: slots at x = 50..350, center 200,
/// toolhead sensor at y = 272; lane 1 loaded to the nozzle.
std::unique_ptr<FilamentPathData> loaded_hub() {
    auto d = std::make_unique<FilamentPathData>();
    d->topology = static_cast<int>(helix::PathTopology::HUB);
    d->slot_count = 4;
    d->theme.line_width_active = 3;
    d->theme.tube_gauge = 5;
    d->theme.sensor_radius = 4;
    d->theme.hub_width = 60;
    d->theme.extruder_scale = 10;
    for (int i = 0; i < 4; i++) {
        d->slot_has_prep_sensor[i] = true;
        d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::LaneExit;
    }
    d->has_hub_sensor = true;
    d->has_toolhead_sensor = true;
    d->active_slot = 1;
    d->filament_segment = static_cast<int>(PathSegment::NOZZLE);
    d->filament_color = 0x1E88E5;
    return d;
}

PathPlan& plan_for(const FilamentPathData& d) {
    static PathPlan plan;
    BaseGeometry g;
    g.width = 400;
    g.height = 400;
    g.slot_count = 4;
    for (int i = 0; i < 4; i++)
        g.slot_x[i] = 50 + 100 * i;
    g.center_x = 200;
    plan_linear_hub(compute_linear_hub_frame(d, g, 327), d, g, plan);
    return plan;
}

int count_state(const PathPlan& plan, BandState s) {
    int n = 0;
    for (int i = 0; i < plan.band_count; i++)
        n += plan.bands[i].state == s;
    return n;
}

const SensorBand* only_band(const PathPlan& plan, BandState s) {
    const SensorBand* found = nullptr;
    for (int i = 0; i < plan.band_count; i++) {
        if (plan.bands[i].state == s) {
            if (found)
                return nullptr;
            found = &plan.bands[i];
        }
    }
    return found;
}

} // namespace

TEST_CASE("FilamentPath sensor marks: an error outranks a conflict, which outranks the rest",
          "[filament-path][plan][path-sensors]") {
    const uint8_t all = 0xFF;
    CHECK(marked_band_state(BandState::Error, PathSegment::TOOLHEAD, all, PathSegment::TOOLHEAD,
                            PathSegment::TOOLHEAD) == BandState::Error);
    CHECK(marked_band_state(BandState::Active, PathSegment::TOOLHEAD, all, PathSegment::TOOLHEAD,
                            PathSegment::TOOLHEAD) == BandState::Conflict);
    CHECK(marked_band_state(BandState::Active, PathSegment::TOOLHEAD, all, PathSegment::NONE,
                            PathSegment::TOOLHEAD) == BandState::Homing);
    CHECK(marked_band_state(BandState::Empty, PathSegment::LANE, bit(PathSegment::LANE),
                            PathSegment::NONE, PathSegment::NONE) == BandState::Disabled);
    CHECK(marked_band_state(BandState::Active, PathSegment::HUB, bit(PathSegment::LANE),
                            PathSegment::NONE, PathSegment::NONE) == BandState::Active);
}

TEST_CASE("FilamentPath sensor marks: the marked lane's bands show what its sensors say",
          "[filament-path][plan][path-sensors]") {
    auto d = loaded_hub();
    const int active_before = count_state(plan_for(*d), BandState::Active);
    REQUIRE(active_before > 0);
    REQUIRE(count_state(plan_for(*d), BandState::Conflict) == 0);

    SECTION("a conflict at the toolhead and a disabled lane exit") {
        d->sensor_marks = {1, bit(PathSegment::LANE), PathSegment::TOOLHEAD, PathSegment::NONE};
        const PathPlan& plan = plan_for(*d);
        const SensorBand* conflict = only_band(plan, BandState::Conflict);
        REQUIRE(conflict);
        CHECK(std::fabs(conflict->at.x - 200) < 0.5f);
        CHECK(std::fabs(conflict->at.y - 272) < 0.5f);
        const SensorBand* off = only_band(plan, BandState::Disabled);
        REQUIRE(off);
        CHECK(std::fabs(off->at.x - 150) < 0.5f);
        CHECK(count_state(plan, BandState::Active) == active_before - 2);
    }
    SECTION("a homing target pulses in place of its band") {
        d->sensor_marks = {1, 0, PathSegment::NONE, PathSegment::OUTPUT};
        const PathPlan& plan = plan_for(*d);
        CHECK(count_state(plan, BandState::Homing) == 1);
        CHECK(count_state(plan, BandState::Active) == active_before - 1);
    }
    SECTION("marks for another lane leave this one's bands alone") {
        d->sensor_marks = {2, bit(PathSegment::LANE), PathSegment::TOOLHEAD, PathSegment::NONE};
        const PathPlan& plan = plan_for(*d);
        CHECK(count_state(plan, BandState::Conflict) == 0);
        CHECK(count_state(plan, BandState::Active) == active_before);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath sensor marks: the \"!\" and the pulse rings exist only while marked",
                 "[filament-path][path-sensors]") {
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, 400, 400);
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_slot_width(w, 100);
    ui_filament_path_canvas_set_slot_overlap(w, 0);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_toolhead_sensor(w, true, true);
    ui_filament_path_canvas_set_active_slot(w, 1);
    ui_filament_path_canvas_set_filament_segment(w, static_cast<int>(PathSegment::NOZZLE));

    const auto render = [&]() {
        lv_obj_invalidate(w);
        lv_obj_update_layout(test_screen());
        process_lvgl(120);
    };
    helix::PathSensorMarks conflict;
    conflict.conflict = PathSegment::TOOLHEAD;
    helix::ui::filament_path_canvas_set_sensor_marks(w, 1, conflict);
    render();
    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.sensor_mark_valid);
    lv_area_t mark = d->hits.sensor_mark;
    CHECK(lv_area_get_width(&mark) >= 8);

    CHECK(d->hits.pulse_mark_count == 0);

    // A homing move's target is ringed by the pulse, which runs only while one is marked.
    helix::PathSensorMarks homing;
    homing.homing = PathSegment::TOOLHEAD;
    helix::ui::filament_path_canvas_set_sensor_marks(w, 1, homing);
    render();
    REQUIRE(get_data(w)->hits.pulse_mark_count == 1);
    CHECK_FALSE(get_data(w)->hits.pulse_marks[0].error);
    CHECK_FALSE(get_data(w)->hits.sensor_mark_valid);
    CHECK(get_data(w)->anim.error_pulse_active);

    helix::ui::filament_path_canvas_set_sensor_marks(w, 1, {});
    render();
    CHECK_FALSE(get_data(w)->hits.sensor_mark_valid);
    CHECK(get_data(w)->hits.pulse_mark_count == 0);
    CHECK_FALSE(get_data(w)->anim.error_pulse_active);

    // An error's band is ringed in the error color by the same pulse.
    ui_filament_path_canvas_set_error_segment(w, static_cast<int>(PathSegment::TOOLHEAD));
    render();
    REQUIRE(get_data(w)->hits.pulse_mark_count == 1);
    CHECK(get_data(w)->hits.pulse_marks[0].error);
    CHECK(get_data(w)->anim.error_pulse_active);

    ui_filament_path_canvas_set_error_segment(w, 0);
    render();
    CHECK(get_data(w)->hits.pulse_mark_count == 0);
    CHECK_FALSE(get_data(w)->anim.error_pulse_active);
}
