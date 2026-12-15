// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/temp_graph_internal.h"
#include "../../include/theme_manager.h"
#include "../../include/ui_temp_graph.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/process_async_timers.h"
#include "../ui_test_utils.h"
#include "lvgl/lvgl.h"
#include "lvgl/lvgl_private.h"
#include "misc/lv_timer_private.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

// Test fixture for temperature graph tests
class TempGraphTestFixture {
  public:
    TempGraphTestFixture() {
        // Initialize LVGL for testing (safe version avoids "already initialized" warnings)
        lv_init_safe();

        // Create a display for testing (headless)
        lv_display_t* disp = lv_display_create(800, 480);
        alignas(64) static lv_color_t buf1[800 * 10];
        lv_display_set_buffers(disp, buf1, NULL, sizeof(buf1), LV_DISPLAY_RENDER_MODE_PARTIAL);

        // Create a screen object to use as parent
        screen = lv_obj_create(NULL);
    }

    ~TempGraphTestFixture() {
        // Cleanup is handled by LVGL
    }

    lv_obj_t* screen;
};

// ============================================================================
// Core API Tests
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture, "Create and destroy graph", "[ui][core]") {
    SECTION("Create graph with valid parent") {
        ui_temp_graph_t* graph = ui_temp_graph_create(screen);

        REQUIRE(graph != nullptr);
        REQUIRE(ui_temp_graph_get_chart(graph) != nullptr);
        REQUIRE(graph->series_count == 0);
        REQUIRE(graph->next_series_id == 0);
        REQUIRE(graph->point_count == UI_TEMP_GRAPH_DEFAULT_POINTS);
        REQUIRE(graph->min_temp == UI_TEMP_GRAPH_DEFAULT_MIN_TEMP);
        REQUIRE(graph->max_temp == UI_TEMP_GRAPH_DEFAULT_MAX_TEMP);

        ui_temp_graph_destroy(graph);
    }

    SECTION("Create graph with NULL parent returns NULL") {
        ui_temp_graph_t* graph = ui_temp_graph_create(nullptr);
        REQUIRE(graph == nullptr);
    }

    SECTION("Destroy NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_destroy(nullptr));
    }

    SECTION("Get chart from NULL graph returns NULL") {
        lv_obj_t* chart = ui_temp_graph_get_chart(nullptr);
        REQUIRE(chart == nullptr);
    }
}

// L081 regression: ui_temp_graph_destroy must NOT call sync lv_obj_del on the chart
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

