// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// classify_path_truth(): how far a lane's filament is drawn given its sensors, and which sensor
// contradicts the tracked position. The shapes are real support cases: an MMU that thinks it is
// loaded with the toolhead sensor open, filament stuck at the gate after an unload, a runout's
// tail, and the load/unload transients where a sensor flips before the position updates.

#include "ui_ams_detail.h"
#include "ui_ams_path_sensors_overlay.h"
#include "ui_filament_path_canvas.h"
#include "ui_panel_ams.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "ams_path_sensors.h"
#include "ams_state.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "test_helpers/afc_wire.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::classify_path_truth;
using helix::path_sensor_marks;
using helix::PathConflict;
using helix::PathSegment;
using helix::PathSensor;
using helix::PathSensorMarks;
using helix::PathSensorPlace;
using helix::PathSensorState;
using helix::PathTruth;
using helix::PathTruthTracker;

namespace {

constexpr auto T = PathSensorState::Triggered;
constexpr auto E = PathSensorState::Empty;

PathSensor sensor(const char* id, PathSensorPlace place, PathSensorState state,
                  std::optional<bool> expected = std::nullopt, int slot = -1, int unit = -1) {
    PathSensor s;
    s.id = id;
    s.place = place;
    s.state = state;
    s.expected = expected;
    s.slot = slot;
    s.unit = unit;
    return s;
}

/// An ERCF route: gate entry, gate (shared exit), extruder entry, toolhead.
std::vector<PathSensor> ercf(PathSensorState entry, PathSensorState gate, PathSensorState extruder,
                             PathSensorState toolhead, std::optional<bool> gate_expected,
                             std::optional<bool> extruder_expected,
                             std::optional<bool> toolhead_expected) {
    return {sensor("mmu_entry_0", PathSensorPlace::LaneEntry, entry, std::nullopt, 0, 0),
            sensor("mmu_shared_exit", PathSensorPlace::HubOutput, gate, gate_expected, -1, 0),
            sensor("extruder", PathSensorPlace::ExtruderEntry, extruder, extruder_expected),
            sensor("toolhead", PathSensorPlace::Toolhead, toolhead, toolhead_expected)};
}

constexpr uint32_t kLong = 60000;

} // namespace

