// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/temp_graph_internal.h"
#include "../../include/theme_manager.h"
#include "../../include/ui_temp_graph.h"
#include "../test_fixtures.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/scoped_lvgl_print_cb.h"
#include "../ui_test_utils.h"
#include "lvgl/lvgl.h"
#include "lvgl/lvgl_private.h"

#include <cstring>
#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

// Test fixture for temperature graph tests
// XMLTestFixture brings the theme up, as the app does before any graph exists: a graph
// binds the theme's change subject when it is created.
class TempGraphTestFixture : public XMLTestFixture {
  public:
    TempGraphTestFixture() {
        // Create a screen object to use as parent
        screen = lv_obj_create(NULL);
    }

    /// A destroyed graph's chart waits on an async delete; deleting the screen
    /// cancels it, so it cannot fire inside a later case.
    ~TempGraphTestFixture() override {
        lv_obj_delete(screen);
    }

    lv_obj_t* screen;
};

// L081 regression: ui_temp_graph_destroy must NOT call sync lv_obj_delete on the chart
// (sync widget deletion inside an UpdateQueue::process_pending batch corrupts LVGL's
// global event list — see prestonbrown/helixscreen#867 cluster). Async deletion
// escapes the batch via lv_obj_delete_async; the chart stays alive until the next
// LVGL async drain. Sync delete would make the parent's child count 0 immediately;
// async delete leaves it at 1 until the lv_async one-shot timer fires.
TEST_CASE_METHOD(TempGraphTestFixture, "destroy defers chart deletion (L081)",
                 "[ui][core][crash][L081]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);
    REQUIRE(lv_obj_get_child_count(screen) == 1);

    ui_temp_graph_destroy(graph);
    REQUIRE(lv_obj_get_child_count(screen) == 1);

    process_async_timers();
    REQUIRE(lv_obj_get_child_count(screen) == 0);
}