// ============================================================================
// Series Management Tests
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture, "Add series", "[ui][series]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Add single series returns valid ID") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        REQUIRE(id != SeriesId::None);
        REQUIRE(graph->series_count == 1);
        REQUIRE(graph->next_series_id == 1);
        REQUIRE(graph->series_meta[0].id == SeriesId{0});
        REQUIRE(graph->series_meta[0].chart_series != nullptr);
        REQUIRE(graph->series_meta[0].visible == true);
        REQUIRE(graph->series_meta[0].show_target == false);
        REQUIRE(strcmp(graph->series_meta[0].name, "Nozzle") == 0);
    }

    SECTION("Add multiple series with unique IDs") {
        SeriesId id1 = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        SeriesId id2 = ui_temp_graph_add_series(graph, "Bed", lv_color_hex(0x2196F3));
        SeriesId id3 = ui_temp_graph_add_series(graph, "Chamber", lv_color_hex(0x4CAF50));

        REQUIRE(id1 != SeriesId::None);
        REQUIRE(id2 != SeriesId::None);
        REQUIRE(id3 != SeriesId::None);
        REQUIRE(id1 != id2);
        REQUIRE(id2 != id3);
        REQUIRE(id1 != id3);
        REQUIRE(graph->series_count == 3);
        REQUIRE(graph->next_series_id == 3);
    }

    SECTION("Add series with NULL name fails") {
        SeriesId id = ui_temp_graph_add_series(graph, nullptr, lv_color_hex(0xFF5722));
        REQUIRE(id == SeriesId::None);
        REQUIRE(graph->series_count == 0);
    }

    SECTION("Add series to NULL graph fails") {
        SeriesId id = ui_temp_graph_add_series(nullptr, "Nozzle", lv_color_hex(0xFF5722));
        REQUIRE(id == SeriesId::None);
    }

    SECTION("Add up to max series") {
        SeriesId ids[UI_TEMP_GRAPH_MAX_SERIES];

        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            char name[32];
            snprintf(name, sizeof(name), "Series%d", i);
            ids[i] = ui_temp_graph_add_series(graph, name, lv_color_hex(0xFF5722 + i));
            REQUIRE(ids[i] != SeriesId::None);
        }

        REQUIRE(graph->series_count == UI_TEMP_GRAPH_MAX_SERIES);

        // Verify all IDs are unique
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            for (int j = i + 1; j < UI_TEMP_GRAPH_MAX_SERIES; j++) {
                REQUIRE(ids[i] != ids[j]);
            }
        }
    }

    SECTION("Exceeding max series fails") {
        // Add max series
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            char name[32];
            snprintf(name, sizeof(name), "Series%d", i);
            ui_temp_graph_add_series(graph, name, lv_color_hex(0xFF5722));
        }

        // Try to add one more
        SeriesId id = ui_temp_graph_add_series(graph, "Overflow", lv_color_hex(0xFF5722));
        REQUIRE(id == SeriesId::None);
        REQUIRE(graph->series_count == UI_TEMP_GRAPH_MAX_SERIES);
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Remove series", "[ui][series]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Remove existing series") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        REQUIRE(id != SeriesId::None);
        REQUIRE(graph->series_count == 1);

        ui_temp_graph_remove_series(graph, id);
        REQUIRE(graph->series_count == 0);
    }

    SECTION("Remove series from middle") {
        SeriesId id1 = ui_temp_graph_add_series(graph, "Series1", lv_color_hex(0xFF5722));
        SeriesId id2 = ui_temp_graph_add_series(graph, "Series2", lv_color_hex(0x2196F3));
        SeriesId id3 = ui_temp_graph_add_series(graph, "Series3", lv_color_hex(0x4CAF50));

        REQUIRE(graph->series_count == 3);

        ui_temp_graph_remove_series(graph, id2);
        REQUIRE(graph->series_count == 2);

        // Verify we can still use remaining series
        ui_temp_graph_update_series(graph, id1, 100.0f);
        ui_temp_graph_update_series(graph, id3, 200.0f);
    }

    SECTION("Remove invalid series ID does nothing") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        REQUIRE(id != SeriesId::None);
        REQUIRE(graph->series_count == 1);

        ui_temp_graph_remove_series(graph, SeriesId{999});
        REQUIRE(graph->series_count == 1);
    }

    SECTION("Remove from NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_remove_series(nullptr, SeriesId{0}));
    }

    SECTION("A handle past the slot count still resolves") {
        // Handles are never reused, so a graph whose series are rebuilt hands out
        // handles larger than UI_TEMP_GRAPH_MAX_SERIES while using one slot.
        SeriesId id = SeriesId::None;
        for (int i = 0; i <= UI_TEMP_GRAPH_MAX_SERIES; i++) {
            if (id != SeriesId::None) {
                ui_temp_graph_remove_series(graph, id);
            }
            id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        }
        REQUIRE(static_cast<int>(id) >= UI_TEMP_GRAPH_MAX_SERIES);
        REQUIRE(graph->series_count == 1);

        ui_temp_graph_remove_series(graph, id);
        CHECK(graph->series_count == 0);
    }

    SECTION("Remove already removed series is safe") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        ui_temp_graph_remove_series(graph, id);
        ui_temp_graph_remove_series(graph, id); // Remove again
        REQUIRE(graph->series_count == 0);
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Show/hide series", "[ui][series]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Hide visible series") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        REQUIRE(graph->series_meta[0].visible == true);

        ui_temp_graph_show_series(graph, id, false);
        REQUIRE(graph->series_meta[0].visible == false);
    }

    SECTION("Show hidden series") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        ui_temp_graph_show_series(graph, id, false);
        REQUIRE(graph->series_meta[0].visible == false);

        ui_temp_graph_show_series(graph, id, true);
        REQUIRE(graph->series_meta[0].visible == true);
    }

    SECTION("Show/hide invalid series ID does nothing") {
        REQUIRE_NOTHROW(ui_temp_graph_show_series(graph, SeriesId{999}, false));
    }

    SECTION("Show/hide on NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_show_series(nullptr, SeriesId{0}, false));
    }

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// Data Update Tests
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture, "Update series data (push mode)", "[ui][data]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Update single series with single value") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        REQUIRE_NOTHROW(ui_temp_graph_update_series(graph, id, 210.5f));
        REQUIRE(graph->series_count == 1);
    }

    SECTION("Update series multiple times") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        for (int i = 0; i < 10; i++) {
            ui_temp_graph_update_series(graph, id, 200.0f + i);
        }
        // Series still intact after multiple updates
        REQUIRE(graph->series_count == 1);
        REQUIRE(graph->series_meta[0].chart_series != nullptr);
    }

    SECTION("Update invalid series ID is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_update_series(graph, SeriesId{999}, 100.0f));
        REQUIRE(graph->series_count == 0);
    }

    SECTION("Update NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_update_series(nullptr, SeriesId{0}, 100.0f));
    }

    SECTION("Update with boundary values") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        REQUIRE_NOTHROW(ui_temp_graph_update_series(graph, id, 0.0f));
        REQUIRE_NOTHROW(ui_temp_graph_update_series(graph, id, 300.0f));
        REQUIRE_NOTHROW(ui_temp_graph_update_series(graph, id, -50.0f));
        REQUIRE_NOTHROW(ui_temp_graph_update_series(graph, id, 500.0f));
        REQUIRE(graph->series_count == 1);
        REQUIRE(graph->series_meta[0].chart_series != nullptr);
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Set series data (array mode)", "[ui][data]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Set data with valid array") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        float temps[] = {20.0f, 50.0f, 100.0f, 150.0f, 200.0f, 210.5f};
        REQUIRE_NOTHROW(ui_temp_graph_set_series_data(graph, id, temps, 6));
        REQUIRE(graph->series_count == 1);
        REQUIRE(graph->series_meta[0].chart_series != nullptr);
    }

    SECTION("Set data with array larger than point count") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        // Create array larger than default point count
        float* temps = new float[UI_TEMP_GRAPH_DEFAULT_POINTS + 100];
        for (int i = 0; i < UI_TEMP_GRAPH_DEFAULT_POINTS + 100; i++) {
            temps[i] = 20.0f + i * 0.5f;
        }

        REQUIRE_NOTHROW(
            ui_temp_graph_set_series_data(graph, id, temps, UI_TEMP_GRAPH_DEFAULT_POINTS + 100));
        // Series still intact after truncation
        REQUIRE(graph->series_count == 1);
        REQUIRE(graph->series_meta[0].chart_series != nullptr);
        delete[] temps;
    }

    SECTION("Set data with NULL array fails gracefully") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        REQUIRE_NOTHROW(ui_temp_graph_set_series_data(graph, id, nullptr, 10));
        // Series still exists despite invalid data
        REQUIRE(graph->series_count == 1);
    }

    SECTION("Set data with zero count fails gracefully") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        float temps[] = {100.0f};
        REQUIRE_NOTHROW(ui_temp_graph_set_series_data(graph, id, temps, 0));
        REQUIRE(graph->series_count == 1);
    }

    SECTION("Set data with negative count fails gracefully") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        float temps[] = {100.0f};
        REQUIRE_NOTHROW(ui_temp_graph_set_series_data(graph, id, temps, -5));
        REQUIRE(graph->series_count == 1);
    }

    SECTION("Set data on NULL graph is safe") {
        float temps[] = {100.0f};
        REQUIRE_NOTHROW(ui_temp_graph_set_series_data(nullptr, SeriesId{0}, temps, 1));
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Clear graph data", "[ui][data]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Clear all series data") {
        SeriesId id1 = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        SeriesId id2 = ui_temp_graph_add_series(graph, "Bed", lv_color_hex(0x2196F3));

        // Add some data
        ui_temp_graph_update_series(graph, id1, 210.0f);
        ui_temp_graph_update_series(graph, id2, 60.0f);

        ui_temp_graph_clear(graph);

        // Series should still exist, just data cleared
        REQUIRE(graph->series_count == 2);
    }

    SECTION("Clear NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_clear(nullptr));
    }

    SECTION("Clear empty graph is safe") {
        ui_temp_graph_clear(graph);
        REQUIRE(graph->series_count == 0);
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Clear individual series data", "[ui][data]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Clear single series") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        ui_temp_graph_update_series(graph, id, 210.0f);

        ui_temp_graph_clear_series(graph, id);

        // Series should still exist
        REQUIRE(graph->series_count == 1);
    }

    SECTION("Clear one series leaves others intact") {
        SeriesId id1 = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        SeriesId id2 = ui_temp_graph_add_series(graph, "Bed", lv_color_hex(0x2196F3));

        ui_temp_graph_update_series(graph, id1, 210.0f);
        ui_temp_graph_update_series(graph, id2, 60.0f);

        ui_temp_graph_clear_series(graph, id1);

        REQUIRE(graph->series_count == 2);
    }

    SECTION("Clear invalid series ID is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_clear_series(graph, SeriesId{999}));
        REQUIRE(graph->series_count == 0);
    }

    SECTION("Clear on NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_clear_series(nullptr, SeriesId{0}));
    }

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// Target Temperature Tests
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture, "Set series target temperature", "[ui][target]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Set target temperature with visibility") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        ui_temp_graph_set_series_target(graph, id, 210.0f, true);

        REQUIRE(graph->series_meta[0].target_temp == 210.0f);
        REQUIRE(graph->series_meta[0].show_target == true);
    }

    SECTION("Set target temperature without showing") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        ui_temp_graph_set_series_target(graph, id, 210.0f, false);

        REQUIRE(graph->series_meta[0].target_temp == 210.0f);
        REQUIRE(graph->series_meta[0].show_target == false);
    }

    SECTION("Update target temperature") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        ui_temp_graph_set_series_target(graph, id, 200.0f, true);
        REQUIRE(graph->series_meta[0].target_temp == 200.0f);

        ui_temp_graph_set_series_target(graph, id, 220.0f, true);
        REQUIRE(graph->series_meta[0].target_temp == 220.0f);
    }

    SECTION("Set target with boundary values") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        ui_temp_graph_set_series_target(graph, id, 0.0f, true);
        REQUIRE(graph->series_meta[0].target_temp == 0.0f);

        ui_temp_graph_set_series_target(graph, id, 300.0f, true);
        REQUIRE(graph->series_meta[0].target_temp == 300.0f);
    }

    SECTION("Set target on invalid series ID is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_set_series_target(graph, SeriesId{999}, 210.0f, true));
        REQUIRE(graph->series_count == 0);
    }

    SECTION("Set target on NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_set_series_target(nullptr, SeriesId{0}, 210.0f, true));
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Show/hide target temperature", "[ui][target]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Show target temperature") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        ui_temp_graph_set_series_target(graph, id, 210.0f, false);
        REQUIRE(graph->series_meta[0].show_target == false);

        ui_temp_graph_show_target(graph, id, true);
        REQUIRE(graph->series_meta[0].show_target == true);
    }

    SECTION("Hide target temperature") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        ui_temp_graph_set_series_target(graph, id, 210.0f, true);
        REQUIRE(graph->series_meta[0].show_target == true);

        ui_temp_graph_show_target(graph, id, false);
        REQUIRE(graph->series_meta[0].show_target == false);
    }

    SECTION("Show/hide on invalid series ID is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_show_target(graph, SeriesId{999}, true));
        REQUIRE(graph->series_count == 0);
    }

    SECTION("Show/hide on NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_show_target(nullptr, SeriesId{0}, true));
    }

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// Configuration Tests
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture, "Set temperature range", "[ui][config]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Set valid temperature range") {
        ui_temp_graph_set_temp_range(graph, 0.0f, 250.0f);

        REQUIRE(graph->min_temp == 0.0f);
        REQUIRE(graph->max_temp == 250.0f);
    }

    SECTION("Set custom temperature range") {
        ui_temp_graph_set_temp_range(graph, -50.0f, 500.0f);

        REQUIRE(graph->min_temp == -50.0f);
        REQUIRE(graph->max_temp == 500.0f);
    }

    SECTION("Invalid range (min >= max) is rejected") {
        float original_min = graph->min_temp;
        float original_max = graph->max_temp;

        ui_temp_graph_set_temp_range(graph, 100.0f, 50.0f);

        // Should not change
        REQUIRE(graph->min_temp == original_min);
        REQUIRE(graph->max_temp == original_max);
    }

    SECTION("Invalid range (min == max) is rejected") {
        float original_min = graph->min_temp;
        float original_max = graph->max_temp;

        ui_temp_graph_set_temp_range(graph, 100.0f, 100.0f);

        // Should not change
        REQUIRE(graph->min_temp == original_min);
        REQUIRE(graph->max_temp == original_max);
    }

    SECTION("Set range on NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_set_temp_range(nullptr, 0.0f, 250.0f));
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Set point count", "[ui][config]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Set valid point count") {
        ui_temp_graph_set_point_count(graph, 600);
        REQUIRE(graph->point_count == 600);
    }

    SECTION("Set point count to 1") {
        ui_temp_graph_set_point_count(graph, 1);
        REQUIRE(graph->point_count == 1);
    }

    SECTION("Set point count to large value") {
        ui_temp_graph_set_point_count(graph, 10000);
        REQUIRE(graph->point_count == 10000);
    }

    SECTION("Invalid point count (zero) is rejected") {
        int original_count = graph->point_count;

        ui_temp_graph_set_point_count(graph, 0);

        // Should not change
        REQUIRE(graph->point_count == original_count);
    }

    SECTION("Invalid point count (negative) is rejected") {
        int original_count = graph->point_count;

        ui_temp_graph_set_point_count(graph, -100);

        // Should not change
        REQUIRE(graph->point_count == original_count);
    }

    SECTION("Set point count on NULL graph is safe") {
        REQUIRE_NOTHROW(ui_temp_graph_set_point_count(nullptr, 600));
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Set series gradient", "[ui][config]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Set custom gradient opacities") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        ui_temp_graph_set_series_gradient(graph, id, LV_OPA_80, LV_OPA_20);

        REQUIRE(graph->series_meta[0].gradient_bottom_opa == LV_OPA_80);
        REQUIRE(graph->series_meta[0].gradient_top_opa == LV_OPA_20);
    }

    SECTION("Set gradient to full opacity") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        ui_temp_graph_set_series_gradient(graph, id, LV_OPA_COVER, LV_OPA_COVER);

        REQUIRE(graph->series_meta[0].gradient_bottom_opa == LV_OPA_COVER);
        REQUIRE(graph->series_meta[0].gradient_top_opa == LV_OPA_COVER);
    }

    SECTION("Set gradient to transparent") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        ui_temp_graph_set_series_gradient(graph, id, LV_OPA_TRANSP, LV_OPA_TRANSP);

        REQUIRE(graph->series_meta[0].gradient_bottom_opa == LV_OPA_TRANSP);
        REQUIRE(graph->series_meta[0].gradient_top_opa == LV_OPA_TRANSP);
    }

    SECTION("Set gradient on invalid series ID is safe") {
        REQUIRE_NOTHROW(
            ui_temp_graph_set_series_gradient(graph, SeriesId{999}, LV_OPA_50, LV_OPA_10));
        REQUIRE(graph->series_count == 0);
    }

    SECTION("Set gradient on NULL graph is safe") {
        REQUIRE_NOTHROW(
            ui_temp_graph_set_series_gradient(nullptr, SeriesId{0}, LV_OPA_50, LV_OPA_10));
    }

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// Integration Tests
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture, "Complete workflow scenarios", "[ui][integration]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Typical heating profile") {
        // Add nozzle series
        SeriesId nozzle_id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        REQUIRE(nozzle_id != SeriesId::None);

        // Set target temperature
        ui_temp_graph_set_series_target(graph, nozzle_id, 210.0f, true);

        // Simulate heating from 20°C to 210°C
        for (int temp = 20; temp <= 210; temp += 10) {
            ui_temp_graph_update_series(graph, nozzle_id, (float)temp);
        }

        // Verify state
        REQUIRE(graph->series_count == 1);
        REQUIRE(graph->series_meta[0].target_temp == 210.0f);
        REQUIRE(graph->series_meta[0].show_target == true);
    }

    SECTION("Multi-heater monitoring") {
        // Add multiple heaters
        SeriesId nozzle_id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        SeriesId bed_id = ui_temp_graph_add_series(graph, "Bed", lv_color_hex(0x2196F3));
        SeriesId chamber_id = ui_temp_graph_add_series(graph, "Chamber", lv_color_hex(0x4CAF50));

        REQUIRE(nozzle_id != SeriesId::None);
        REQUIRE(bed_id != SeriesId::None);
        REQUIRE(chamber_id != SeriesId::None);

        // Set targets
        ui_temp_graph_set_series_target(graph, nozzle_id, 210.0f, true);
        ui_temp_graph_set_series_target(graph, bed_id, 60.0f, true);
        ui_temp_graph_set_series_target(graph, chamber_id, 40.0f, false);

        // Update temperatures
        ui_temp_graph_update_series(graph, nozzle_id, 205.3f);
        ui_temp_graph_update_series(graph, bed_id, 58.7f);
        ui_temp_graph_update_series(graph, chamber_id, 35.2f);

        REQUIRE(graph->series_count == 3);
    }

    SECTION("Series removal and re-addition") {
        SeriesId id1 = ui_temp_graph_add_series(graph, "Series1", lv_color_hex(0xFF5722));
        SeriesId id2 = ui_temp_graph_add_series(graph, "Series2", lv_color_hex(0x2196F3));

        // Remove first series
        ui_temp_graph_remove_series(graph, id1);
        REQUIRE(graph->series_count == 1);

        // Add new series (should reuse slot)
        SeriesId id3 = ui_temp_graph_add_series(graph, "Series3", lv_color_hex(0x4CAF50));
        REQUIRE(id3 != SeriesId::None);
        REQUIRE(graph->series_count == 2);

        // Verify second series still works
        ui_temp_graph_update_series(graph, id2, 100.0f);
        ui_temp_graph_update_series(graph, id3, 200.0f);
    }

    SECTION("Bulk data update") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));

        // Create historical temperature data
        const int count = 100;
        float temps[count];
        for (int i = 0; i < count; i++) {
            temps[i] = 20.0f + (190.0f / count) * i; // Heat from 20 to 210
        }

        // Set all at once
        ui_temp_graph_set_series_data(graph, id, temps, count);

        REQUIRE(graph->series_count == 1);
    }

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "Stress tests", "[ui][stress]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SECTION("Large data updates") {
        SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF5722));
        REQUIRE(id != SeriesId::None);

        // Push many data points
        for (int i = 0; i < 1000; i++) {
            ui_temp_graph_update_series(graph, id, 20.0f + (i % 200));
        }

        // No crash = success
        REQUIRE(graph->series_count == 1);
    }

    SECTION("Rapid configuration changes") {
        SeriesId id = ui_temp_graph_add_series(graph, "Test", lv_color_hex(0xFF5722));
        REQUIRE(id != SeriesId::None);

        // Rapidly change configuration
        for (int i = 0; i < 100; i++) {
            ui_temp_graph_set_series_target(graph, id, 100.0f + i, true);
            ui_temp_graph_show_series(graph, id, i % 2 == 0);
            ui_temp_graph_set_series_gradient(graph, id, LV_OPA_50 + i % 50, LV_OPA_10);
            ui_temp_graph_update_series(graph, id, 50.0f + i);
        }

        REQUIRE(graph->series_count == 1);
    }

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// Over-range Point Masking Tests
// ============================================================================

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
    int32_t* y_data = lv_chart_get_y_array(graph->chart, graph->series_meta[0].chart_series);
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

