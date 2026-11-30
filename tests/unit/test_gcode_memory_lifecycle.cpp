// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_memory_lifecycle.cpp
 * @brief Tests for 3D renderer memory lifecycle
 *
 * Tests that CPU-side geometry data is released when the gcode viewer is
 * cleared. The GPU (GL) side can't be tested
 * without a display, so we focus on the RibbonGeometry data lifecycle and
 * the decision logic for when to release resources.
 */

#include "gcode_geometry_builder.h"
#include "gcode_parser.h"

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

// ============================================================================
// Helper: Build a minimal RibbonGeometry
// ============================================================================

static std::unique_ptr<RibbonGeometry> build_test_geometry(int num_layers = 2,
                                                           int segments_per_layer = 3) {
    ParsedGCodeFile gcode;

    for (int l = 0; l < num_layers; ++l) {
        Layer layer;
        layer.z_height = 0.2f * static_cast<float>(l + 1);
        for (int i = 0; i < segments_per_layer; ++i) {
            ToolpathSegment seg;
            float x = static_cast<float>(i) * 5.0f;
            float z = layer.z_height;
            seg.start = {x, 0.0f, z};
            seg.end = {x + 5.0f, 0.0f, z};
            seg.is_extrusion = true;
            seg.width = 0.4f;
            layer.segments.push_back(seg);
        }
        gcode.layers.push_back(layer);
    }

    gcode.total_segments = static_cast<size_t>(num_layers * segments_per_layer);
    gcode.global_bounding_box.expand({0.0f, -1.0f, 0.0f});
    gcode.global_bounding_box.expand({static_cast<float>(segments_per_layer) * 5.0f, 1.0f,
                                      0.2f * static_cast<float>(num_layers)});

    GeometryBuilder builder;
    SimplificationOptions opts;
    opts.enable_merging = false;
    return std::make_unique<RibbonGeometry>(builder.build(gcode, opts));
}

TEST_CASE("RibbonGeometry::clear() releases all data", "[gcode][geometry][memory]") {
    auto geom = build_test_geometry(3, 5);

    REQUIRE(geom->vertices.size() > 0);
    REQUIRE(geom->strips.size() > 0);
    REQUIRE(geom->color_palette.size() > 0);

    geom->clear();

    REQUIRE(geom->vertices.empty());
    REQUIRE(geom->strips.empty());
    REQUIRE(geom->color_palette.empty());
    REQUIRE(geom->layer_strip_ranges.empty());
    REQUIRE(geom->strip_layer_index.empty());
    REQUIRE(geom->strip_color_index.empty());
    REQUIRE(geom->max_layer_index == 0);
    REQUIRE(geom->memory_usage() == 0);
}

// ============================================================================
// Deactivation resource release decision logic
// ============================================================================

enum class PrintState { Idle, Preparing, Printing, Paused, Complete, Cancelled, Error };

/**
 * @brief Decides whether to release gcode viewer resources on panel deactivation.
 *
 * Mirrors the logic in PrintStatusPanel::on_deactivate():
 * - During active print (Printing/Paused/Preparing): keep resources for quick return
 * - After print ends (Complete/Cancelled/Error/Idle): release to free memory
 */
static bool should_release_on_deactivate(PrintState state) {
    return state != PrintState::Printing && state != PrintState::Paused &&
           state != PrintState::Preparing;
}

TEST_CASE("Deactivation releases resources when print is not active",
          "[gcode][memory][lifecycle]") {
    SECTION("Idle state releases resources") {
        REQUIRE(should_release_on_deactivate(PrintState::Idle));
    }

    SECTION("Complete state releases resources") {
        REQUIRE(should_release_on_deactivate(PrintState::Complete));
    }

    SECTION("Cancelled state releases resources") {
        REQUIRE(should_release_on_deactivate(PrintState::Cancelled));
    }

    SECTION("Error state releases resources") {
        REQUIRE(should_release_on_deactivate(PrintState::Error));
    }
}

TEST_CASE("Deactivation preserves resources during active print", "[gcode][memory][lifecycle]") {
    SECTION("Printing state keeps resources") {
        REQUIRE_FALSE(should_release_on_deactivate(PrintState::Printing));
    }

    SECTION("Paused state keeps resources") {
        REQUIRE_FALSE(should_release_on_deactivate(PrintState::Paused));
    }

    SECTION("Preparing state keeps resources") {
        REQUIRE_FALSE(should_release_on_deactivate(PrintState::Preparing));
    }
}