TEST_CASE_METHOD(TempGraphTestFixture, "A graph through a job: series, targets and settings",
                 "[ui][series][config]") {
    CHECK(ui_temp_graph_create(nullptr) == nullptr);
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);
    REQUIRE(ui_temp_graph_get_chart(graph) != nullptr);
    CHECK(graph->point_count == UI_TEMP_GRAPH_DEFAULT_POINTS);
    CHECK(graph->min_temp == UI_TEMP_GRAPH_DEFAULT_MIN_TEMP);
    CHECK(graph->max_temp == UI_TEMP_GRAPH_DEFAULT_MAX_TEMP);

    CHECK(ui_temp_graph_add_series(graph, nullptr, lv_color_hex(0xFF5722)) == SeriesId::None);
    SeriesId ids[UI_TEMP_GRAPH_MAX_SERIES];
    for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
        ids[i] = ui_temp_graph_add_series(graph, "Series", lv_color_hex(0xFF5722 + i));
        REQUIRE(ids[i] != SeriesId::None);
        for (int j = 0; j < i; j++) {
            REQUIRE(ids[i] != ids[j]);
        }
    }
    CHECK(ui_temp_graph_add_series(graph, "Overflow", lv_color_hex(0xFF5722)) == SeriesId::None);
    REQUIRE(graph->series_count == UI_TEMP_GRAPH_MAX_SERIES);

    const auto& first = graph->series_meta[0];
    CHECK(std::strcmp(first.name, "Series") == 0);
    CHECK(first.visible);
    CHECK_FALSE(first.show_target);
    ui_temp_graph_show_series(graph, ids[0], false);
    CHECK_FALSE(first.visible);
    ui_temp_graph_show_series(graph, ids[0], true);
    CHECK(first.visible);
    ui_temp_graph_set_series_target(graph, ids[0], 210.0f, false);
    CHECK(first.target_temp == 210.0f);
    CHECK_FALSE(first.show_target);
    ui_temp_graph_show_target(graph, ids[0], true);
    CHECK(first.show_target);
    ui_temp_graph_set_series_gradient(graph, ids[0], LV_OPA_80, LV_OPA_20);
    CHECK(first.gradient_bottom_opa == LV_OPA_80);
    CHECK(first.gradient_top_opa == LV_OPA_20);

    // Remove from the middle; the old handle is refused from then on.
    ui_temp_graph_remove_series(graph, ids[1]);
    REQUIRE(graph->series_count == UI_TEMP_GRAPH_MAX_SERIES - 1);
    ui_temp_graph_remove_series(graph, ids[1]);
    ui_temp_graph_update_series(graph, ids[1], 100.0f);
    ui_temp_graph_set_series_target(graph, ids[1], 100.0f, true);
    CHECK(graph->series_count == UI_TEMP_GRAPH_MAX_SERIES - 1);

    // Handles are never reused, so a rebuilt series has one past the slot count.
    const SeriesId again = ui_temp_graph_add_series(graph, "Again", lv_color_hex(0x2196F3));
    REQUIRE(static_cast<int>(again) >= UI_TEMP_GRAPH_MAX_SERIES);
    ui_temp_graph_remove_series(graph, again);
    CHECK(graph->series_count == UI_TEMP_GRAPH_MAX_SERIES - 1);

    // An oversized history is truncated, a bad one ignored.
    std::vector<float> temps(UI_TEMP_GRAPH_DEFAULT_POINTS + 100, 200.0f);
    ui_temp_graph_set_series_data(graph, ids[0], temps.data(), static_cast<int>(temps.size()));
    ui_temp_graph_set_series_data(graph, ids[0], temps.data(), -5);
    ui_temp_graph_set_series_data(graph, ids[0], nullptr, 10);
    ui_temp_graph_clear_series(graph, ids[0]);
    ui_temp_graph_clear(graph);
    CHECK(graph->series_count == UI_TEMP_GRAPH_MAX_SERIES - 1);

    ui_temp_graph_set_temp_range(graph, -50.0f, 500.0f);
    ui_temp_graph_set_temp_range(graph, 100.0f, 50.0f);
    ui_temp_graph_set_temp_range(graph, 100.0f, 100.0f);
    CHECK(graph->min_temp == -50.0f);
    CHECK(graph->max_temp == 500.0f);
    ui_temp_graph_set_point_count(graph, 600);
    ui_temp_graph_set_point_count(graph, 0);
    ui_temp_graph_set_point_count(graph, -100);
    CHECK(graph->point_count == 600);

    ui_temp_graph_destroy(graph);
}

// Over-range Point Masking Tests

TEST_CASE_METHOD(TempGraphTestFixture, "Over-range points stored at full precision", "[ui][data]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    // Set a small Y range: 0-150°C
    ui_temp_graph_set_temp_range(graph, 0.0f, 150.0f);

    SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
    REQUIRE(id != SeriesId::None);

    // Push values: some in range, some over range
    ui_temp_graph_update_series(graph, id, 50.0f);  // in range
    ui_temp_graph_update_series(graph, id, 100.0f); // in range
    ui_temp_graph_update_series(graph, id, 250.0f); // over range
    ui_temp_graph_update_series(graph, id, 300.0f); // over range
    ui_temp_graph_update_series(graph, id, 80.0f);  // in range

    // Verify data is stored at full precision (not clamped at storage time)
    // so that when Y-axis expands, the full values are available for drawing
    int32_t* y_data = lv_chart_get_series_y_array(graph->chart, graph->series_meta[0].chart_series);
    uint32_t pc = lv_chart_get_point_count(graph->chart);
    uint32_t sp = lv_chart_get_x_start_point(graph->chart, graph->series_meta[0].chart_series);

    // Read the last 5 values from the circular buffer
    int32_t last_vals[5];
    for (int i = 0; i < 5; i++) {
        last_vals[4 - i] = y_data[(sp + pc - 1 - i) % pc];
    }

    // Values stored as deci-degrees (x10), over-range values preserved
    REQUIRE(last_vals[0] == 500);  // 50.0 x 10
    REQUIRE(last_vals[1] == 1000); // 100.0 x 10
    REQUIRE(last_vals[2] == 2500); // 250.0 x 10 — stored, masked only during draw
    REQUIRE(last_vals[3] == 3000); // 300.0 x 10 — stored, masked only during draw
    REQUIRE(last_vals[4] == 800);  // 80.0 x 10

    // After expanding Y range, previously over-range points become visible again
    ui_temp_graph_set_temp_range(graph, 0.0f, 350.0f);

    // Data unchanged — same values, now all within range
    for (int i = 0; i < 5; i++) {
        last_vals[4 - i] = y_data[(sp + pc - 1 - i) % pc];
    }
    REQUIRE(last_vals[2] == 2500); // Now in range, will draw normally
    REQUIRE(last_vals[3] == 3000); // Now in range, will draw normally

    ui_temp_graph_destroy(graph);
}