// ============================================================================
// Target History Buffer Lifecycle Tests
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: target buffer allocated on add_series",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(id != SeriesId::None);

    bool found = false;
    for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
        if (g->series_meta[i].chart_series && g->series_meta[i].id == id) {
            REQUIRE(g->series_meta[i].target_deci_buf != nullptr);
            REQUIRE(g->series_meta[i].target_head == 0);
            for (int j = 0; j < g->point_count; j++) {
                REQUIRE(g->series_meta[i].target_deci_buf[j] == 0);
            }
            found = true;
            break;
        }
    }
    REQUIRE(found);

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: target buffer freed on remove_series",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    SeriesId id = ui_temp_graph_add_series(g, "Bed", lv_color_hex(0x44FF44));
    REQUIRE(id != SeriesId::None);

    ui_temp_graph_remove_series(g, id);

    for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
        REQUIRE(g->series_meta[i].target_deci_buf == nullptr);
    }

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: set_point_count reallocs all target buffers",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    const int original_count = g->point_count;
    REQUIRE(original_count > 200); // both resizes below have to be real resizes

    SeriesId id_a = ui_temp_graph_add_series(g, "A", lv_color_hex(0xFF0000));
    SeriesId id_b = ui_temp_graph_add_series(g, "B", lv_color_hex(0x00FF00));
    REQUIRE(id_a != SeriesId::None);
    REQUIRE(id_b != SeriesId::None);

    // Run a check over every live series, asserting that both of them were seen.
    auto for_each_live_series = [&](auto&& check) {
        int seen = 0;
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            if (!g->series_meta[i].chart_series)
                continue;
            check(g->series_meta[i]);
            seen++;
        }
        REQUIRE(seen == 2);
    };

    auto zeros_in = [](const int16_t* buf, int n) {
        int zeros = 0;
        for (int i = 0; i < n; i++) {
            if (buf[i] == 0)
                zeros++;
        }
        return zeros;
    };

    for_each_live_series([&](const ui_temp_series_meta_t& m) {
        REQUIRE(m.target_deci_buf != nullptr);
        REQUIRE(m.target_cap == original_count);
        REQUIRE(m.target_head == 0);
    });

    // Dirty both buffers with real history, so a surviving allocation is
    // distinguishable from a fresh one by its contents alone.
    const int dirty_samples = 150;
    ui_temp_graph_set_current_target(g, id_a, 220.0f, true);
    ui_temp_graph_set_current_target(g, id_b, 60.0f, true);
    for (int i = 0; i < dirty_samples; i++) {
        ui_temp_graph_update_series(g, id_a, 200.0f);
        ui_temp_graph_update_series(g, id_b, 55.0f);
    }
    for_each_live_series([&](const ui_temp_series_meta_t& m) {
        REQUIRE(m.target_head == dirty_samples);
        REQUIRE(zeros_in(m.target_deci_buf, dirty_samples) == 0);
    });

    // Shrink.
    const int shrunk = 100;
    ui_temp_graph_set_point_count(g, shrunk);
    REQUIRE(g->point_count == shrunk);

    for_each_live_series([&](const ui_temp_series_meta_t& m) {
        REQUIRE(m.target_deci_buf != nullptr);

        // target_cap is written only where the buffer is actually allocated, so
        // it is what proves the per-series realloc ran rather than just the
        // graph-level bookkeeping. A pointer comparison cannot stand in for it:
        // whether new[] hands back the block delete[] just released is an
        // allocator coincidence, not a property of the feature.
        REQUIRE(m.target_cap == shrunk);

        // Fresh allocation, so the dirtied history is gone and the whole buffer
        // reads as the "heater off" sentinel.
        REQUIRE(m.target_head == 0);
        REQUIRE(zeros_in(m.target_deci_buf, shrunk) == shrunk);
    });

    // Grow. This is the direction where a stale capacity is a heap overflow
    // rather than a lost history, since every write into the buffer bounds
    // itself by target_cap.
    const int grown = 500;
    ui_temp_graph_set_point_count(g, grown);
    REQUIRE(g->point_count == grown);

    for_each_live_series([&](const ui_temp_series_meta_t& m) {
        REQUIRE(m.target_deci_buf != nullptr);
        REQUIRE(m.target_cap == grown);
        REQUIRE(m.target_head == 0);
        REQUIRE(zeros_in(m.target_deci_buf, grown) == grown);
    });

    // Fill to the new capacity. The assertions above prove the buffer was
    // reallocated; writing to the top of it is what proves the write path bounds
    // itself by the new capacity rather than the old one. target_head caps at
    // target_cap, and the last slot holds the most recent sample.
    ui_temp_graph_set_current_target(g, id_a, 10.0f, true);
    ui_temp_graph_set_current_target(g, id_b, 10.0f, true);
    for (int i = 0; i < grown; i++) {
        ui_temp_graph_update_series(g, id_a, 1.0f);
        ui_temp_graph_update_series(g, id_b, 1.0f);
    }

    for_each_live_series([&](const ui_temp_series_meta_t& m) {
        REQUIRE(m.target_head == grown);
        REQUIRE(m.target_deci_buf[grown - 1] == 100);
    });

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: update_series pushes current target into buffer",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(id != SeriesId::None);

    auto get_meta = [&]() -> ui_temp_series_meta_t* {
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            if (g->series_meta[i].chart_series && g->series_meta[i].id == id)
                return &g->series_meta[i];
        }
        return nullptr;
    };

    // Heater off → push three samples → all target slots should be 0.
    ui_temp_graph_update_series(g, id, 25.0f);
    ui_temp_graph_update_series(g, id, 26.0f);
    ui_temp_graph_update_series(g, id, 27.0f);

    auto* m = get_meta();
    REQUIRE(m != nullptr);
    REQUIRE(m->target_head == 3);
    REQUIRE(m->target_deci_buf[0] == 0);
    REQUIRE(m->target_deci_buf[1] == 0);
    REQUIRE(m->target_deci_buf[2] == 0);

    // Set target then push two more — those slots should record 220.0 (deci = 2200)
    m->target_temp = 220.0f;
    m->show_target = true;
    ui_temp_graph_update_series(g, id, 100.0f);
    ui_temp_graph_update_series(g, id, 150.0f);

    REQUIRE(m->target_head == 5);
    REQUIRE(m->target_deci_buf[3] == 2200);
    REQUIRE(m->target_deci_buf[4] == 2200);

    // Turn heater off → next push records 0 (segment break sentinel)
    m->target_temp = 0.0f;
    ui_temp_graph_update_series(g, id, 145.0f);

    REQUIRE(m->target_head == 6);
    REQUIRE(m->target_deci_buf[5] == 0);

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: target buffer shifts left when full",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    // Shrink to a tractable size for the test.
    ui_temp_graph_set_point_count(g, 4);

    SeriesId id = ui_temp_graph_add_series(g, "X", lv_color_hex(0x123456));
    REQUIRE(id != SeriesId::None);

    auto get_meta = [&]() -> ui_temp_series_meta_t* {
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            if (g->series_meta[i].chart_series && g->series_meta[i].id == id)
                return &g->series_meta[i];
        }
        return nullptr;
    };

    auto* m = get_meta();
    REQUIRE(m != nullptr);
    m->show_target = true;

    // Push 4 samples with increasing target values.
    m->target_temp = 10.0f;
    ui_temp_graph_update_series(g, id, 1.0f);
    m->target_temp = 20.0f;
    ui_temp_graph_update_series(g, id, 2.0f);
    m->target_temp = 30.0f;
    ui_temp_graph_update_series(g, id, 3.0f);
    m->target_temp = 40.0f;
    ui_temp_graph_update_series(g, id, 4.0f);

    REQUIRE(m->target_head == 4);
    REQUIRE(m->target_deci_buf[0] == 100);
    REQUIRE(m->target_deci_buf[3] == 400);

    // Push 5th → oldest shifts off
    m->target_temp = 50.0f;
    ui_temp_graph_update_series(g, id, 5.0f);

    REQUIRE(m->target_head == 4);          // capped
    REQUIRE(m->target_deci_buf[0] == 200); // was 100, shifted off
    REQUIRE(m->target_deci_buf[1] == 300);
    REQUIRE(m->target_deci_buf[2] == 400);
    REQUIRE(m->target_deci_buf[3] == 500);

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: set_current_target stages without pushing to buffer",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    SeriesId id = ui_temp_graph_add_series(g, "N", lv_color_hex(0xFF0000));
    REQUIRE(id != SeriesId::None);

    auto get_meta = [&]() -> ui_temp_series_meta_t* {
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            if (g->series_meta[i].chart_series && g->series_meta[i].id == id)
                return &g->series_meta[i];
        }
        return nullptr;
    };
    auto* m = get_meta();
    REQUIRE(m != nullptr);

    // Set current target three times back-to-back (simulating multiple observer fires
    // between actuals samples). The buffer must remain untouched.
    ui_temp_graph_set_current_target(g, id, 100.0f, true);
    ui_temp_graph_set_current_target(g, id, 150.0f, true);
    ui_temp_graph_set_current_target(g, id, 220.0f, true);

    REQUIRE(m->target_temp == Catch::Approx(220.0f));
    REQUIRE(m->show_target == true);
    REQUIRE(m->target_head == 0); // No buffer pushes.

    // Now one actuals push should capture the latest (220), not any intermediate.
    ui_temp_graph_update_series(g, id, 50.0f);
    REQUIRE(m->target_head == 1);
    REQUIRE(m->target_deci_buf[0] == 2200);

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: set_series_data_with_targets populates both buffers",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    SeriesId id = ui_temp_graph_add_series(g, "N", lv_color_hex(0xFF0000));
    REQUIRE(id != SeriesId::None);

    auto get_meta = [&]() -> ui_temp_series_meta_t* {
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            if (g->series_meta[i].chart_series && g->series_meta[i].id == id)
                return &g->series_meta[i];
        }
        return nullptr;
    };

    const float temps[] = {25.0f, 30.0f, 100.0f, 200.0f, 210.0f};
    const float targets[] = {0.0f, 0.0f, 220.0f, 220.0f, 220.0f};
    ui_temp_graph_set_series_data_with_targets(g, id, temps, targets, 5);

    auto* m = get_meta();
    REQUIRE(m != nullptr);
    REQUIRE(m->target_head == 5);
    REQUIRE(m->target_deci_buf[0] == 0);
    REQUIRE(m->target_deci_buf[1] == 0);
    REQUIRE(m->target_deci_buf[2] == 2200);
    REQUIRE(m->target_deci_buf[3] == 2200);
    REQUIRE(m->target_deci_buf[4] == 2200);

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: clear_series zeroes target buffer",
                 "[temp_graph][target_history]") {
    ui_temp_graph_t* g = ui_temp_graph_create(screen);
    REQUIRE(g != nullptr);

    SeriesId id = ui_temp_graph_add_series(g, "X", lv_color_hex(0xFF0000));
    REQUIRE(id != SeriesId::None);

    auto get_meta = [&]() -> ui_temp_series_meta_t* {
        for (int i = 0; i < UI_TEMP_GRAPH_MAX_SERIES; i++) {
            if (g->series_meta[i].chart_series && g->series_meta[i].id == id)
                return &g->series_meta[i];
        }
        return nullptr;
    };
    auto* m = get_meta();
    m->show_target = true;
    m->target_temp = 200.0f;

    ui_temp_graph_update_series(g, id, 100.0f);
    ui_temp_graph_update_series(g, id, 110.0f);
    REQUIRE(m->target_head == 2);
    REQUIRE(m->target_deci_buf[0] == 2000);

    ui_temp_graph_clear_series(g, id);

    REQUIRE(m->target_head == 0);
    for (int i = 0; i < g->point_count; i++) {
        REQUIRE(m->target_deci_buf[i] == 0);
    }

    ui_temp_graph_destroy(g);
}