TEST_CASE("The drawn tip and the conflicting sensor follow the position and the sensors",
          "[ams][path-sensors]") {
    constexpr auto D = PathSensorState::Disabled;
    constexpr auto U = PathSensorState::Unknown;
    constexpr auto Past = PathConflict::TrackedPastEmpty;
    constexpr auto Beyond = PathConflict::SeenBeyondTracked;
    constexpr auto Agree = PathConflict::None;
    struct Row {
        const char* name;
        PathSegment tracked;
        PathSensorState entry, gate, extruder, toolhead;
        bool gate_expected, extruder_expected, toolhead_expected;
        bool busy;
        uint32_t held_ms, settled_ms;
        PathSegment drawn;
        PathConflict conflict;
        int sensor; ///< index of the reported sensor, -1 with no conflict
        bool shown;
    };
    constexpr auto kNoz = PathSegment::NOZZLE;
    constexpr auto kOut = PathSegment::OUTPUT;
    constexpr auto kTh = PathSegment::TOOLHEAD;
    const Row rows[] = {
        {"loaded, toolhead open: drawn to the extruder sensor's filament", kNoz, T, T, T, E, true,
         true, true, false, kLong, kLong, kTh, Past, 3, true},
        {"stuck at the gate after an unload", PathSegment::SPOOL, T, T, E, E, false, false, false,
         false, kLong, kLong, kOut, Beyond, 1, true},
        {"loaded and every sensor agrees", kNoz, T, T, T, T, true, true, true, false, kLong, kLong,
         kNoz, Agree, -1, false},
        {"parked and every sensor agrees", PathSegment::SPOOL, T, E, E, E, false, false, false,
         false, kLong, kLong, PathSegment::PREP, Agree, -1, false},
        // The spool ran out: the entry cleared while the strand still runs to the nozzle.
        {"a runout's tail bounds nothing", kNoz, E, T, T, T, true, true, true, false, kLong, kLong,
         kNoz, Agree, -1, false},
        {"a disabled sensor", kNoz, T, T, T, D, true, true, true, false, kLong, kLong, kNoz, Agree,
         -1, false},
        {"an unknown sensor", kNoz, T, T, T, U, true, true, true, false, kLong, kLong, kNoz, Agree,
         -1, false},
        {"the most downstream disagreement is reported", kNoz, T, T, E, E, true, true, true, false,
         kLong, kLong, kOut, Past, 3, true},
        // Homing to the extruder sensor: it triggers before the position reaches it.
        {"ahead of the position while busy: drawn, not flagged", kOut, T, T, T, E, true, false,
         false, true, 500, 0, kTh, Beyond, 2, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto route = ercf(row.entry, row.gate, row.extruder, row.toolhead, row.gate_expected,
                          row.extruder_expected, row.toolhead_expected);
        route[0].expected = true;
        const auto truth =
            classify_path_truth(row.tracked, route, row.busy, row.held_ms, row.settled_ms);
        CHECK(truth.drawn == row.drawn);
        CHECK(truth.conflict == row.conflict);
        if (row.sensor >= 0) {
            CHECK(truth.conflict_sensor == row.sensor);
        }
        CHECK(truth.conflict_shown == row.shown);
    }

    // With no extruder sensor the tip stops short of the open toolhead sensor.
    auto route = ercf(T, T, T, E, true, std::nullopt, true);
    route.erase(route.begin() + 2);
    const auto truth = classify_path_truth(kNoz, route, false, kLong, kLong);
    CHECK(truth.drawn == kOut);
    CHECK(truth.conflict == Past);
    CHECK(truth.conflict_sensor == 2);
}

TEST_CASE("Tracker: a flip back inside the hold restarts the clock", "[ams][path-sensors]") {
    PathTruthTracker tracker;
    const auto conflict = ercf(T, T, T, E, true, true, true);
    const auto agrees = ercf(T, T, T, T, true, true, true);

    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 0).conflict_shown);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 14000).conflict_shown);
    CHECK(tracker.update(PathSegment::NOZZLE, agrees, true, 14050).conflict == PathConflict::None);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 14100).conflict_shown);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 15000).conflict_shown);
    REQUIRE(tracker.recheck_at_ms().has_value());
    CHECK(*tracker.recheck_at_ms() == 14100 + helix::kPathConflictBusyHoldMs);
    CHECK(tracker.update(PathSegment::NOZZLE, conflict, true, 29100).conflict_shown);
}

TEST_CASE("Tracker: another sensor taking over restarts the clock", "[ams][path-sensors]") {
    PathTruthTracker tracker;
    // The toolhead sensor reads empty under a loaded position...
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, ercf(T, T, T, E, true, true, true), true, 0)
                    .conflict_shown);
    // ...then the position backs off to the extruder, which reads empty too: the same kind of
    // conflict on another sensor, timed from now.
    const auto extruder_empty = ercf(T, T, E, E, true, true, false);
    CHECK_FALSE(tracker.update(PathSegment::TOOLHEAD, extruder_empty, true, 14000).conflict_shown);
    CHECK_FALSE(
        tracker.update(PathSegment::TOOLHEAD, extruder_empty, true, helix::kPathConflictBusyHoldMs)
            .conflict_shown);
    CHECK(tracker
              .update(PathSegment::TOOLHEAD, extruder_empty, true,
                      14000 + helix::kPathConflictBusyHoldMs)
              .conflict_shown);
}

