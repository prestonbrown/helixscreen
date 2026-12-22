// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Retracting per-tool AMS colors at the three layers that hold them. An empty override
// vector means "nothing knowable" and every layer ignores it, so a first apply leaves the
// file's palette alone; "stop overriding" has its own path. The 3D renderer writes overrides
// into RibbonGeometry::color_palette in place, so only its snapshot can restore them.

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "ams_state.h"
#include "gcode_layer_renderer.h"
#include "test_helpers/gcode_layer_renderer_test_access.h"

#ifdef ENABLE_GLES_3D
#include "gcode_geometry_builder.h"
#include "gcode_gles_renderer.h"
#include "test_helpers/gcode_gles_renderer_test_access.h"
#endif

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

namespace {

/// The slicer's answer for a two-tool print, and the AMS lanes that would
/// override it. Deliberately unrelated values so a restore that returns the
/// override, or an override that returns the slicer colour, cannot alias onto
/// a passing result.
constexpr uint32_t kSlicerT0 = 0x112233u;
constexpr uint32_t kSlicerT1 = 0x445566u;
constexpr uint32_t kLaneT0 = 0xED1C24u;
constexpr uint32_t kLaneT1 = 0x00A651u;

const std::vector<std::string> kSlicerPaletteHex = {"#112233", "#445566"};

/// lv_color_t as 0xRRGGBB. The test build is LV_COLOR_DEPTH 32 (lv_conf.h only
/// drops to RGB565 on the constrained FBDEV platforms), so the channels are the
/// bytes that went in.
uint32_t rgb_of(lv_color_t c) {
    return (static_cast<uint32_t>(c.red) << 16) | (static_cast<uint32_t>(c.green) << 8) |
           static_cast<uint32_t>(c.blue);
}

/// Resolve tool @p tool through the renderer's palette, with a fallback that is
/// none of the colours above — so "fell through to the fallback" is a distinct,
/// visible outcome rather than something that could pass for a real answer.
constexpr uint32_t kFallback = 0x808080u;

uint32_t resolved(const GCodeLayerRenderer& r, int tool) {
    return rgb_of(
        GCodeLayerRendererTestAccess::tool_palette(r).resolve(tool, lv_color_hex(kFallback)));
}

/// AmsState is a process singleton and other files in the shard install
/// backends into it. Clearing it is what makes routed_tool_colors() answer
/// "nothing knowable" deterministically; putting it back cleared matches what
/// every other AMS test leaves behind.
class NoAmsBackend {
  public:
    NoAmsBackend() {
        helix::AmsState::instance().set_backend(nullptr);
    }
    ~NoAmsBackend() {
        helix::AmsState::instance().set_backend(nullptr);
    }
    NoAmsBackend(const NoAmsBackend&) = delete;
    NoAmsBackend& operator=(const NoAmsBackend&) = delete;
};

#ifdef ENABLE_GLES_3D
/// Geometry carrying nothing but a palette and its tool mapping — enough for
/// every colour decision, with no vertex data to upload.
std::unique_ptr<RibbonGeometry> make_palette_geometry(uint32_t t0, uint32_t t1) {
    auto geom = std::make_unique<RibbonGeometry>();
    geom->color_palette = {t0, t1};
    geom->tool_palette_map[0] = 0;
    geom->tool_palette_map[1] = 1;
    return geom;
}
#endif

} // namespace

#ifdef ENABLE_GLES_3D