// =============================================================================
// Target history segmenter (pure logic, no LVGL)
// =============================================================================
//
// The segmenter walks the parallel target buffer and emits [start, end) index
// pairs for each run of positive samples. Tested as a free function so we can
// exercise edge cases (all-zero, all-positive, mid-zeros, single-sample runs)
// without spinning up a real chart.

#include <utility>
#include <vector>

TEST_CASE("segment_target_buf: empty input yields no segments", "[temp_graph][target_history]") {
    auto segs = helix::temp_graph_internal::segment_target_buf(nullptr, 0);
    REQUIRE(segs.empty());

    int16_t buf[1] = {0};
    segs = helix::temp_graph_internal::segment_target_buf(buf, 0);
    REQUIRE(segs.empty());
}

TEST_CASE("segment_target_buf: all zeros yields no segments", "[temp_graph][target_history]") {
    int16_t buf[5] = {0, 0, 0, 0, 0};
    auto segs = helix::temp_graph_internal::segment_target_buf(buf, 5);
    REQUIRE(segs.empty());
}

TEST_CASE("segment_target_buf: single all-positive run yields one segment",
          "[temp_graph][target_history]") {
    int16_t buf[4] = {100, 200, 300, 400};
    auto segs = helix::temp_graph_internal::segment_target_buf(buf, 4);
    REQUIRE(segs.size() == 1);
    REQUIRE(segs[0].first == 0);
    REQUIRE(segs[0].second == 4); // exclusive end
}