// Target History Buffer Lifecycle Tests

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: set_point_count reallocs all target buffers",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);
    REQUIRE(g->point_count > 200); // both resizes below have to be real resizes
    SeriesId ids[] = {ui_temp_graph_add_series(g, "A", lv_color_hex(0xFF0000)),
                      ui_temp_graph_add_series(g, "B", lv_color_hex(0x00FF00))};
    auto fill = [&](float target, int samples) {
        for (SeriesId id : ids) {
            ui_temp_graph_set_current_target(g, id, target, true);
            for (int i = 0; i < samples; i++) {
                ui_temp_graph_update_series(g, id, 1.0f);
            }
        }
    };
    // Real history, so a surviving allocation shows by its contents.
    fill(220.0f, 150);

    // Growing is where a stale capacity is a heap overflow: every write into the
    // buffer bounds itself by target_cap.
    for (int count : {100, 500}) {
        CAPTURE(count);
        ui_temp_graph_set_point_count(g, count);
        REQUIRE(g->point_count == count);
        for (int slot = 0; slot < 2; slot++) {
            const auto& m = g->series_meta[slot];
            REQUIRE(m.target_deci_buf != nullptr);
            REQUIRE(m.target_cap == count);
            REQUIRE(m.target_head == 0);
            for (int i = 0; i < count; i++) {
                REQUIRE(m.target_deci_buf[i] == 0);
            }
        }
        fill(10.0f, count);
        for (int slot = 0; slot < 2; slot++) {
            REQUIRE(g->series_meta[slot].target_head == count);
            REQUIRE(g->series_meta[slot].target_deci_buf[count - 1] == 100);
        }
    }

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: target history follows the samples through push, load and clear",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);
    ui_temp_graph_set_point_count(g, 5);
    SeriesId id = ui_temp_graph_add_series(g, "N", lv_color_hex(0xFF0000));
    REQUIRE(id != SeriesId::None);
    const ui_temp_series_meta_t* m = &g->series_meta[0];

    auto history = [m] {
        return std::vector<int>(m->target_deci_buf, m->target_deci_buf + m->target_head);
    };

    // Heater off records the "no target" sentinel.
    ui_temp_graph_update_series(g, id, 25.0f);
    ui_temp_graph_update_series(g, id, 26.0f);
    CHECK(history() == std::vector<int>{0, 0});

    // Staged targets push nothing; the next sample takes the latest one.
    ui_temp_graph_set_current_target(g, id, 100.0f, true);
    ui_temp_graph_set_current_target(g, id, 150.0f, true);
    ui_temp_graph_set_current_target(g, id, 220.0f, true);
    CHECK(m->target_temp == Catch::Approx(220.0f));
    CHECK(m->show_target);
    CHECK(m->target_head == 2);
    ui_temp_graph_update_series(g, id, 100.0f);
    ui_temp_graph_set_current_target(g, id, 0.0f, true);
    ui_temp_graph_update_series(g, id, 145.0f);
    ui_temp_graph_set_current_target(g, id, 10.0f, true);
    ui_temp_graph_update_series(g, id, 50.0f);
    CHECK(history() == std::vector<int>{0, 0, 2200, 0, 100});

    // Full: the oldest shifts off.
    ui_temp_graph_set_current_target(g, id, 50.0f, true);
    ui_temp_graph_update_series(g, id, 5.0f);
    CHECK(history() == std::vector<int>{0, 2200, 0, 100, 500});

    const float temps[] = {25.0f, 30.0f, 100.0f, 200.0f, 210.0f};
    const float targets[] = {0.0f, 0.0f, 220.0f, 220.0f, 220.0f};
    ui_temp_graph_set_series_data_with_targets(g, id, temps, targets, 5);
    CHECK(history() == std::vector<int>{0, 0, 2200, 2200, 2200});

    ui_temp_graph_clear_series(g, id);
    CHECK(m->target_head == 0);
    for (int i = 0; i < g->point_count; i++) {
        CHECK(m->target_deci_buf[i] == 0);
    }

    ui_temp_graph_destroy(g);
}

