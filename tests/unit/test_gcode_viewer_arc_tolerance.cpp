// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_viewer_arc_tolerance.cpp
 * @brief A full load splits arcs for the renderer that will draw it.
 *
 * The 2D preview draws arc chords at 0.05 mm without a visible difference and
 * holds fewer segments; the 3D builder merges coarse chords less, so a load
 * that builds 3D keeps 0.02 mm. The parsed file records which it got.
 */

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "core/update_queue.h"
#include "gcode_parser.h"

#include <cstdlib>
#include <filesystem>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

bool g_loaded = false;

void on_loaded(lv_obj_t*, void*, bool success) {
    g_loaded = success;
}

std::string find_test_asset(const std::string& filename) {
    for (const auto& prefix : {"", "../", "../../"}) {
        std::string path = std::string(prefix) + "assets/test_gcodes/" + filename;
        if (std::filesystem::exists(path)) {
            return path;
        }
    }
    return {};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a full load splits arcs for the renderer that draws it",
                 "[gcode][viewer][arc]") {
    // A small arc-fitted file: a full load, not a stream.
    const std::string path = find_test_asset("u1_4color_ring.gcode");
    REQUIRE_FALSE(path.empty()); // run helix-tests from the repo root
    helix::ScopedEnv restore_streaming("HELIX_GCODE_STREAMING");
    ::setenv("HELIX_GCODE_STREAMING", "off", 1);

    helix::GcodeViewerRenderMode mode = helix::GcodeViewerRenderMode::Layer2D;
    SECTION("2D") {
        mode = helix::GcodeViewerRenderMode::Layer2D;
    }
    SECTION("3D") {
        mode = helix::GcodeViewerRenderMode::Render3D;
    }

    lv_obj_t* viewer = helix::ui::gcode_viewer_create(test_screen());
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 240, 240);
    lv_obj_update_layout(viewer);
    helix::ui::gcode_viewer_set_render_mode(viewer, mode);
    // A build without a 3D renderer draws a 3D request in 2D; the viewer
    // says which renderer this load will get.
    const bool draws_2d = helix::ui::gcode_viewer_is_using_2d_mode(viewer);
    if (mode == helix::GcodeViewerRenderMode::Layer2D) {
        REQUIRE(draws_2d);
    }
    const float expected =
        draws_2d ? helix::gcode::kArcChordTolerance2DMm : helix::gcode::kArcChordTolerance3DMm;
    CAPTURE(draws_2d);

    helix::ui::UpdateQueue::instance().drain_until_empty();
    g_loaded = false;
    helix::ui::gcode_viewer_set_load_callback(viewer, on_loaded, nullptr);
    helix::ui::gcode_viewer_load_file(viewer, path.c_str());
    REQUIRE(wait_until([] { return g_loaded; }, 30000));

    const helix::gcode::ParsedGCodeFile* file = helix::ui::gcode_viewer_get_parsed_file(viewer);
    REQUIRE(file != nullptr);
    CHECK(file->arc_chord_tolerance_mm == expected);

    helix::ui::gcode_viewer_set_load_callback(viewer, nullptr, nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
    process_lvgl(50);
}