TEST_CASE("segment_target_buf: gap in the middle splits into two segments",
          "[temp_graph][target_history]") {
    int16_t buf[8] = {0, 0, 500, 600, 600, 0, 0, 800};
    auto segs = helix::temp_graph_internal::segment_target_buf(buf, 8);
    REQUIRE(segs.size() == 2);
    REQUIRE(segs[0].first == 2);
    REQUIRE(segs[0].second == 5);
    REQUIRE(segs[1].first == 7);
    REQUIRE(segs[1].second == 8);
}

TEST_CASE("segment_target_buf: negative values treated as gaps too",
          "[temp_graph][target_history]") {
    int16_t buf[5] = {100, -50, 200, 0, 300};
    auto segs = helix::temp_graph_internal::segment_target_buf(buf, 5);
    REQUIRE(segs.size() == 3);
    REQUIRE(segs[0] == std::make_pair(0, 1));
    REQUIRE(segs[1] == std::make_pair(2, 3));
    REQUIRE(segs[2] == std::make_pair(4, 5));
}

// ============================================================================
// coalesce_target_runs (#979) — collapse equal-value runs of the target step
// trace into single line segments so a flat setpoint draws ONE dashed line
// instead of one sub-pixel line per buffer sample. Each returned pair (a,b)
// means "draw a line from buffer index a to index b"; the union of these pairs
// is geometrically identical to connecting every consecutive sample.
// ============================================================================