TEST_CASE_METHOD(LVGLTestFixture,
                 "the 3D renderer restores the palette its geometry was built with",
                 "[gcode][gles][colors][retraction]") {
    GCodeGLESRenderer renderer;
    auto first = make_palette_geometry(kSlicerT0, kSlicerT1);
    RibbonGeometry* baked = first.get(); // the renderer owns it from here
    const std::vector<uint32_t> slicer{kSlicerT0, kSlicerT1};
    renderer.set_prebuilt_geometry(std::move(first), "first.gcode");

    // "Nothing knowable" is not an override, so there is nothing to restore either.
    renderer.set_tool_color_overrides({});
    renderer.clear_tool_color_overrides();
    CHECK(baked->color_palette == slicer);

    renderer.set_tool_color_overrides({kLaneT0, kLaneT1});
    REQUIRE(baked->color_palette == std::vector<uint32_t>{kLaneT0, kLaneT1});
    renderer.clear_tool_color_overrides();
    CHECK(baked->color_palette == slicer);

    // The snapshot belongs to one file: the next one keeps its own colors.
    renderer.set_tool_color_overrides({kLaneT0, kLaneT1});
    auto second = make_palette_geometry(0xAABBCCu, 0xDDEEFFu);
    baked = second.get();
    renderer.set_prebuilt_geometry(std::move(second), "second.gcode");
    renderer.clear_tool_color_overrides();
    CHECK(baked->color_palette == std::vector<uint32_t>{0xAABBCCu, 0xDDEEFFu});
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the file's single filament color leaves a multi-tool 3D palette per tool",
                 "[gcode][gles][colors]") {
    // The loader hands the renderer that color for every file; on a multi-tool one it is
    // only the color of tools the palette does not name.
    struct Row {
        const char* name;
        std::vector<uint32_t> palette;
        std::vector<uint8_t> tool_to_entry;
        bool per_tool;
    };
    const Row rows[] = {
        {"two colored tools", {kSlicerT0, kSlicerT1}, {0, 1}, true},
        {"two tools, no per-tool colors", {kFallback}, {0, 0}, false},
        {"one tool", {kSlicerT0}, {0}, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        GCodeGLESRenderer renderer;
        auto geom = std::make_unique<RibbonGeometry>();
        geom->color_palette = r.palette;
        for (size_t tool = 0; tool < r.tool_to_entry.size(); ++tool) {
            geom->tool_palette_map[tool] = r.tool_to_entry[tool];
        }
        renderer.set_prebuilt_geometry(std::move(geom), "colors.gcode");
        renderer.set_extrusion_color(lv_color_hex(r.per_tool ? kSlicerT0 : kLaneT0));
        CHECK(GCodeGLESRendererTestAccess::draws_vertex_colors(renderer) == r.per_tool);
        if (r.per_tool) {
            // Lanes loaded with exactly the slicer's colors change no palette entry.
            renderer.set_tool_color_overrides(r.palette);
            CHECK(GCodeGLESRendererTestAccess::draws_vertex_colors(renderer));
        }
    }
}

#endif // ENABLE_GLES_3D

TEST_CASE_METHOD(LVGLTestFixture, "the 2D renderer drops AMS overrides with the file palette",
                 "[gcode][colors][retraction]") {
    GCodeLayerRenderer renderer;
    renderer.set_tool_color_palette(kSlicerPaletteHex);
    renderer.set_tool_color_overrides({});
    CHECK(resolved(renderer, 0) == kSlicerT0);
    CHECK(resolved(renderer, 1) == kSlicerT1);

    renderer.set_tool_color_overrides({kLaneT0, kLaneT1});
    REQUIRE(resolved(renderer, 0) == kLaneT0);
    renderer.set_tool_color_palette(kSlicerPaletteHex);
    CHECK(resolved(renderer, 0) == kSlicerT0);
    CHECK(resolved(renderer, 1) == kSlicerT1);

    // A file with no slicer colors still has to let go of the lane colors.
    renderer.set_tool_color_overrides({kLaneT0, kLaneT1});
    renderer.set_tool_color_palette({});
    CHECK_FALSE(GCodeLayerRendererTestAccess::tool_palette(renderer).has_tool_colors());
    CHECK(resolved(renderer, 0) == kFallback);
}

TEST_CASE_METHOD(LVGLTestFixture, "a dead AMS answer retracts the viewer's applied tool colours",
                 "[gcode_viewer][colors][retraction]") {
    NoAmsBackend no_backend;
    REQUIRE(helix::AmsState::instance().routed_tool_colors().empty());
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(lv_screen_active());
    REQUIRE(viewer != nullptr);
    const std::vector<uint32_t> lanes{kLaneT0, kLaneT1};

    helix::ui::gcode_viewer_set_tool_colors(viewer, lanes);
    REQUIRE(helix::test_access::gcode_viewer_tool_colors(viewer) == lanes);
    // An empty vector on the setter is a first apply with no AMS data, not a retraction.
    helix::ui::gcode_viewer_set_tool_colors(viewer, {});
    CHECK(helix::test_access::gcode_viewer_tool_colors(viewer) == lanes);

    CHECK_FALSE(helix::ui::gcode_viewer_apply_ams_tool_colors(viewer));
    CHECK(helix::test_access::gcode_viewer_tool_colors(viewer).empty());

    lv_obj_delete(viewer);
}