TEST_CASE("Tracker: going idle shows a held conflict after the idle settle",
          "[ams][path-sensors]") {
    PathTruthTracker tracker;
    const auto route = ercf(T, T, T, E, true, true, true);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, route, true, 0).conflict_shown);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, route, false, 5000).conflict_shown);
    REQUIRE(tracker.recheck_at_ms().has_value());
    CHECK(*tracker.recheck_at_ms() == 5000 + helix::kPathConflictIdleSettleMs);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, route, false, 6999).conflict_shown);
    CHECK(tracker.update(PathSegment::NOZZLE, route, false, 7000).conflict_shown);
    CHECK_FALSE(tracker.recheck_at_ms().has_value());
}

TEST_CASE("A lane's route holds its own sensors, its unit's hub and the toolhead",
          "[ams][path-sensors]") {
    std::vector<PathSensor> all = {
        sensor("toolhead", PathSensorPlace::Toolhead, T),
        sensor("mmu_entry_0", PathSensorPlace::LaneEntry, T, std::nullopt, 0, 0),
        sensor("mmu_entry_5", PathSensorPlace::LaneEntry, T, std::nullopt, 5, 1),
        sensor("unit1:mmu_shared_exit", PathSensorPlace::HubOutput, T, std::nullopt, -1, 1),
        sensor("unit0:mmu_shared_exit", PathSensorPlace::HubOutput, T, std::nullopt, -1, 0),
        sensor("mmu_exit_5", PathSensorPlace::LaneExit, T, std::nullopt, 5, 1),
        sensor("extruder1_tool_start", PathSensorPlace::ExtruderEntry, E),
    };
    all.back().shared_route = false; // one head of several: on no lane's route
    const auto route = helix::route_sensors(all, 5, 1);
    std::vector<std::string> ids;
    for (const auto& s : route) {
        ids.push_back(s.id);
    }
    CHECK(ids == std::vector<std::string>{"mmu_entry_5", "mmu_exit_5", "unit1:mmu_shared_exit",
                                          "toolhead"});
}