TEST_CASE("coalesce_target_runs: fewer than two points yields nothing",
          "[temp_graph][target_history]") {
    int16_t buf[3] = {250, 250, 250};
    REQUIRE(helix::temp_graph_internal::coalesce_target_runs(nullptr, 0, 5).empty());
    REQUIRE(helix::temp_graph_internal::coalesce_target_runs(buf, 1, 2).empty()); // single point
    REQUIRE(helix::temp_graph_internal::coalesce_target_runs(buf, 2, 2).empty()); // empty range
}

TEST_CASE("coalesce_target_runs: flat run collapses to one segment",
          "[temp_graph][target_history]") {
    int16_t buf[6] = {250, 250, 250, 250, 250, 250};
    auto runs = helix::temp_graph_internal::coalesce_target_runs(buf, 0, 6);
    REQUIRE(runs.size() == 1);
    REQUIRE(runs[0] == std::make_pair(0, 5)); // one line spanning the whole flat run
}

TEST_CASE("coalesce_target_runs: strictly varying samples are not merged",
          "[temp_graph][target_history]") {
    // No two consecutive values equal → identical to point-to-point connectors.
    int16_t buf[3] = {100, 200, 300};
    auto runs = helix::temp_graph_internal::coalesce_target_runs(buf, 0, 3);
    REQUIRE(runs.size() == 2);
    REQUIRE(runs[0] == std::make_pair(0, 1));
    REQUIRE(runs[1] == std::make_pair(1, 2));
}

TEST_CASE("coalesce_target_runs: flat-step-flat keeps the connector, merges the flats",
          "[temp_graph][target_history]") {
    // 200,200,200 -> step -> 250,250 : horizontal run, connector, horizontal run.
    int16_t buf[5] = {200, 200, 200, 250, 250};
    auto runs = helix::temp_graph_internal::coalesce_target_runs(buf, 0, 5);
    REQUIRE(runs.size() == 3);
    REQUIRE(runs[0] == std::make_pair(0, 2)); // flat run 200
    REQUIRE(runs[1] == std::make_pair(2, 3)); // connector 200 -> 250
    REQUIRE(runs[2] == std::make_pair(3, 4)); // flat run 250
}

TEST_CASE("coalesce_target_runs: respects a sub-range [first,second)",
          "[temp_graph][target_history]") {
    int16_t buf[6] = {0, 250, 250, 250, 250, 0};
    auto runs = helix::temp_graph_internal::coalesce_target_runs(buf, 1, 5);
    REQUIRE(runs.size() == 1);
    REQUIRE(runs[0] == std::make_pair(1, 4)); // flat run within the segment only
}

// ============================================================================
// decimate_indices (#979) — compress a dense (1 Hz) history window down to the
// chart's point budget by time-bucketing, so a 20-min window fits in ~400
// points instead of 1200. Returns indices to keep (last sample per bucket,
// always including the most recent).
// ============================================================================

#include <cstdint>

// Forward declaration of the function under test (defined in temp_graph_controller.cpp).
namespace helix::temp_graph_internal {
std::vector<int> decimate_indices(const std::vector<int64_t>& timestamps_ms, int max_points);
}

TEST_CASE("decimate_indices: empty / non-positive budget yields nothing",
          "[temp_graph][decimate]") {
    REQUIRE(helix::temp_graph_internal::decimate_indices({}, 400).empty());
    REQUIRE(helix::temp_graph_internal::decimate_indices({1, 2, 3}, 0).empty());
}

TEST_CASE("decimate_indices: fewer samples than budget keeps all", "[temp_graph][decimate]") {
    std::vector<int64_t> ts = {0, 1000, 2000, 3000};
    auto keep = helix::temp_graph_internal::decimate_indices(ts, 400);
    REQUIRE(keep.size() == 4);
    REQUIRE(keep == std::vector<int>({0, 1, 2, 3}));
}

