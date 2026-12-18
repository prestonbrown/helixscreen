// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_viewer_telemetry.cpp
 * @brief The G-code viewer state the memory snapshot reports (prestonbrown/helixscreen#2215).
 *
 * Run with: ./build/bin/helix-tests "[gcode_viewer][telemetry]"
 */

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "gcode_layer_renderer.h"
#include "gcode_parser.h"
#include "system/telemetry_manager.h"

#include <glm/glm.hpp>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::GcodeViewerRenderMode;
namespace tc = helix::telemetry_context;
namespace test_access = helix::test_access;

namespace {

std::unique_ptr<helix::gcode::ParsedGCodeFile> make_file() {
    auto file = std::make_unique<helix::gcode::ParsedGCodeFile>();
    file->filename = "line.gcode";
    for (int i = 0; i < 2; ++i) {
        helix::gcode::Layer layer;
        const float z = 0.2f * static_cast<float>(i + 1);
        layer.z_height = z;
        helix::gcode::ToolpathSegment seg;
        seg.start = glm::vec3(10.0f, 10.0f, z);
        seg.end = glm::vec3(50.0f, 10.0f, z);
        seg.is_extrusion = true;
        seg.extrusion_amount = 1.0f;
        seg.width = 0.4f;
        layer.segments.push_back(seg);
        layer.bounding_box.expand(seg.start);
        layer.bounding_box.expand(seg.end);
        layer.segment_count_extrusion = 1;
        file->global_bounding_box.expand(seg.start);
        file->global_bounding_box.expand(seg.end);
        file->layers.push_back(std::move(layer));
    }
    file->total_segments = 2;
    file->drawable_segments = 2;
    return file;
}

lv_obj_t* make_viewer() {
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(lv_screen_active());
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 400, 300);
    lv_obj_update_layout(viewer);
    return viewer;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "gcode viewer telemetry follows every live viewer, not the last writer",
                 "[gcode_viewer][telemetry][2215]") {
    lv_obj_t* loaded = make_viewer();
    lv_obj_t* empty = make_viewer();
    helix::ui::gcode_viewer_set_render_mode(loaded, GcodeViewerRenderMode::Layer2D);
    REQUIRE(test_access::gcode_viewer_show_2d(loaded, make_file()) != nullptr);
    REQUIRE(helix::ui::gcode_viewer_is_using_2d_mode(loaded));

    // The loaded viewer's watchdog tick publishes what it holds.
    test_access::gcode_viewer_run_watchdog_tick(loaded);
    CHECK(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 1);

    // Clearing or deleting the other, empty viewer leaves the loaded one reported.
    helix::ui::gcode_viewer_clear(empty);
    CHECK(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 1);
    lv_obj_delete(empty);
    CHECK(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 1);

    // Deleting the last viewer that held a file reports nothing loaded.
    lv_obj_delete(loaded);
    CHECK_FALSE(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "gcode viewer telemetry counts each watchdog kick",
                 "[gcode_viewer][telemetry][2215]") {
    lv_obj_t* viewer = make_viewer();
    helix::ui::gcode_viewer_set_render_mode(viewer, GcodeViewerRenderMode::Layer2D);
    const helix::gcode::GCodeLayerRenderer* renderer =
        test_access::gcode_viewer_show_2d(viewer, make_file());
    REQUIRE(renderer != nullptr);
    helix::ui::gcode_viewer_set_print_progress(viewer, 1);
    const int cached = renderer->get_cached_up_to_layer();
    const int target = renderer->get_current_layer();
    REQUIRE(cached < target);

    // The previous tick saw the same cache and target: a stall, so this tick kicks.
    test_access::gcode_viewer_set_watchdog_track(viewer, {cached, target, 0});
    const uint32_t before = tc::gcode_watchdog_kicks.load();
    test_access::gcode_viewer_run_watchdog_tick(viewer);
    CHECK(tc::gcode_watchdog_kicks.load() - before == 1);

    lv_obj_delete(viewer);
}