TEST_CASE("path_sensor_marks: one mark per band, the downstream sensor speaking for a shared one",
          "[ams][path-sensors]") {
    std::vector<PathSensor> route = {
        sensor("mmu_exit_1", PathSensorPlace::LaneExit, PathSensorState::Disabled),
        sensor("mmu_shared_exit", PathSensorPlace::HubOutput, PathSensorState::Triggered),
        sensor("extruder", PathSensorPlace::ExtruderEntry, PathSensorState::Disabled),
        sensor("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    route[1].homing_target = true;
    PathTruth truth;
    truth.conflict_sensor = 3;
    truth.conflict = PathConflict::TrackedPastEmpty;

    // A conflict not yet shown marks nothing. The lane exit's band is off; the toolhead band
    // follows the enabled toolhead sensor.
    const PathSensorMarks m = path_sensor_marks(route, truth);
    CHECK(m.conflict == PathSegment::NONE);
    CHECK(m.homing == PathSegment::OUTPUT);
    CHECK(m.disabled == (1u << static_cast<unsigned>(PathSegment::LANE)));

    truth.conflict_shown = true;
    CHECK(path_sensor_marks(route, truth).conflict == PathSegment::TOOLHEAD);

    // A disabled toolhead sensor greys the band its extruder sensor shares.
    route[3].state = PathSensorState::Disabled;
    route[2].state = PathSensorState::Triggered;
    CHECK(path_sensor_marks(route, truth).disabled ==
          ((1u << static_cast<unsigned>(PathSegment::LANE)) |
           (1u << static_cast<unsigned>(PathSegment::TOOLHEAD))));
}

// Opening the AMS panel paints the filament path once, at its final size.
//
// A full topology repaint is the costliest draw on the panel, and an open drives
// the canvas through a hidden build, an activation that resizes it, and several
// state pushes. Only the state the user can see needs painting.

using namespace helix;

TEST_CASE_METHOD(XMLTestFixture, "AmsPanel open paints the filament path once",
                 "[ui_integration][ams][filament_path][render_once]") {
    AmsState::instance().init_subjects(true);
    helix::test::RegisteredAfc<> afc;
    AmsState::instance().sync_from_backend();

    // Built hidden, the way get_global_ams_panel() builds it before the push.
    ensure_ams_widgets_registered();
    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    lv_obj_set_hidden(panel_obj, true);
    process_lvgl(100);

    lv_obj_t* canvas = lv_obj_find_by_name(panel.get_panel(), "path_canvas");
    REQUIRE(canvas != nullptr);
    auto* data = ui::fpath::get_data(canvas);
    REQUIRE(data != nullptr);
    CHECK(data->layers.render_count == 0);

    // The push shows it and activates it.
    lv_obj_set_hidden(panel_obj, false);
    panel.on_activate();
    process_lvgl(200);

    CHECK(data->layers.render_count == 1);
    REQUIRE(data->layers.overlay_buf != nullptr);
    CHECK(static_cast<int32_t>(data->layers.overlay_buf->header.w) == lv_obj_get_width(canvas));

    // A backend push that changes nothing paints nothing. This is what every path observer the
    // panel holds does on each notification.
    ams_detail_setup_path_canvas(canvas, lv_obj_find_by_name(panel.get_panel(), "slot_grid"), -1);
    process_lvgl(100);
    CHECK(data->layers.render_count == 1);

    // The picture is drawn at absolute screen coordinates, so a canvas that moves paints again.
    lv_area_t before, after;
    lv_obj_get_coords(canvas, &before);
    lv_obj_set_style_margin_top(canvas, -12, LV_PART_MAIN);
    lv_obj_update_layout(lv_obj_get_screen(canvas));
    lv_refr_now(nullptr);
    process_lvgl(200);
    lv_obj_get_coords(canvas, &after);
    REQUIRE(after.y1 != before.y1);
    CHECK(data->layers.render_count == 2);

    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a state change while hidden paints once when shown",
                 "[filament_path][render_once]") {
    lv_obj_t* box = lv_obj_create(test_screen());
    lv_obj_set_size(box, 600, 400);
    lv_obj_set_hidden(box, true);
    lv_obj_t* path = ui_filament_path_canvas_create(box);
    REQUIRE(path != nullptr);
    lv_obj_set_size(path, 470, 294);
    lv_obj_update_layout(box);
    process_lvgl(100);

    auto* data = ui::fpath::get_data(path);
    REQUIRE(data != nullptr);
    ui_filament_path_canvas_set_filament_color(path, 0x12AB34);
    ui_filament_path_canvas_set_slot_count(path, 6);
    process_lvgl(100);
    CHECK(data->layers.render_count == 0);

    lv_obj_set_hidden(box, false);
    lv_refr_now(nullptr);
    process_lvgl(100);
    CHECK(data->layers.render_count == 1);
    CHECK(data->filament_color == 0x12AB34u);
    CHECK(data->slot_count == 6);
    CHECK_FALSE(data->layers.overlay_dirty);

    lv_obj_delete(box);
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: a different slot grid repaints the lanes",
                 "[filament_path][render_once]") {
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    lv_obj_set_size(path, 470, 294);
    lv_obj_update_layout(path);
    process_lvgl(100);
    auto* data = ui::fpath::get_data(path);
    REQUIRE(data != nullptr);

    lv_obj_t* grid_a = lv_obj_create(test_screen());
    lv_obj_t* grid_b = lv_obj_create(test_screen());
    for (lv_obj_t* grid : {grid_a, grid_b}) {
        for (int i = 0; i < 4; i++) {
            lv_obj_set_name(lv_obj_create(lv_obj_create(grid)), "spool_container");
        }
    }

    ui_filament_path_canvas_set_slot_grid(path, grid_a);
    process_lvgl(100);
    const int after_a = data->layers.render_count;
    REQUIRE(after_a >= 1);

    // Another unit's grid, same slot count: the lanes start somewhere else.
    ui_filament_path_canvas_set_slot_grid(path, grid_b);
    process_lvgl(100);
    CHECK(data->layers.render_count == after_a + 1);

    lv_obj_delete(path);
    lv_obj_delete(grid_a);
    lv_obj_delete(grid_b);
    process_lvgl(30);
}

using helix::sensors::RowToggle;

namespace {

PathSensor make(const char* id, PathSensorPlace place, PathSensorState state, int slot = -1) {
    PathSensor s;
    s.id = id;
    s.place = place;
    s.state = state;
    s.slot = slot;
    return s;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: one row per sensor with its title, state, alert and switch",
                 "[ams][path-sensors][ui]") {
    std::vector<PathSensor> all = {
        make("mmu_entry_1", PathSensorPlace::LaneEntry, PathSensorState::Triggered, 1),
        make("mmu_exit_1", PathSensorPlace::LaneExit, PathSensorState::Disabled, 1),
        make("mmu_entry_2", PathSensorPlace::LaneEntry, PathSensorState::Unknown, 2),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    all[0].can_toggle = true;
    all[1].can_toggle = true;
    const auto rows = helix::ui::path_sensor_rows(all, "");
    REQUIRE(rows.size() == all.size());
    for (size_t i = 0; i < rows.size(); ++i) {
        CAPTURE(i);
        // The row edits its own sensor, titled by its place, with the firmware's name beneath.
        CHECK(rows[i].klipper_name == all[i].id);
        CHECK(rows[i].name == helix::ui::path_sensor_place(all[i]));
        CHECK(rows[i].detail == all[i].id);
        CHECK_FALSE(rows[i].alert);
    }
    // A lane's entry and exit, and two lanes' entries, are told apart.
    CHECK(rows[0].name != rows[1].name);
    CHECK(rows[0].name != rows[2].name);
    // A shared sensor's place says nothing of a lane.
    PathSensor head = all[3];
    head.slot = 3;
    CHECK(helix::ui::path_sensor_place(head) == helix::ui::path_sensor_place(all[3]));

    // The state follows the reading; unknown shows none.
    CHECK_FALSE(rows[0].state.empty());
    CHECK_FALSE(rows[1].state.empty());
    CHECK_FALSE(rows[3].state.empty());
    CHECK(rows[2].state.empty());
    CHECK(rows[0].state != rows[1].state);
    CHECK(rows[0].state != rows[3].state);
    CHECK(rows[1].state != rows[3].state);

    // A switch only where the firmware can turn the sensor off.
    CHECK(rows[0].toggle == RowToggle::Enabled);
    CHECK(rows[0].toggle_value);
    CHECK(rows[1].toggle == RowToggle::Enabled);
    CHECK_FALSE(rows[1].toggle_value);
    CHECK(rows[2].toggle == RowToggle::None);

    // Only the conflicting sensor is a warning, and a homing move's target says so.
    all[3].homing_target = true;
    const auto homing = helix::ui::path_sensor_rows(all, "toolhead");
    CHECK_FALSE(homing[0].alert);
    CHECK(homing[3].alert);
    CHECK_FALSE(homing[3].state.empty());
    CHECK(homing[3].state != rows[3].state);
    CHECK(homing[3].state != rows[0].state);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: the summary counts sensors and disabled ones",
                 "[ams][path-sensors][ui]") {
    std::vector<PathSensor> all = {
        make("mmu_exit_0", PathSensorPlace::LaneExit, PathSensorState::Triggered, 0),
        make("extruder", PathSensorPlace::ExtruderEntry, PathSensorState::Disabled),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    const auto counts = helix::ui::path_sensor_counts(all);
    CHECK(counts.total == 3);
    CHECK(counts.disabled == 1);
    const std::string with_disabled = helix::ui::path_sensors_summary(all);

    // The disabled count shows only while a sensor is disabled.
    all[1].state = PathSensorState::Triggered;
    CHECK(helix::ui::path_sensors_summary(all) != with_disabled);
    CHECK(with_disabled.find(helix::ui::path_sensors_summary(all)) == 0);
}