TEST_CASE("decimate_indices: all-equal timestamps keep endpoints only", "[temp_graph][decimate]") {
    std::vector<int64_t> ts(10, 5000); // span 0
    auto keep = helix::temp_graph_internal::decimate_indices(ts, 4);
    REQUIRE(keep.size() == 2);
    REQUIRE(keep.front() == 0);
    REQUIRE(keep.back() == 9);
}

TEST_CASE("decimate_indices: dense window compresses to <= budget, keeps newest",
          "[temp_graph][decimate]") {
    // 1200 samples at 1 Hz (20 min) -> at most 400 points, most recent retained.
    std::vector<int64_t> ts;
    ts.reserve(1200);
    for (int i = 0; i < 1200; i++)
        ts.push_back(static_cast<int64_t>(i) * 1000);
    auto keep = helix::temp_graph_internal::decimate_indices(ts, 400);

    REQUIRE(!keep.empty());
    REQUIRE(keep.size() <= 400);
    REQUIRE(keep.size() >= 390);  // buckets are near-evenly filled
    REQUIRE(keep.back() == 1199); // newest sample always kept
    // strictly increasing
    for (size_t i = 1; i < keep.size(); i++)
        REQUIRE(keep[i] > keep[i - 1]);
    // every index in range
    for (int idx : keep)
        REQUIRE((idx >= 0 && idx < 1200));
}

// ============================================================================
// Gradient cache dirty-tracking (#979: K2 Plus touch freeze)
//
// The gradient cache recomputes the per-column software fill only when the
// underlying data / viewport changed; otherwise it blits a cached buffer.
// These tests pin the "recompute only when necessary" guarantee by asserting
// the dirty flag transitions. They fail if dirty-tracking is removed.
// ============================================================================

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: gradient cache marked dirty after data update",
                 "[temp_graph][gradient_cache]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    SeriesId s = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(s != SeriesId::None);

    // Pushing a sample shifts the curve -> cache must recompute.
    ui_temp_graph_update_series(graph, s, 100.0f);
    REQUIRE(ui_temp_graph_gradient_cache_is_dirty(graph));

    // Simulate a completed render (the real recompute happens in the draw
    // callback, which needs a live draw context we don't have here).
    ui_temp_graph_mark_gradient_cache_clean(graph);
    REQUIRE_FALSE(ui_temp_graph_gradient_cache_is_dirty(graph));

    // A new sample flips it back to dirty.
    ui_temp_graph_update_series(graph, s, 105.0f);
    REQUIRE(ui_temp_graph_gradient_cache_is_dirty(graph));

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: gradient cache dirty on temp range change but not on no-op",
                 "[temp_graph][gradient_cache]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);
    SeriesId s = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(s != SeriesId::None);

    ui_temp_graph_set_temp_range(graph, 0.0f, 300.0f);
    ui_temp_graph_mark_gradient_cache_clean(graph);
    REQUIRE_FALSE(ui_temp_graph_gradient_cache_is_dirty(graph));

    // Changing the range moves the curve mapping -> dirty.
    ui_temp_graph_set_temp_range(graph, 0.0f, 250.0f);
    REQUIRE(ui_temp_graph_gradient_cache_is_dirty(graph));

    // Redundant call with identical values must NOT dirty (so we skip recompute).
    ui_temp_graph_mark_gradient_cache_clean(graph);
    ui_temp_graph_set_temp_range(graph, 0.0f, 250.0f);
    REQUIRE_FALSE(ui_temp_graph_gradient_cache_is_dirty(graph));

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: gradient cache dirty when gradient feature toggled",
                 "[temp_graph][gradient_cache]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);
    SeriesId s = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(s != SeriesId::None);

    uint32_t feats = ui_temp_graph_get_features(graph);
    REQUIRE((feats & TEMP_GRAPH_FEATURE_GRADIENTS) != 0);

    // Removing the GRADIENTS bit changes the gradient appearance -> dirty.
    ui_temp_graph_mark_gradient_cache_clean(graph);
    ui_temp_graph_set_features(graph, feats & ~TEMP_GRAPH_FEATURE_GRADIENTS);
    REQUIRE(ui_temp_graph_gradient_cache_is_dirty(graph));

    // Re-adding the bit -> dirty again.
    ui_temp_graph_mark_gradient_cache_clean(graph);
    ui_temp_graph_set_features(graph, feats | TEMP_GRAPH_FEATURE_GRADIENTS);
    REQUIRE(ui_temp_graph_gradient_cache_is_dirty(graph));

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// X-axis label cadence (label_tick_stride)
//
// The time axis picks its tick interval from elapsed time alone, so on a narrow
// chart the formatted times are wider than the space between ticks and the
// labels overprint each other. label_tick_stride decides how many base ticks to
// skip between drawn labels. Pure integer math - no LVGL, no fonts.
// ============================================================================

// Forward declaration of the function under test (defined in ui_temp_graph.cpp).
namespace helix::temp_graph_internal {
int label_tick_stride(int32_t plot_width, int tick_count, int32_t label_width, int32_t min_gap);
}

TEST_CASE("label_tick_stride: draws every tick when the labels already fit",
          "[temp_graph][x_axis]") {
    using helix::temp_graph_internal::label_tick_stride;
    // 4 labels across 400px = 100px each, a 40px label plus a 6px gap fits.
    REQUIRE(label_tick_stride(400, 4, 40, 6) == 1);
    // Exactly enough room is still enough.
    REQUIRE(label_tick_stride(400, 4, 94, 6) == 1);
}

TEST_CASE("label_tick_stride: thins the labels until each one has room", "[temp_graph][x_axis]") {
    using helix::temp_graph_internal::label_tick_stride;
    // 5 labels across 200px = 40px each; "12:30 PM" at 56px + 6px gap needs 62px,
    // so every other label (80px) is the first cadence that fits.
    REQUIRE(label_tick_stride(200, 5, 56, 6) == 2);
    // Twice as many ticks in the same width needs one more step of thinning.
    REQUIRE(label_tick_stride(200, 8, 56, 6) == 3);
}

TEST_CASE("label_tick_stride: never thins past the tick count", "[temp_graph][x_axis]") {
    using helix::temp_graph_internal::label_tick_stride;
    // Hopeless case (2px per label): thin to a single label rather than none.
    REQUIRE(label_tick_stride(10, 5, 500, 6) == 5);
}

TEST_CASE("label_tick_stride: degenerate inputs fall back to every tick", "[temp_graph][x_axis]") {
    using helix::temp_graph_internal::label_tick_stride;
    REQUIRE(label_tick_stride(0, 4, 40, 6) == 1);   // chart not laid out yet
    REQUIRE(label_tick_stride(-10, 4, 40, 6) == 1); // nonsense width
    REQUIRE(label_tick_stride(400, 1, 40, 6) == 1); // single label cannot collide
    REQUIRE(label_tick_stride(400, 0, 40, 6) == 1); // no ticks at all
    REQUIRE(label_tick_stride(400, 4, 0, 6) == 1);  // unmeasurable label
}

// ============================================================================
// Y-axis label width
//
// The reserved width is measured against the resolved axis font instead of read
// from a per-size constant, because the font ladder scales per breakpoint while
// the constants do not - a 30px reservation wraps "300°" once font_xs resolves
// to 20px. The size table survives only as a floor.
// ============================================================================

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