// Target history segmenter (pure logic, no LVGL)
//
// The segmenter walks the parallel target buffer and emits [start, end) index
// pairs for each run of positive samples. Tested as a free function so we can
// exercise edge cases (all-zero, all-positive, mid-zeros, single-sample runs)
// without spinning up a real chart.

#include <utility>
#include <vector>

TEST_CASE("segment_target_buf splits on every sample that is not positive",
          "[temp_graph][target_history]") {
    struct Row {
        const char* name;
        std::vector<int16_t> buf;
        std::vector<std::pair<int, int>> segments; // [first, end)
    };
    const Row rows[] = {
        {"empty", {}, {}},
        {"all zeros", {0, 0, 0, 0, 0}, {}},
        {"one positive run", {100, 200, 300, 400}, {{0, 4}}},
        {"gaps", {0, 0, 500, 600, 600, 0, 0, 800}, {{2, 5}, {7, 8}}},
        {"negative is a gap", {100, -50, 200, 0, 300}, {{0, 1}, {2, 3}, {4, 5}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(helix::temp_graph::detail::segment_target_buf(
                  row.buf.data(), static_cast<int>(row.buf.size())) == row.segments);
    }
}

// coalesce_target_runs (#979): a flat setpoint draws ONE dashed line. Each pair
// (a,b) means "draw a line from buffer index a to index b".
TEST_CASE("coalesce_target_runs merges flat runs and keeps the connectors",
          "[temp_graph][target_history]") {
    struct Row {
        const char* name;
        std::vector<int16_t> buf;
        int first, second;
        std::vector<std::pair<int, int>> runs;
    };
    const Row rows[] = {
        {"a single point", {250, 250, 250}, 1, 2, {}},
        {"an empty range", {250, 250, 250}, 2, 2, {}},
        {"flat", {250, 250, 250, 250, 250, 250}, 0, 6, {{0, 5}}},
        {"strictly varying", {100, 200, 300}, 0, 3, {{0, 1}, {1, 2}}},
        {"flat-step-flat", {200, 200, 200, 250, 250}, 0, 5, {{0, 2}, {2, 3}, {3, 4}}},
        {"a sub-range", {0, 250, 250, 250, 250, 0}, 1, 5, {{1, 4}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(helix::temp_graph::detail::coalesce_target_runs(row.buf.data(), row.first,
                                                              row.second) == row.runs);
    }
    CHECK(helix::temp_graph::detail::coalesce_target_runs(nullptr, 0, 5).empty());
}

// decimate_indices (#979) — compress a dense (1 Hz) history window down to the
// chart's point budget by time-bucketing, so a 20-min window fits in ~400
// points instead of 1200. Returns indices to keep (last sample per bucket,
// always including the most recent).

#include <cstdint>

// Forward declaration of the function under test (defined in temp_graph_controller.cpp).
namespace helix::temp_graph::detail {
std::vector<int> decimate_indices(const std::vector<int64_t>& timestamps_ms, int max_points);
}

TEST_CASE("decimate_indices fits a history window into the point budget",
          "[temp_graph][decimate]") {
    using helix::temp_graph::detail::decimate_indices;
    struct Row {
        const char* name;
        std::vector<int64_t> timestamps;
        int budget;
        std::vector<int> keep;
    };
    const Row rows[] = {
        {"empty", {}, 400, {}},
        {"no budget", {1, 2, 3}, 0, {}},
        {"under budget keeps all", {0, 1000, 2000, 3000}, 400, {0, 1, 2, 3}},
        {"no time span keeps the ends", std::vector<int64_t>(10, 5000), 4, {0, 9}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(decimate_indices(row.timestamps, row.budget) == row.keep);
    }

    // 1200 samples at 1 Hz (20 min) into at most 400 points, the newest kept.
    std::vector<int64_t> ts;
    for (int i = 0; i < 1200; i++)
        ts.push_back(static_cast<int64_t>(i) * 1000);
    const auto keep = decimate_indices(ts, 400);
    REQUIRE(keep.size() <= 400);
    REQUIRE(keep.size() >= 390); // buckets are near-evenly filled
    CHECK(keep.front() >= 0);
    CHECK(keep.back() == 1199);
    for (size_t i = 1; i < keep.size(); i++)
        REQUIRE(keep[i] > keep[i - 1]);
}

// Gradient cache dirty-tracking (#979: K2 Plus touch freeze)
//
// The gradient cache recomputes the per-column software fill only when the
// underlying data / viewport changed; otherwise it blits a cached buffer.
// These tests pin the "recompute only when necessary" guarantee by asserting
// the dirty flag transitions. They fail if dirty-tracking is removed.

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: only a change to the picture marks the gradient cache dirty",
                 "[temp_graph][gradient_cache]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);
    SeriesId s = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(s != SeriesId::None);
    ui_temp_graph_set_temp_range(graph, 0.0f, 300.0f);
    const uint32_t feats = ui_temp_graph_get_features(graph);
    REQUIRE((feats & TEMP_GRAPH_FEATURE_GRADIENTS) != 0);

    struct Row {
        const char* name;
        void (*change)(ui_temp_graph_t*, SeriesId, uint32_t features);
        bool dirty;
    };
    const Row rows[] = {
        {"a new sample",
         [](ui_temp_graph_t* g, SeriesId id, uint32_t) {
             ui_temp_graph_update_series(g, id, 100.0f);
         },
         true},
        {"a new range",
         [](ui_temp_graph_t* g, SeriesId, uint32_t) {
             ui_temp_graph_set_temp_range(g, 0.0f, 250.0f);
         },
         true},
        {"the same range again",
         [](ui_temp_graph_t* g, SeriesId, uint32_t) {
             ui_temp_graph_set_temp_range(g, 0.0f, 250.0f);
         },
         false},
        {"gradients off",
         [](ui_temp_graph_t* g, SeriesId, uint32_t f) {
             ui_temp_graph_set_features(g, f & ~TEMP_GRAPH_FEATURE_GRADIENTS);
         },
         true},
        {"gradients on",
         [](ui_temp_graph_t* g, SeriesId, uint32_t f) {
             ui_temp_graph_set_features(g, f | TEMP_GRAPH_FEATURE_GRADIENTS);
         },
         true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        // The real recompute happens in the draw callback; stand in for it.
        ui_temp_graph_mark_gradient_cache_clean(graph);
        REQUIRE_FALSE(ui_temp_graph_gradient_cache_is_dirty(graph));
        row.change(graph, s, feats);
        CHECK(ui_temp_graph_gradient_cache_is_dirty(graph) == row.dirty);
    }

    ui_temp_graph_destroy(graph);
}

// X-axis label cadence (label_tick_stride)
//
// The time axis picks its tick interval from elapsed time alone, so on a narrow
// chart the formatted times are wider than the space between ticks and the
// labels overprint each other. label_tick_stride decides how many base ticks to
// skip between drawn labels. Pure integer math - no LVGL, no fonts.

// Forward declaration of the function under test (defined in ui_temp_graph.cpp).
namespace helix::temp_graph::detail {
int label_tick_stride(int32_t plot_width, int tick_count, int32_t label_width, int32_t min_gap);
}

TEST_CASE("label_tick_stride thins the time labels until each has room", "[temp_graph][x_axis]") {
    struct Row {
        int32_t plot_width;
        int ticks;
        int32_t label_width, min_gap;
        int stride;
    };
    const Row rows[] = {
        {400, 4, 40, 6, 1}, // fits
        {400, 4, 94, 6, 1}, // exactly fits
        {200, 5, 56, 6, 2}, // every other label
        {200, 8, 56, 6, 3}, // twice the ticks, one more step
        {10, 5, 500, 6, 5}, // hopeless: a single label, not none
        {0, 4, 40, 6, 1},   // not laid out yet
        {-10, 4, 40, 6, 1}, // nonsense width
        {400, 1, 40, 6, 1}, // one label cannot collide
        {400, 0, 40, 6, 1}, // no ticks
        {400, 4, 0, 6, 1},  // unmeasurable label
    };
    for (const Row& row : rows) {
        CAPTURE(row.plot_width, row.ticks, row.label_width);
        CHECK(helix::temp_graph::detail::label_tick_stride(
                  row.plot_width, row.ticks, row.label_width, row.min_gap) == row.stride);
    }
}

// Y-axis label width
//
// The reserved width is measured against the resolved axis font instead of read
// from a per-size constant, because the font ladder scales per breakpoint while
// the constants do not - a 30px reservation wraps "300°" once font_xs resolves
// to 20px. The size table survives only as a floor.

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: Y-axis width is measured, not tabulated",
                 "[temp_graph][y_axis]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    ui_temp_graph_set_axis_size(graph, "xs"); // 30px table entry
    ui_temp_graph_set_temp_range(graph, 0.0f, 300.0f);
    ui_temp_graph_set_y_axis(graph, 100.0f, true);

    int32_t narrow = graph->y_axis_width;
    lv_point_t narrow_text;
    lv_text_get_size(&narrow_text, "300°", graph->axis_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    REQUIRE(narrow >= narrow_text.x); // widest label fits on one line
    REQUIRE(narrow >= 30);            // table entry is still the floor

    // Labels the table width could never hold must widen the reservation, and it
    // has to be re-derived when the range moves (the auto-range path does that
    // at runtime, long after set_axis_size ran).
    ui_temp_graph_set_temp_range(graph, 0.0f, 1000000.0f);
    ui_temp_graph_set_y_axis(graph, 500000.0f, true);

    lv_point_t wide_text;
    lv_text_get_size(&wide_text, "1000000°", graph->axis_font, 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    REQUIRE(graph->y_axis_width >= wide_text.x);
    REQUIRE(graph->y_axis_width > narrow);

    // Left padding follows the measurement, so the labels never sit under the plot.
    lv_obj_t* chart = ui_temp_graph_get_chart(graph);
    REQUIRE(lv_obj_get_style_pad_left(chart, LV_PART_MAIN) >= graph->y_axis_width);

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "ui_temp_graph: the gradient cache is rebuilt before a frame, freed while hidden",
                 "[temp_graph][gradient_cache]") {
    lv_obj_t* holder = lv_obj_create(test_screen());
    lv_obj_set_size(holder, 420, 220);
    ui_temp_graph_t* graph = ui_temp_graph_create(holder);
    REQUIRE(graph != nullptr);
    lv_obj_set_size(ui_temp_graph_get_chart(graph), 400, 200);
    SeriesId s = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(s != SeriesId::None);
    for (float t : {20.0f, 60.0f, 120.0f, 180.0f})
        ui_temp_graph_update_series(graph, s, t);
    REQUIRE(ui_temp_graph_gradient_cache_is_dirty(graph));
    // The frame that shows new data rebuilds the cache first.
    lv_refr_now(nullptr);
    CHECK_FALSE(ui_temp_graph_gradient_cache_is_dirty(graph));
    REQUIRE(graph->gradient_cache_buf != nullptr);

    lv_obj_set_hidden(holder, true);
    lv_refr_now(nullptr);
    CHECK(graph->gradient_cache_buf == nullptr);
    CHECK(lv_image_get_src(graph->gradient_canvas) == nullptr);

    lv_obj_set_hidden(holder, false);
    lv_refr_now(nullptr);
    REQUIRE(graph->gradient_cache_buf != nullptr);
    CHECK(lv_image_get_src(graph->gradient_canvas) == graph->gradient_cache_buf);
    CHECK_FALSE(ui_temp_graph_gradient_cache_is_dirty(graph));
    ui_temp_graph_destroy(graph);
}

namespace {
int g_invalid_image_src_logs = 0;
void count_invalid_image_src(lv_log_level_t level, const char* buf) {
    if (level >= LV_LOG_LEVEL_ERROR && buf != nullptr && std::strstr(buf, "invalid magic")) {
        ++g_invalid_image_src_logs;
    }
}
} // namespace

// A resized graph swaps its gradient buffer. The canvas reads its current image
// source while taking the new one, so the old buffer must still be alive then:
// freed first, LVGL reads freed memory. That read logs "invalid magic" only when
// the allocator has not handed the old block straight back for the new buffer,
// so the case also pins the order itself: allocated while the old buffer is
// alive, the new one cannot share its address.
TEST_CASE_METHOD(LVGLTestFixture,
                 "ui_temp_graph: a resize swaps the gradient buffer it still holds",
                 "[temp_graph][gradient_cache]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(test_screen());
    REQUIRE(graph != nullptr);
    lv_obj_t* chart = ui_temp_graph_get_chart(graph);
    lv_obj_set_size(chart, 400, 200);
    SeriesId s = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(s != SeriesId::None);
    for (float t : {20.0f, 60.0f, 120.0f, 180.0f})
        ui_temp_graph_update_series(graph, s, t);
    lv_refr_now(nullptr);
    REQUIRE(graph->gradient_cache_buf != nullptr);

    g_invalid_image_src_logs = 0;
    {
        helix::test::ScopedLvglPrintCb counting(&count_invalid_image_src);
        for (int32_t w : {380, 360, 340, 320, 300}) {
            CAPTURE(w);
            const int32_t old_w = graph->gradient_cache_w;
            const lv_draw_buf_t* old_buf = graph->gradient_cache_buf;
            lv_obj_set_size(chart, w, w / 2);
            ui_temp_graph_update_series(graph, s, 150.0f);
            lv_refr_now(nullptr);
            REQUIRE(graph->gradient_cache_w != old_w);
            CHECK(graph->gradient_cache_buf != old_buf);
            CHECK(lv_image_get_src(graph->gradient_canvas) == graph->gradient_cache_buf);
        }
    }

    CHECK(g_invalid_image_src_logs == 0);
    ui_temp_graph_destroy(graph);
}

// The render-start hook holds the graph pointer; a hook left behind on the
// display would run against a freed graph at the next frame.
TEST_CASE_METHOD(LVGLTestFixture, "ui_temp_graph: tearing a graph down leaves no display hook",
                 "[temp_graph][gradient_cache]") {
    lv_display_t* disp = lv_obj_get_display(test_screen());
    const uint32_t hooks = lv_display_get_event_count(disp);

    SECTION("destroyed through the graph API") {
        ui_temp_graph_t* graph = ui_temp_graph_create(test_screen());
        REQUIRE(graph != nullptr);
        REQUIRE(lv_display_get_event_count(disp) > hooks);
        ui_temp_graph_destroy(graph);
        CHECK(lv_display_get_event_count(disp) == hooks);
    }
    SECTION("chart deleted by its parent") {
        lv_obj_t* parent = lv_obj_create(test_screen());
        ui_temp_graph_t* graph = ui_temp_graph_create(parent);
        REQUIRE(graph != nullptr);
        REQUIRE(lv_display_get_event_count(disp) > hooks);
        lv_obj_delete(parent);
        CHECK(lv_display_get_event_count(disp) == hooks);
        ui_temp_graph_destroy(graph);
    }
}

// The legend is text: the plot (curves, fills, target lines) must never draw under it.
TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: legend row sits outside the plot area",
                 "[temp_graph][legend]") {
    // Home-tile extents at 800x480 (2x2, 4x4) and 480x320 (2x2).
    auto [w, h] = GENERATE(std::pair{234, 231}, std::pair{470, 464}, std::pair{166, 154});
    CAPTURE(w, h);

    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);
    lv_obj_t* chart = ui_temp_graph_get_chart(graph);
    lv_obj_set_size(chart, w, h);
    ui_temp_graph_set_axis_size(graph, "xs");
    SeriesId nozzle = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF0000));
    ui_temp_graph_add_series(graph, "Bed", lv_color_hex(0x00FFFF));
    ui_temp_graph_set_features(graph, TEMP_GRAPH_FEATURE_LINES | TEMP_GRAPH_FEATURE_GRADIENTS |
                                          TEMP_GRAPH_FEATURE_TARGET_LINES |
                                          TEMP_GRAPH_FEATURE_LEGEND | TEMP_GRAPH_FEATURE_Y_AXIS |
                                          TEMP_GRAPH_FEATURE_X_AXIS);
    lv_obj_update_layout(screen);

    auto plot_top = [&] {
        lv_area_t coords;
        lv_obj_get_coords(chart, &coords);
        return coords.y1 + lv_obj_get_style_pad_top(chart, LV_PART_MAIN);
    };

    lv_area_t row = helix::temp_graph::detail::temp_graph_legend_row(graph);
    REQUIRE(row.x2 >= row.x1);
    lv_area_t coords;
    lv_obj_get_coords(chart, &coords);
    CHECK(row.y1 >= coords.y1);
    CHECK(row.y2 < plot_top());

    // With one series visible there is no legend, and the plot takes its row back.
    int32_t top_with_legend = plot_top();
    ui_temp_graph_show_series(graph, nozzle, false);
    lv_obj_update_layout(screen);
    CHECK(helix::temp_graph::detail::temp_graph_legend_row(graph).x2 <
          helix::temp_graph::detail::temp_graph_legend_row(graph).x1);
    CHECK(plot_top() < top_with_legend);

    ui_temp_graph_show_series(graph, nozzle, true);
    lv_obj_update_layout(screen);
    CHECK(plot_top() == top_with_legend);

    ui_temp_graph_destroy(graph);
}

// Target line dashes (target_dash_pattern)
//
// The dashed target trace scales with the plot: the reference 6/4 on a 300px
// plot, finer on a small one so a home tile or a 480x272 screen does not draw
// a few coarse blotches, within 2/2 and 10/7.

TEST_CASE("target_dash_pattern scales with the plot's shorter side, within 2/2 and 10/7",
          "[temp_graph][dash]") {
    using helix::temp_graph::detail::target_dash_pattern;
    struct Row {
        int32_t w, h;
        int dash, gap;
    };
    const Row rows[] = {
        {380, 300, 6, 4},    // the reference plot
        {200, 105, 2, 2},    // a 480x272 overlay's plot
        {560, 400, 8, 5},    // a 1024x600 overlay's plot
        {0, 0, 2, 2},        // not laid out
        {4000, 4000, 10, 7}, // the cap
    };
    for (const Row& row : rows) {
        CAPTURE(row.w, row.h);
        const auto d = target_dash_pattern(row.w, row.h);
        CHECK(d.dash == row.dash);
        CHECK(d.gap == row.gap);
    }
    // A bigger plot never draws shorter dashes.
    int last = 0;
    for (int32_t side = 0; side <= 1200; side += 10) {
        const auto d = target_dash_pattern(side, side);
        CHECK(d.dash >= last);
        last = d.dash;
    }
}

// draw_gradient_cb's pending recompute holds the graph pointer, so destroy must
// retract it. The draw callback is private: this drives the timer it schedules on.
TEST_CASE_METHOD(LVGLTestFixture, "TempGraph: destroy retracts a pending gradient recompute",
                 "[ui][temp_graph][coalesced_timer]") {
    // Held in a shared_ptr so the flag outlives the graph.
    auto fired = std::make_shared<bool>(false);

    ui_temp_graph_t* graph = ui_temp_graph_create(test_screen());
    REQUIRE(graph != nullptr);
    graph->gradient_refresh.schedule_once([fired]() { *fired = true; });
    REQUIRE(graph->gradient_refresh.pending());

    ui_temp_graph_destroy(graph);

    process_lvgl(200);
    REQUIRE_FALSE(*fired);
}