// The frame that shows new data draws the gradient from a cache rebuilt at
// LV_EVENT_RENDER_START. Left stale, that frame draws it directly and schedules a
// recompute that repaints the chart in the next frame.
TEST_CASE_METHOD(LVGLTestFixture, "ui_temp_graph: a frame rebuilds a stale gradient cache first",
                 "[temp_graph][gradient_cache]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(test_screen());
    REQUIRE(graph != nullptr);
    lv_obj_set_size(ui_temp_graph_get_chart(graph), 400, 200);
    SeriesId s = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF4444));
    REQUIRE(s != SeriesId::None);
    for (float t : {20.0f, 60.0f, 120.0f, 180.0f})
        ui_temp_graph_update_series(graph, s, t);
    REQUIRE(ui_temp_graph_gradient_cache_is_dirty(graph));

    lv_refr_now(nullptr);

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

    const lv_log_print_g_cb_t previous_cb = LV_GLOBAL_DEFAULT()->custom_log_print_cb;
    g_invalid_image_src_logs = 0;
    lv_log_register_print_cb(&count_invalid_image_src);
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
    lv_log_register_print_cb(previous_cb);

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

    lv_area_t row = helix::temp_graph_internal::temp_graph_legend_row(graph);
    REQUIRE(row.x2 >= row.x1);
    lv_area_t coords;
    lv_obj_get_coords(chart, &coords);
    CHECK(row.y1 >= coords.y1);
    CHECK(row.y2 < plot_top());

    // With one series visible there is no legend, and the plot takes its row back.
    int32_t top_with_legend = plot_top();
    ui_temp_graph_show_series(graph, nozzle, false);
    lv_obj_update_layout(screen);
    CHECK(helix::temp_graph_internal::temp_graph_legend_row(graph).x2 <
          helix::temp_graph_internal::temp_graph_legend_row(graph).x1);
    CHECK(plot_top() < top_with_legend);

    ui_temp_graph_show_series(graph, nozzle, true);
    lv_obj_update_layout(screen);
    CHECK(plot_top() == top_with_legend);

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// Repeated misuse logs once
// ============================================================================

namespace {
int temp_graph_complaints(const helix::LogCapture& log) {
    int n = 0;
    for (const auto& line : log.lines()) {
        const bool complaint = line.find("[error]") != std::string::npos ||
                               line.find("[warning]") != std::string::npos;
        if (complaint && line.find("[TempGraph") != std::string::npos) {
            ++n;
        }
    }
    return n;
}
} // namespace

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: calls on a deleted chart log once per graph",
                 "[temp_graph][log_once]") {
    lv_obj_t* container = lv_obj_create(screen);
    ui_temp_graph_t* graph = ui_temp_graph_create(container);
    REQUIRE(graph != nullptr);
    SeriesId id = ui_temp_graph_add_series(graph, "Nozzle", lv_color_hex(0xFF0000));
    REQUIRE(id != SeriesId::None);

    // The parent goes, the struct stays: what an owner that outlives its
    // container keeps calling into.
    lv_obj_delete(container);
    REQUIRE_FALSE(ui_temp_graph_is_valid(graph));

    helix::LogCapture log;
    for (int i = 0; i < 5; ++i) {
        ui_temp_graph_update_series_with_time(graph, id, 200.0f, 1000 * i);
        ui_temp_graph_set_current_target(graph, id, 210.0f, true);
        ui_temp_graph_set_temp_range(graph, 0.0f, 250.0f);
        ui_temp_graph_set_y_axis(graph, 50.0f, true);
    }
    CHECK(temp_graph_complaints(log) == 1);

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture, "ui_temp_graph: an unknown series id logs once per id",
                 "[temp_graph][log_once]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);
    const auto missing = static_cast<SeriesId>(7);
    const auto other = static_cast<SeriesId>(8);

    helix::LogCapture log;
    for (int i = 0; i < 4; ++i) {
        ui_temp_graph_update_series(graph, missing, 100.0f);
        ui_temp_graph_set_series_target(graph, missing, 50.0f, true);
    }
    CHECK(log.count_containing("Series 7 not found") == 1);

    ui_temp_graph_update_series(graph, other, 100.0f);
    ui_temp_graph_update_series(graph, other, 100.0f);
    CHECK(log.count_containing("Series 8 not found") == 1);

    ui_temp_graph_destroy(graph);
}

TEST_CASE_METHOD(TempGraphTestFixture,
                 "ui_temp_graph: an invalid range logs once until a valid range is set",
                 "[temp_graph][log_once]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(screen);
    REQUIRE(graph != nullptr);

    helix::LogCapture log;
    for (int i = 0; i < 4; ++i) {
        ui_temp_graph_set_temp_range(graph, 100.0f, 50.0f);
    }
    CHECK(log.count_containing("Invalid temperature range") == 1);

    // A valid range ends the episode; the next bad one is new information.
    ui_temp_graph_set_temp_range(graph, 0.0f, 300.0f);
    ui_temp_graph_set_temp_range(graph, 80.0f, 80.0f);
    ui_temp_graph_set_temp_range(graph, 80.0f, 80.0f);
    CHECK(log.count_containing("Invalid temperature range") == 2);

    ui_temp_graph_destroy(graph);
}

// ============================================================================
// Target line dashes (target_dash_pattern)
//
// The dashed target trace scales with the plot: the reference 6/4 on a 300px
// plot, finer on a small one so a home tile or a 480x272 screen does not draw
// a few coarse blotches, within 2/2 and 10/7.
// ============================================================================

TEST_CASE("target_dash_pattern: the reference plot keeps 6 on, 4 off", "[temp_graph][dash]") {
    using helix::temp_graph_internal::target_dash_pattern;
    const auto d = target_dash_pattern(380, 300);
    CHECK(d.dash == 6);
    CHECK(d.gap == 4);
}

TEST_CASE("target_dash_pattern: follows the plot's shorter side", "[temp_graph][dash]") {
    using helix::temp_graph_internal::target_dash_pattern;
    // A 480x272 overlay's plot and a home tile's: fine dashes.
    CHECK(target_dash_pattern(200, 105).dash == 2);
    CHECK(target_dash_pattern(200, 105).gap == 2);
    CHECK(target_dash_pattern(100, 160).dash == 2);
    // A 1024x600 overlay's plot: longer dashes, still in proportion.
    const auto big = target_dash_pattern(560, 400);
    CHECK(big.dash == 8);
    CHECK(big.gap == 5);
    // Monotone: a bigger plot never draws shorter dashes.
    int last = 0;
    for (int32_t side = 0; side <= 1200; side += 10) {
        const auto d = target_dash_pattern(side, side);
        CHECK(d.dash >= last);
        last = d.dash;
    }
}

TEST_CASE("target_dash_pattern: stays within 2/2 and 10/7", "[temp_graph][dash]") {
    using helix::temp_graph_internal::target_dash_pattern;
    CHECK(target_dash_pattern(0, 0).dash == 2);
    CHECK(target_dash_pattern(0, 0).gap == 2);
    CHECK(target_dash_pattern(-5, 40).dash == 2);
    const auto huge = target_dash_pattern(4000, 4000);
    CHECK(huge.dash == 10);
    CHECK(huge.gap == 7);
}
