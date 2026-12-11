// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_render.cpp
 * @brief The home tile shows the Print Status overlay's live 2D render.
 *
 * One renderer, one set of buffers: the overlay's viewer keeps the render and
 * it advances with no draw pass while the overlay is hidden; the tile draws
 * that frame scaled into its own box and falls back to the thumbnail whenever
 * no 2D frame is ready.
 */

#include "ui_gcode_viewer.h"
#include "ui_print_render_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/print_status_panel_fixture.h"
#include "../test_helpers/print_status_preview_fixture.h"
#include "../test_helpers/subject_initializer_test_access.h"
#include "active_print_render.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "frame_contain_fit.h"
#include "gcode_camera.h"
#include "gcode_layer_renderer.h"
#include "gcode_parser.h"
#include "gcode_preview_cache.h"
#include "gcode_projection.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "print_preview_controller.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_widget.h"
#include "theme_manager.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>

#ifdef ENABLE_GLES_3D
#include "../test_helpers/gcode_gles_renderer_test_access.h"
#endif

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::gcode::GCodeLayerRenderer;
using helix::gcode::ParsedGCodeFile;
using helix::ui::ActivePrintRender;

namespace {

constexpr int kTowerLayers = 10;

std::unique_ptr<ParsedGCodeFile> make_tower(const std::string& name = "tower.gcode") {
    auto file = std::make_unique<ParsedGCodeFile>();
    file->filename = name;
    const int16_t obj = file->intern_object_name("box");
    for (int i = 0; i < kTowerLayers; ++i) {
        helix::gcode::Layer layer;
        const float z = 0.2f * static_cast<float>(i + 1);
        layer.z_height = z;
        const glm::vec3 c[4] = {
            {20.0f, 20.0f, z}, {40.0f, 20.0f, z}, {40.0f, 40.0f, z}, {20.0f, 40.0f, z}};
        for (int k = 0; k < 4; ++k) {
            helix::gcode::ToolpathSegment seg;
            seg.start = c[k];
            seg.end = c[(k + 1) % 4];
            seg.is_extrusion = true;
            seg.object_name_index = obj;
            layer.segments.push_back(seg);
            layer.bounding_box.expand(seg.start);
            file->global_bounding_box.expand(seg.start);
        }
        file->total_segments += layer.segments.size();
        file->layers.push_back(std::move(layer));
    }
    file->drawable_segments = file->total_segments;
    return file;
}

/// Advance with no draw until the renderer asks for nothing more. Bounded, so
/// a renderer that never settles fails the case instead of hanging the suite.
bool advance_until_settled(GCodeLayerRenderer& r) {
    for (int i = 0; i < 2000; ++i) {
        r.advance_cache();
        if (!r.needs_more_frames()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

struct CanvasDraw {
    bool drew = false;    ///< what the draw call returned
    bool painted = false; ///< any pixel of the canvas is no longer transparent
    /// The box around every painted pixel; meaningful only when painted.
    int min_x = INT32_MAX, min_y = INT32_MAX, max_x = -1, max_y = -1;
};

/// Run @p draw into a transparent @p w x @p h canvas layer.
template <typename Draw> CanvasDraw draw_on_canvas(int w, int h, Draw&& draw) {
    lv_draw_buf_t* buf = lv_draw_buf_create(w, h, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(buf != nullptr);
    lv_draw_buf_clear(buf, nullptr);
    lv_obj_t* canvas = lv_canvas_create(lv_screen_active());
    lv_canvas_set_draw_buf(canvas, buf);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    const lv_area_t dest = {0, 0, w - 1, h - 1};
    CanvasDraw out;
    out.drew = draw(&layer, dest);
    lv_canvas_finish_layer(canvas, &layer);
    const auto* px = static_cast<const uint8_t*>(buf->data);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            if (px[static_cast<size_t>(y) * buf->header.stride + static_cast<size_t>(x) * 4 + 3]) {
                out.painted = true;
                out.min_x = std::min(out.min_x, x);
                out.min_y = std::min(out.min_y, y);
                out.max_x = std::max(out.max_x, x);
                out.max_y = std::max(out.max_y, y);
            }
        }
    }
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
    return out;
}

/// Pump a hidden viewer the way the controller's tick does, until its 2D
/// render has content or @p layer is cached (when given).
bool pump_viewer(lv_obj_t* viewer, int layer = -1) {
    for (int i = 0; i < 2000; ++i) {
        const bool output = helix::ui::gcode_viewer_pump_offscreen_progress(viewer);
        const auto* r = helix::test_access::gcode_viewer_2d_renderer(viewer);
        const bool settled = r && !r->needs_more_frames();
        if (output && settled && (layer < 0 || r->get_cached_up_to_layer() == layer)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

lv_obj_t* make_2d_viewer(lv_obj_t* parent) {
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(parent);
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 64, 64);
    lv_obj_update_layout(viewer);
    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Layer2D);
    return viewer;
}

int render_ready() {
    lv_subject_t* s = lv_xml_get_subject(nullptr, "print_render_ready");
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

} // namespace

// ---- Renderer: the cache advances with no draw pass ----

TEST_CASE_METHOD(LVGLTestFixture, "2D render cache follows the layer with no draw pass",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_canvas_size(64, 64);

    renderer.set_current_layer(3);
    REQUIRE(advance_until_settled(renderer));
    CHECK(renderer.get_cached_up_to_layer() == 3);

    renderer.set_current_layer(7);
    REQUIRE(advance_until_settled(renderer));
    CHECK(renderer.get_cached_up_to_layer() == 7);
}

TEST_CASE_METHOD(LVGLTestFixture, "2D frame version moves only when the picture changes",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_canvas_size(64, 64);
    renderer.set_current_layer(3);
    REQUIRE(advance_until_settled(renderer));

    const uint32_t settled = renderer.frame_version();
    renderer.advance_cache();
    renderer.advance_cache();
    CHECK(renderer.frame_version() == settled);

    renderer.set_current_layer(4);
    renderer.advance_cache();
    CHECK(renderer.frame_version() > settled);
}

TEST_CASE_METHOD(LVGLTestFixture, "2D frame version moves with each kind of change to the picture",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_canvas_size(64, 64);
    renderer.set_ghost_mode(false);
    renderer.set_ssao_enabled(false);
    renderer.set_current_layer(3);
    REQUIRE(advance_until_settled(renderer));

    SECTION("a new layer drawn with the outline pass off") {
        const uint32_t before = renderer.frame_version();
        renderer.set_current_layer(4);
        REQUIRE(advance_until_settled(renderer));
        CHECK(renderer.frame_version() > before);
    }
    SECTION("the outline pass switched on over a finished stack") {
        const uint32_t before = renderer.frame_version();
        renderer.set_ssao_enabled(true);
        REQUIRE(advance_until_settled(renderer));
        CHECK(renderer.frame_version() > before);
    }
    SECTION("the outline pass switched off over a finished stack") {
        renderer.set_ssao_enabled(true);
        REQUIRE(advance_until_settled(renderer));
        const uint32_t before = renderer.frame_version();
        renderer.set_ssao_enabled(false);
        REQUIRE(advance_until_settled(renderer));
        CHECK(renderer.frame_version() > before);
    }
    SECTION("the ghost arriving after the stack is finished") {
        renderer.set_ghost_mode(true);
        const uint32_t before = renderer.frame_version();
        REQUIRE(advance_until_settled(renderer));
        REQUIRE(renderer.memory_report().bytes_for("ghost_cache") > 0);
        CHECK(renderer.frame_version() > before);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "2D frame version moves when a selection change clears the picture",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_canvas_size(64, 64);
    renderer.set_ghost_mode(false);
    renderer.set_ssao_enabled(false);
    renderer.set_current_layer(3);
    REQUIRE(advance_until_settled(renderer));

    const uint32_t before = renderer.frame_version();
    renderer.set_excluded_objects({"box"});
    CHECK(renderer.frame_version() != before);
}

TEST_CASE_METHOD(LVGLTestFixture, "a ghost-only 2D frame moves the version as it appears and goes",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_ghost_mode(true);
    renderer.set_current_layer(kTowerLayers - 1);
    const uint32_t empty = renderer.frame_version();

    // The pre-print preview builds the ghost alone, with no solid cache.
    bool published = false;
    for (int i = 0; i < 2000 && !published; ++i) {
        renderer.pump_offscreen_build(64, 64);
        published = renderer.has_ghost_output();
        if (!published) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    REQUIRE(published);
    REQUIRE(draw_on_canvas(32, 32, [&](lv_layer_t* layer, const lv_area_t& a) {
                return renderer.draw_frame_scaled(layer, a);
            }).painted);
    CHECK(renderer.frame_version() != empty);

    // A selection change drops the ghost.
    const uint32_t shown = renderer.frame_version();
    renderer.set_excluded_objects({"box"});
    CHECK(renderer.frame_version() != shown);
}

TEST_CASE_METHOD(LVGLTestFixture, "a scaled draw of the 2D frame leaves the owner's buffer size",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_canvas_size(200, 100);
    renderer.set_current_layer(kTowerLayers - 1);
    REQUIRE(advance_until_settled(renderer));
    REQUIRE(renderer.memory_report().bytes_for("solid_cache") == 200u * 100u * 4u);

    const CanvasDraw drawn = draw_on_canvas(50, 25, [&](lv_layer_t* layer, const lv_area_t& a) {
        return renderer.draw_frame_scaled(layer, a);
    });
    REQUIRE(drawn.drew);
    CHECK(drawn.painted);

    // The overlay's next advance keeps its own size.
    renderer.advance_cache();
    CHECK(renderer.memory_report().bytes_for("solid_cache") == 200u * 100u * 4u);
}

TEST_CASE_METHOD(LVGLTestFixture, "a scaled draw of the 2D frame zooms to the whole model",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_ghost_mode(false);
    // A wide frame around a narrow tower: the model is a sub-rectangle of the cache.
    renderer.set_canvas_size(200, 100);
    renderer.set_current_layer(3);
    REQUIRE(advance_until_settled(renderer));
    const lv_area_t at_3 = renderer.model_frame_area();
    CHECK(lv_area_get_width(&at_3) < 200);

    // The crop is the whole model's, so it holds still as the print grows.
    renderer.set_current_layer(7);
    REQUIRE(advance_until_settled(renderer));
    const lv_area_t at_7 = renderer.model_frame_area();
    CHECK(at_7.x1 == at_3.x1);
    CHECK(at_7.y1 == at_3.y1);
    CHECK(at_7.x2 == at_3.x2);
    CHECK(at_7.y2 == at_3.y2);

    // Every layer printed, the tower's box is drawn edge to edge: the model
    // spans the dest on its tighter axis and sits centered on the other.
    renderer.set_current_layer(kTowerLayers - 1);
    REQUIRE(advance_until_settled(renderer));
    const CanvasDraw full = draw_on_canvas(100, 100, [&](lv_layer_t* layer, const lv_area_t& a) {
        return renderer.draw_frame_scaled(layer, a);
    });
    REQUIRE(full.painted);
    const bool spans_w = full.min_x <= 2 && full.max_x >= 97;
    const bool spans_h = full.min_y <= 2 && full.max_y >= 97;
    CHECK((spans_w || spans_h));
    CHECK(std::abs((full.min_x + full.max_x) - 99) <= 3);
    CHECK(std::abs((full.min_y + full.max_y) - 99) <= 3);
}

TEST_CASE_METHOD(LVGLTestFixture, "a 2D frame with nothing built draws nothing",
                 "[print_render][gcode_layer_renderer]") {
    GCodeLayerRenderer renderer;
    auto tower = make_tower();
    renderer.set_gcode(tower.get());
    renderer.set_canvas_size(64, 64);

    const CanvasDraw before = draw_on_canvas(32, 32, [&](lv_layer_t* layer, const lv_area_t& a) {
        return renderer.draw_frame_scaled(layer, a);
    });
    CHECK_FALSE(before.drew);
    CHECK_FALSE(before.painted);

    // One warm-up step allocates the cache but draws no layer into it yet.
    renderer.advance_cache();
    REQUIRE(renderer.get_cached_up_to_layer() < 0);
    const CanvasDraw warming = draw_on_canvas(32, 32, [&](lv_layer_t* layer, const lv_area_t& a) {
        return renderer.draw_frame_scaled(layer, a);
    });
    CHECK_FALSE(warming.drew);

    REQUIRE(advance_until_settled(renderer));
    const CanvasDraw after = draw_on_canvas(32, 32, [&](lv_layer_t* layer, const lv_area_t& a) {
        return renderer.draw_frame_scaled(layer, a);
    });
    CHECK(after.drew);
}

// ---- Pure rules ----

TEST_CASE("the tile redraws a changed frame no sooner than the throttle allows", "[print_render]") {
    using helix::ui::should_bump_tile;
    CHECK_FALSE(should_bump_tile(1000, 500, true, 2000));
    CHECK(should_bump_tile(2600, 500, true, 2000));
    CHECK_FALSE(should_bump_tile(9000, 0, false, 2000));
}

TEST_CASE("a hidden 3D viewer asks for a frame per layer, no sooner than the throttle",
          "[print_render]") {
    using helix::ui::k3dHiddenPostMinMs;
    using helix::ui::kNoHidden3dPost;
    using helix::ui::should_post_hidden_3d;
    // The first request goes at once.
    CHECK(should_post_hidden_3d(10, 0, 3, kNoHidden3dPost, false));
    // The same layer with its frame in hand: never again.
    CHECK_FALSE(should_post_hidden_3d(100000, 0, 3, 3, true));
    // A new layer, or no frame yet: only once the throttle has run out.
    CHECK_FALSE(should_post_hidden_3d(1000 + k3dHiddenPostMinMs - 1, 1000, 4, 3, true));
    CHECK(should_post_hidden_3d(1000 + k3dHiddenPostMinMs, 1000, 4, 3, true));
    CHECK_FALSE(should_post_hidden_3d(1000 + k3dHiddenPostMinMs - 1, 1000, 3, 3, false));
    CHECK(should_post_hidden_3d(1000 + k3dHiddenPostMinMs, 1000, 3, 3, false));
}

TEST_CASE("a constrained device shares a viewer's frames only in 2D", "[print_render]") {
    using helix::ui::frames_shareable;
    CHECK(frames_shareable(true, false, true));
    CHECK(frames_shareable(true, true, false));
    CHECK(frames_shareable(false, true, false));
    CHECK_FALSE(frames_shareable(false, true, true));
    CHECK_FALSE(frames_shareable(false, false, false));
}

TEST_CASE("the tile's render is ready only with a shareable frame", "[print_render]") {
    using helix::ui::decide_render_ready;
    CHECK(decide_render_ready(true, true, true, true, true));
    CHECK_FALSE(decide_render_ready(true, false, true, true, true));
}

TEST_CASE("a crop is contain-fit centered at one scale, the image spilling past the dest",
          "[print_render]") {
    using helix::gcode::contain_fit_crop;
    // A 100x100 model in the middle of a 200x100 frame, into a 100x100 dest:
    // full size, the frame shifted left by the crop's offset.
    const auto same = contain_fit_crop({50, 0, 149, 99}, 200, 100, {0, 0, 99, 99});
    REQUIRE(same.valid);
    CHECK(same.scale == LV_SCALE_NONE);
    CHECK((same.coords.x1 == -50 && same.coords.y1 == 0));
    CHECK((same.coords.x2 == 149 && same.coords.y2 == 99));

    // Into a 50x25 dest at (10, 20): height binds (quarter scale), and the
    // 25-pixel model centers on the 50-pixel width.
    const auto small = contain_fit_crop({50, 0, 149, 99}, 200, 100, {10, 20, 59, 44});
    REQUIRE(small.valid);
    CHECK(small.scale == LV_SCALE_NONE / 4);
    CHECK(small.coords.x1 == 10 + 12 - 12);
    CHECK(small.coords.y1 == 20);
    CHECK((small.coords.x2 == small.coords.x1 + 199 && small.coords.y2 == 20 + 99));

    CHECK_FALSE(contain_fit_crop({0, 0, -1, 9}, 10, 10, {0, 0, 9, 9}).valid);
    CHECK_FALSE(contain_fit_crop({0, 0, 9, 9}, 10, 10, {0, 0, -1, 9}).valid);
}

#ifdef ENABLE_GLES_3D
namespace {

using helix::gcode::GCodeGLESRenderer;
using helix::gcode::GCodeGLESRendererTestAccess;

constexpr int kFrameW = 200;
constexpr int kFrameH = 100;

/// The box block_frame() paints, in world units.
helix::gcode::AABB block_box() {
    helix::gcode::AABB box;
    box.expand({80.0f, 20.0f, 0.0f});
    box.expand({120.0f, 80.0f, 1.0f});
    return box;
}

/// A finished kFrameW x kFrameH frame whose transform maps world x and y
/// straight to pixel x and y, opaque only over block_box(): pixels x 80..119,
/// y 20..79, a 40x60 block left of center in the wide frame.
helix::gcode::RenderFrame block_frame(const GCodeGLESRenderer& renderer) {
    helix::gcode::RenderFrame frame;
    frame.width = kFrameW;
    frame.height = kFrameH;
    // ndc_x = x / 100 - 1, ndc_y = 1 - y / 50: pixel = world on both axes.
    frame.mvp = glm::mat4(1.0f);
    frame.mvp[0][0] = 1.0f / 100.0f;
    frame.mvp[3][0] = -1.0f;
    frame.mvp[1][1] = -1.0f / 50.0f;
    frame.mvp[3][1] = 1.0f;
    frame.mvp[2][2] = 0.0f;
    frame.generation = GCodeGLESRendererTestAccess::scene_generation(renderer);
    frame.pixels.assign(static_cast<size_t>(kFrameW) * kFrameH * 4, 0);
    for (int y = 20; y < 80; ++y) {
        for (int x = 80; x < 120; ++x) {
            std::memset(&frame.pixels[(static_cast<size_t>(y) * kFrameW + x) * 4], 0xFF, 4);
        }
    }
    return frame;
}

lv_obj_t* make_3d_viewer(lv_obj_t* parent) {
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(parent);
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 64, 64);
    lv_obj_update_layout(viewer);
    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Render3D);
    REQUIRE_FALSE(helix::ui::gcode_viewer_is_using_2d_mode(viewer));
    return viewer;
}

/// Make a GL-less 3D renderer report a failed GPU path, as a fatal GL error does.
void fail_renderer(GCodeGLESRenderer& r3d) {
    const auto empty = std::make_shared<const ParsedGCodeFile>();
    r3d.render(nullptr, empty, helix::gcode::GCodeCamera{}, nullptr);
    REQUIRE(r3d.render_failed());
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a scaled draw of the 3D frame zooms to the whole model",
                 "[print_render][gles]") {
    GCodeGLESRenderer renderer;
    renderer.set_viewport_size(kFrameW, kFrameH);
    GCodeGLESRendererTestAccess::install(renderer, block_frame(renderer));
    REQUIRE(renderer.has_frame());

    // The 40x60 block fills a 100x100 tile on its height: scale 100/60, so
    // 66 x 100 pixels, centered across (17..83). Fitting the whole 200x100
    // frame instead would leave it 20x30 pixels.
    const CanvasDraw full = draw_on_canvas(100, 100, [&](lv_layer_t* layer, const lv_area_t& a) {
        return renderer.draw_frame_scaled(layer, a, block_box());
    });
    REQUIRE(full.drew);
    REQUIRE(full.painted);
    CHECK(std::abs(full.min_x - 17) <= 2);
    CHECK(std::abs(full.max_x - 83) <= 2);
    CHECK(full.min_y <= 1);
    CHECK(full.max_y >= 97);
}

TEST_CASE_METHOD(LVGLTestFixture, "the 3D frame version moves per installed frame only",
                 "[print_render][gles]") {
    GCodeGLESRenderer renderer;
    renderer.set_viewport_size(kFrameW, kFrameH);
    const uint32_t start = renderer.frame_version();

    const auto frame = block_frame(renderer);
    GCodeGLESRendererTestAccess::install(renderer, frame);
    CHECK(renderer.frame_version() == start + 1);
    GCodeGLESRendererTestAccess::install(renderer, frame);
    CHECK(renderer.frame_version() == start + 2);

    // A frame finished for the scene before a clear is never shown.
    renderer.clear_cached_frame();
    GCodeGLESRendererTestAccess::install(renderer, frame);
    CHECK(renderer.frame_version() == start + 2);
    CHECK_FALSE(renderer.has_frame());
}

TEST_CASE_METHOD(LVGLTestFixture, "a cleared or released 3D frame draws nothing on the tile",
                 "[print_render][gles]") {
    GCodeGLESRenderer renderer;
    renderer.set_viewport_size(kFrameW, kFrameH);
    const auto draw = [&](lv_layer_t* layer, const lv_area_t& a) {
        return renderer.draw_frame_scaled(layer, a, block_box());
    };
    GCodeGLESRendererTestAccess::install(renderer, block_frame(renderer));
    REQUIRE(draw_on_canvas(32, 32, draw).drew);

    SECTION("cleared") {
        renderer.clear_cached_frame();
    }
    SECTION("geometry released: the old file's pixels stay in the buffer") {
        renderer.release_geometry();
    }
    const CanvasDraw after = draw_on_canvas(32, 32, draw);
    CHECK_FALSE(after.drew);
    CHECK_FALSE(after.painted);
}

TEST_CASE_METHOD(LVGLUITestFixture, "the tile shows a 3D viewer's frame only while it has one",
                 "[print_render][gles]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    auto& render = ActivePrintRender::instance();
    lv_obj_t* viewer = make_3d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    GCodeGLESRenderer* r3d = helix::test_access::gcode_viewer_3d_renderer(viewer);
    REQUIRE(r3d != nullptr);
    render.set_source(viewer);
    render.refresh();
    CHECK(render_ready() == 0); // loaded, but no frame yet

    GCodeGLESRendererTestAccess::install(*r3d, block_frame(*r3d));
    CHECK(helix::ui::gcode_viewer_has_first_frame(viewer));
    render.refresh();
    REQUIRE(render_ready() == 1);
    const auto draw = [&render](lv_layer_t* layer, const lv_area_t& a) {
        return render.draw(layer, a);
    };
    REQUIRE(draw_on_canvas(32, 32, draw).drew);

    SECTION("the frame is cleared") {
        r3d->clear_cached_frame();
        CHECK_FALSE(helix::ui::gcode_viewer_has_first_frame(viewer));
        CHECK_FALSE(draw_on_canvas(32, 32, draw).drew); // before the ready flag catches up
    }
    SECTION("the geometry is released") {
        r3d->release_geometry();
        CHECK_FALSE(helix::ui::gcode_viewer_has_first_frame(viewer));
        CHECK_FALSE(draw_on_canvas(32, 32, draw).drew);
    }
    SECTION("the renderer fails") {
        fail_renderer(*r3d);
        CHECK_FALSE(helix::ui::gcode_viewer_shares_frames(viewer));
    }
    SECTION("a constrained device: a 3D frame is never the tile's") {
        helix::test_access::gcode_viewer_set_constrained_device(viewer, true);
        CHECK_FALSE(helix::ui::gcode_viewer_shares_frames(viewer));
    }
    render.refresh();
    CHECK(render_ready() == 0);

    render.set_source(nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
}

TEST_CASE_METHOD(LVGLUITestFixture, "the tile redraws when its viewer flips between 2D and 3D",
                 "[print_render][gles]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    auto& render = ActivePrintRender::instance();
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    REQUIRE(pump_viewer(viewer));
    const uint32_t version_2d = helix::ui::gcode_viewer_frame_version(viewer);
    REQUIRE(version_2d > 0);

    // The 3D renderer holds exactly as many frames, so only the mode tells
    // the two pictures apart.
    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Render3D);
    helix::test_access::gcode_viewer_wait_for_build(viewer);
    helix::ui::UpdateQueue::instance().drain();
    GCodeGLESRenderer* r3d = helix::test_access::gcode_viewer_3d_renderer(viewer);
    REQUIRE(r3d != nullptr);
    for (uint32_t i = r3d->frame_version(); i < version_2d; ++i) {
        GCodeGLESRendererTestAccess::install(*r3d, block_frame(*r3d));
    }
    REQUIRE(r3d->frame_version() == version_2d);

    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Layer2D);
    render.set_source(viewer);
    lv_tick_inc(ActivePrintRender::kTileBumpMinMs + 1);
    render.refresh();
    REQUIRE(render_ready() == 1);
    const int before = lv_subject_get_int(render.version_subject());

    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Render3D);
    REQUIRE(helix::ui::gcode_viewer_frame_version(viewer) == version_2d);
    lv_tick_inc(ActivePrintRender::kTileBumpMinMs + 1);
    render.refresh();
    REQUIRE(render_ready() == 1);
    CHECK(lv_subject_get_int(render.version_subject()) == before + 1);

    render.set_source(nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
}

TEST_CASE_METHOD(LVGLTestFixture, "a paused 3D viewer pumped with no GL goes on in 2D",
                 "[print_render][gles][gcode_viewer]") {
    lv_obj_t* viewer = make_3d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    helix::ui::gcode_viewer_set_paused(viewer, true);
    helix::ui::gcode_viewer_set_print_progress(viewer, 5);

    // The first pump asks for a frame; GL cannot come up here.
    CHECK_FALSE(helix::ui::gcode_viewer_pump_offscreen_progress(viewer));
    CHECK(helix::ui::gcode_viewer_is_using_2d_mode(viewer));

    // From then on the 2D render follows the print, still paused.
    REQUIRE(pump_viewer(viewer, 5));
    CHECK(helix::ui::gcode_viewer_is_paused(viewer));

    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a GL failure between hidden ticks puts the tile on the viewer's 2D render",
                 "[print_render][gles][print_status]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    auto& render = ActivePrintRender::instance();
    render.add_view();

    lv_obj_t* thumb = lv_image_create(test_screen());
    lv_obj_t* viewer = make_3d_viewer(test_screen());
    PrintLifecycleState lifecycle;
    lifecycle.on_job_state_changed(helix::PrintJobState::PRINTING, helix::PrintOutcome::NONE);
    helix::ui::PrintPreviewController controller("TestPrintRender3D", get_printer_state(),
                                                 lifecycle,
                                                 helix::ui::PrintPreviewController::Host{
                                                     .show_viewer = [](bool) {},
                                                     .parsed_file_loaded = []() {},
                                                     .is_active = []() { return false; },
                                                 });
    controller.attach_widgets(thumb, viewer, nullptr);
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    helix::ui::gcode_viewer_set_paused(viewer, true);
    GCodeGLESRenderer* r3d = helix::test_access::gcode_viewer_3d_renderer(viewer);
    REQUIRE(r3d != nullptr);
    GCodeGLESRendererTestAccess::install(*r3d, block_frame(*r3d));
    controller.ensure_background_pump();
    REQUIRE(controller.background_pump_running());
    render.refresh();
    REQUIRE(render_ready() == 1);

    // The worker hits a fatal GL error while the overlay is hidden.
    fail_renderer(*r3d);
    bool ready = false;
    for (int i = 0; i < 2000 && !ready; ++i) {
        controller.pump_background_render();
        ready = helix::ui::gcode_viewer_has_first_frame(viewer);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(helix::ui::gcode_viewer_is_using_2d_mode(viewer));
    CHECK(controller.background_pump_running());
    CHECK(render_ready() == 1);

    controller.detach_widgets();
    render.remove_view();
    render.set_source(nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
    lv_obj_delete(thumb);
}

TEST_CASE_METHOD(LVGLTestFixture, "a hidden 3D viewer never laid out renders at its parent's size",
                 "[print_render][gles][gcode_viewer]") {
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_set_style_pad_all(parent, 0, 0);
    lv_obj_set_style_border_width(parent, 0, 0);
    lv_obj_set_size(parent, 180, 90);
    lv_obj_t* viewer = make_3d_viewer(parent);
    lv_obj_set_size(viewer, 0, 0);
    lv_obj_update_layout(parent);
    REQUIRE(lv_obj_get_content_width(parent) == 180);
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    helix::ui::gcode_viewer_set_paused(viewer, true);
    GCodeGLESRenderer* r3d = helix::test_access::gcode_viewer_3d_renderer(viewer);
    REQUIRE(r3d != nullptr);

    helix::ui::gcode_viewer_pump_offscreen_progress(viewer);
    CHECK(GCodeGLESRendererTestAccess::viewport(*r3d) == std::pair<int, int>{180, 90});
    CHECK(helix::test_access::gcode_viewer_camera_viewport(viewer) == std::pair<int, int>{180, 90});

    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(parent);
}

TEST_CASE_METHOD(LVGLTestFixture, "a new load lets a hidden 3D viewer ask for a frame at once",
                 "[print_render][gles][gcode_viewer]") {
    constexpr const char* kFile = "tower.gcode";
    lv_obj_t* viewer = make_3d_viewer(test_screen());
    lv_obj_t* src = make_2d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    helix::ui::gcode_viewer_set_paused(viewer, true);
    helix::ui::gcode_viewer_pump_offscreen_progress(viewer);
    REQUIRE(helix::test_access::gcode_viewer_hidden_3d_post_layer(viewer) !=
            helix::ui::kNoHidden3dPost);

    helix::test_access::gcode_viewer_install_loaded_file(src, make_tower(kFile));
    // A parked parse is adopted only with the file it came from on disk.
    const std::string dir = get_helix_cache_dir("gcode_temp");
    std::filesystem::create_directories(dir);
    const std::string temp_path =
        dir + "/" + helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, kFile);
    std::ofstream(temp_path, std::ios::binary | std::ios::trunc) << "G1 X10 Y0 E1\n";
    REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));
    REQUIRE(helix::ui::gcode_viewer_adopt_handoff(viewer, kFile));
    helix::test_access::gcode_viewer_wait_for_build(viewer);
    CHECK(helix::test_access::gcode_viewer_hidden_3d_post_layer(viewer) ==
          helix::ui::kNoHidden3dPost);

    helix::ui::gcode_viewer_discard_handoff();
    helix::ui::UpdateQueue::instance().drain();
    std::filesystem::remove(temp_path);
    helix::ui::gcode_viewer_clear(viewer);
    helix::ui::gcode_viewer_clear(src);
    lv_obj_delete(viewer);
    lv_obj_delete(src);
}
#endif

// ---- Viewer: a paused viewer still advances ----

TEST_CASE_METHOD(LVGLTestFixture, "a paused 2D viewer's render follows print progress when pumped",
                 "[print_render][gcode_viewer]") {
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    helix::ui::gcode_viewer_set_paused(viewer, true);
    helix::ui::gcode_viewer_set_print_progress(viewer, 5);

    REQUIRE(pump_viewer(viewer, 5));
    const auto* r = helix::test_access::gcode_viewer_2d_renderer(viewer);
    REQUIRE(r != nullptr);
    CHECK(r->get_cached_up_to_layer() == 5);
    CHECK(helix::ui::gcode_viewer_is_paused(viewer));

    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
}

// ---- ActivePrintRender: lifetime of the shared source ----

TEST_CASE_METHOD(LVGLUITestFixture, "the shared render lets go of a cleared or deleted viewer",
                 "[print_render]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    auto& render = ActivePrintRender::instance();
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    render.set_source(viewer);
    REQUIRE(pump_viewer(viewer));
    render.refresh();
    REQUIRE(render_ready() == 1);
    const auto draw = [&render](lv_layer_t* layer, const lv_area_t& a) {
        return render.draw(layer, a);
    };
    REQUIRE(draw_on_canvas(32, 32, draw).drew);

    helix::ui::gcode_viewer_clear(viewer);
    render.refresh();
    CHECK_FALSE(draw_on_canvas(32, 32, draw).drew);
    CHECK(render_ready() == 0);

    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    REQUIRE(pump_viewer(viewer));
    render.refresh();
    REQUIRE(draw_on_canvas(32, 32, draw).drew);
    lv_obj_delete(viewer);
    CHECK_FALSE(draw_on_canvas(32, 32, draw).drew);
    render.refresh();
    CHECK(render_ready() == 0);
}

// ---- PrintPreviewController: a hidden panel still loads for the tile ----

TEST_CASE_METHOD(print_status_preview_test::PrintStatusPreviewFixture,
                 "a hidden print status loads its 2D render only while a job holds the machine",
                 "[print_render][print_status]") {
    constexpr const char* kFile = "tower.gcode";
    lv_obj_t* thumb = lv_image_create(test_screen());
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    lv_obj_t* src = make_2d_viewer(test_screen());

    PrintLifecycleState lifecycle;
    helix::ui::PrintPreviewController controller("TestPrintRender", state_, lifecycle,
                                                 helix::ui::PrintPreviewController::Host{
                                                     .show_viewer = [](bool) {},
                                                     .parsed_file_loaded = []() {},
                                                     .is_active = []() { return false; },
                                                 });
    controller.set_api(api_.get());
    controller.attach_widgets(thumb, viewer, nullptr);
    state_.print_state().begin_preparing(helix::PrintJobRef{kFile, "", ""});

    helix::test_access::gcode_viewer_install_loaded_file(src, make_tower(kFile));
    // A parked parse is adopted only with the file it came from on disk.
    const std::string dir = get_helix_cache_dir("gcode_temp");
    std::filesystem::create_directories(dir);
    const std::string temp_path =
        dir + "/" + helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, kFile);
    std::ofstream(temp_path, std::ios::binary | std::ios::trunc) << "G1 X10 Y0 E1\n";
    REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));

    // A print_render_view on some tile is what the hidden render is for.
    struct ViewHold {
        ViewHold() {
            helix::ui::ActivePrintRender::instance().add_view();
        }
        ~ViewHold() {
            helix::ui::ActivePrintRender::instance().remove_view();
        }
    };

    SECTION("printing with no tile to show it: nothing loads") {
        lifecycle.on_job_state_changed(helix::PrintJobState::PRINTING, helix::PrintOutcome::NONE);
        REQUIRE(helix::ui::ActivePrintRender::instance().view_count() == 0);
        controller.ensure_current();
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
        CHECK_FALSE(controller.background_pump_running());
    }
    SECTION("printing: the parked file is adopted and the render tick runs") {
        ViewHold view;
        lifecycle.on_job_state_changed(helix::PrintJobState::PRINTING, helix::PrintOutcome::NONE);
        REQUIRE(lifecycle.state() == PrintState::Printing);
        controller.ensure_current();
        CHECK(helix::ui::gcode_viewer_has_content(viewer));
        CHECK(controller.background_pump_running());

        // Nothing forwards layers to a hidden panel's viewer: the tick follows
        // the print on its own.
        helix::ui::gcode_viewer_set_paused(viewer, true);
        const int max_layer = helix::ui::gcode_viewer_get_layer_count(viewer) - 1;
        REQUIRE(max_layer == 9);
        const auto cached_after_ticks = [&](int printed_layer) {
            lifecycle.on_layer_changed(printed_layer, 10, true);
            const int want = printed_layer * max_layer / 10;
            int cached = -1;
            for (int i = 0; i < 2000 && cached != want; ++i) {
                controller.pump_background_render();
                const auto* r = helix::test_access::gcode_viewer_2d_renderer(viewer);
                cached = r && !r->needs_more_frames() ? r->get_cached_up_to_layer() : -1;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return cached;
        };
        CHECK(cached_after_ticks(3) == 2);
        CHECK(cached_after_ticks(8) == 7);
    }
    SECTION("finished: nothing loads until the panel is shown") {
        ViewHold view;
        lifecycle.on_job_state_changed(helix::PrintJobState::COMPLETE,
                                       helix::PrintOutcome::COMPLETE);
        REQUIRE(lifecycle.state() == PrintState::Complete);
        REQUIRE(lifecycle.want_viewer());
        controller.ensure_current();
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
        CHECK_FALSE(controller.background_pump_running());
    }

    controller.detach_widgets();
    controller.on_print_ended();
    controller.cancel_pending_load();
    helix::ui::gcode_viewer_discard_handoff();
    std::filesystem::remove(temp_path);
    helix::ui::gcode_viewer_clear(viewer);
    helix::ui::gcode_viewer_clear(src);
}

TEST_CASE_METHOD(print_status_preview_test::PrintStatusPreviewFixture,
                 "a hidden print status that downloads its file starts the render tick on load",
                 "[print_render][print_status][slow]") {
    // [slow]: a real download and parse of the mock printer's file.
    constexpr const char* kFile = "pause_markers_demo.gcode";
    transfers_.hold_transfers = false;
    lv_obj_t* thumb = lv_image_create(test_screen());
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    lv_obj_set_size(viewer, 120, 120);
    lv_obj_update_layout(viewer);

    PrintLifecycleState lifecycle;
    helix::ui::PrintPreviewController controller("TestPrintRenderLoad", state_, lifecycle,
                                                 helix::ui::PrintPreviewController::Host{
                                                     .show_viewer = [](bool) {},
                                                     .parsed_file_loaded = []() {},
                                                     .is_active = []() { return false; },
                                                 });
    controller.set_api(api_.get());
    controller.attach_widgets(thumb, viewer, nullptr);
    state_.print_state().begin_preparing(helix::PrintJobRef{kFile, "", ""});
    auto& render = helix::ui::ActivePrintRender::instance();
    render.add_view();
    lifecycle.on_job_state_changed(helix::PrintJobState::PRINTING, helix::PrintOutcome::NONE);

    // No parked parse to adopt: the file is fetched and parsed.
    controller.ensure_current();
    REQUIRE_FALSE(controller.background_pump_running());
    REQUIRE(wait_until([&] { return helix::ui::gcode_viewer_has_content(viewer); }, 30000));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(controller.background_pump_running());

    render.remove_view();
    controller.detach_widgets();
    controller.on_print_ended();
    controller.cancel_pending_load();
    helix::ui::gcode_viewer_clear(viewer);
}

namespace {

int live_timer_count() {
    int n = 0;
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t; t = lv_timer_get_next(t)) {
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "a tile appearing mid-print starts the hidden render",
                 "[print_render][print_status]") {
    constexpr const char* kFile = "tower.gcode";
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    auto& render = ActivePrintRender::instance();
    REQUIRE(render.view_count() == 0);

    lv_obj_t* thumb = lv_image_create(test_screen());
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    lv_obj_t* src = make_2d_viewer(test_screen());
    PrintLifecycleState lifecycle;
    lifecycle.on_job_state_changed(helix::PrintJobState::PRINTING, helix::PrintOutcome::NONE);
    auto controller = std::make_unique<helix::ui::PrintPreviewController>(
        "TestPrintRenderViews", get_printer_state(), lifecycle,
        helix::ui::PrintPreviewController::Host{
            .show_viewer = [](bool) {},
            .parsed_file_loaded = []() {},
            .is_active = []() { return false; },
        });
    controller->attach_widgets(thumb, viewer, nullptr);
    get_printer_state().print_state().begin_preparing(helix::PrintJobRef{kFile, "", ""});

    helix::test_access::gcode_viewer_install_loaded_file(src, make_tower(kFile));
    const std::string dir = get_helix_cache_dir("gcode_temp");
    std::filesystem::create_directories(dir);
    const std::string temp_path =
        dir + "/" + helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, kFile);
    std::ofstream(temp_path, std::ios::binary | std::ios::trunc) << "G1 X10 Y0 E1\n";
    REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));

    controller->ensure_current();
    REQUIRE_FALSE(helix::ui::gcode_viewer_has_content(viewer));

    // Nothing but the tile count changes.
    render.add_view();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(helix::ui::gcode_viewer_has_content(viewer));
    CHECK(controller->background_pump_running());

    // What the tile draws is that viewer's render.
    helix::ui::gcode_viewer_set_paused(viewer, true);
    REQUIRE(pump_viewer(viewer));
    const auto draw = [&render](lv_layer_t* layer, const lv_area_t& a) {
        return render.draw(layer, a);
    };
    CHECK(draw_on_canvas(32, 32, draw).drew);

    SECTION("the tile going away stops the tick") {
        render.remove_view();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK_FALSE(controller->background_pump_running());
        controller->detach_widgets();
    }
    SECTION("a controller destroyed mid-print takes its tick with it") {
        // Teardown is the point: a tick left behind fires into freed memory.
        lv_timer_handler();
        const int with_tick = live_timer_count();
        controller.reset();
        lv_timer_handler();
        CHECK(live_timer_count() < with_tick);
        render.remove_view();
    }

    controller.reset();
    render.set_source(nullptr);
    helix::ui::gcode_viewer_discard_handoff();
    helix::ui::UpdateQueue::instance().drain();
    std::filesystem::remove(temp_path);
    helix::ui::gcode_viewer_clear(viewer);
    helix::ui::gcode_viewer_clear(src);
    lv_obj_delete(viewer);
    lv_obj_delete(src);
    lv_obj_delete(thumb);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a job ending takes the tile's render down", "[print_render]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    auto& render = ActivePrintRender::instance();
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    render.set_source(viewer);
    REQUIRE(pump_viewer(viewer));
    render.refresh();
    REQUIRE(render_ready() == 1);

    // Nothing but the job's own state changes: the render follows it there.
    SECTION("complete") {
        helix::test::set_wire_state(get_printer_state(), PrintJobState::COMPLETE);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(render_ready() == 0);
    }
    SECTION("standby") {
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(render_ready() == 0);
    }

    render.set_source(nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
}

TEST_CASE_METHOD(LVGLUITestFixture, "the app's subject init brings up the render the tile binds",
                 "[print_render][init_order]") {
    auto& render = ActivePrintRender::instance();
    render.deinit_subjects();
    REQUIRE(lv_xml_get_subject(nullptr, "print_render_ready") == nullptr);

    SubjectInitializer si;
    SubjectInitializerTestAccess::init_core_and_state(si);

    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_obj_t* viewer = make_2d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    render.set_source(viewer);
    REQUIRE(pump_viewer(viewer));
    render.refresh();
    CHECK(render_ready() == 1);

    render.set_source(nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
}

// ---- The tile: render when ready, thumbnail otherwise ----

TEST_CASE_METHOD(LVGLUITestFixture,
                 "print_status tile shows the live render in place of the thumbnail",
                 "[print_render][print_status][panel_widget]") {
    auto& render = helix::ui::ActivePrintRender::instance();
    const int views_before = render.view_count();
    PrintStatusWidget widget(PrintStatusWidget::kWidgetId);
    auto* comp =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "panel_widget_print_status", nullptr));
    REQUIRE(comp != nullptr);
    widget.attach(comp, test_screen());
    // A tall Cell: the picture above the column has room.
    lv_obj_set_size(comp, 240, 420);
    widget.notify_size_changed(5, 8, 240, 420);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    process_lvgl(10);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(widget.verdict().rung == SizeRung::Cell);
    REQUIRE(widget.verdict().show_thumb);
    // The printing card's two render slots are what a hidden render is for.
    CHECK(render.view_count() == views_before + 2);

    const auto hidden = [comp](const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(comp, name);
        REQUIRE(obj != nullptr);
        return lv_obj_is_hidden(obj);
    };
    lv_subject_t* ready = lv_xml_get_subject(nullptr, "print_render_ready");
    REQUIRE(ready != nullptr);
    auto& ps = get_printer_state().print_state();

    ps.set_print_thumbnail("a.gcode", "A:assets/images/printer_200.png");
    process_lvgl(30);

    lv_subject_set_int(ready, 1);
    CHECK(hidden("ps_active_thumb_top"));
    CHECK_FALSE(hidden("ps_active_render_top"));

    SECTION("a print without a thumbnail still shows the render") {
        ps.set_print_thumbnail("plain.gcode", PrinterPrintState::no_thumbnail_placeholder());
        process_lvgl(30);
        CHECK_FALSE(hidden("ps_active_render_top"));
        CHECK(hidden("ps_active_thumb_top"));
    }
    SECTION("no render ready: the thumbnail as before") {
        lv_subject_set_int(ready, 0);
        CHECK_FALSE(hidden("ps_active_thumb_top"));
        CHECK(hidden("ps_active_render_top"));
    }

    lv_subject_set_int(ready, 0);
    widget.detach();
    lv_obj_delete(comp);
    CHECK(render.view_count() == views_before);
}

TEST_CASE_METHOD(LVGLUITestFixture, "print_status tile paints the live frame over its backdrop",
                 "[print_render][print_status][panel_widget]") {
    auto& render = ActivePrintRender::instance();
    PrintStatusWidget widget(PrintStatusWidget::kWidgetId);
    auto* comp =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "panel_widget_print_status", nullptr));
    REQUIRE(comp != nullptr);
    widget.attach(comp, test_screen());
    lv_obj_set_size(comp, 240, 420);
    widget.notify_size_changed(5, 8, 240, 420);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    process_lvgl(10);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(widget.verdict().rung == SizeRung::Cell);

    lv_obj_t* viewer = make_2d_viewer(test_screen());
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    render.set_source(viewer);
    REQUIRE(pump_viewer(viewer));
    render.refresh();
    REQUIRE(render_ready() == 1);
    process_lvgl(30);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    lv_obj_t* view = lv_obj_find_by_name(comp, "ps_active_render_top_view");
    REQUIRE(view != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(lv_obj_get_parent(view)));
    lv_obj_update_layout(comp);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(lv_obj_get_width(view) > 0);
    REQUIRE(lv_obj_get_height(view) > 0);

    // The same view with the frame and with the backdrop alone.
    lv_draw_buf_t* with_frame = lv_snapshot_take(view, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(with_frame != nullptr);
    render.set_source(nullptr);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "print_render_ready"), 1);
    process_lvgl(10);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_draw_buf_t* backdrop = lv_snapshot_take(view, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(backdrop != nullptr);
    REQUIRE(backdrop->header.w == with_frame->header.w);
    REQUIRE(backdrop->header.h == with_frame->header.h);

    int backdrop_opaque = 0;
    int differing = 0;
    for (uint32_t y = 0; y < backdrop->header.h; ++y) {
        const uint8_t* a = with_frame->data + y * with_frame->header.stride;
        const uint8_t* b = backdrop->data + y * backdrop->header.stride;
        for (uint32_t x = 0; x < backdrop->header.w; ++x) {
            backdrop_opaque += b[x * 4 + 3] == 0xFF ? 1 : 0;
            differing += std::memcmp(a + x * 4, b + x * 4, 4) != 0 ? 1 : 0;
        }
    }
    const int pixels = static_cast<int>(backdrop->header.w * backdrop->header.h);
    // The backdrop covers the view; the frame changes part of it.
    CHECK(backdrop_opaque == pixels);
    CHECK(differing > pixels / 50);
    lv_draw_buf_destroy(with_frame);
    lv_draw_buf_destroy(backdrop);

    lv_subject_set_int(lv_xml_get_subject(nullptr, "print_render_ready"), 0);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
    widget.detach();
    lv_obj_delete(comp);
}

// ---- The view's backdrop: its own, built outside the draw ----

namespace {

/// Two views of different sizes, with a live render to show.
struct TwoViews {
    lv_obj_t* small = nullptr;
    lv_obj_t* large = nullptr;
    lv_obj_t* viewer = nullptr;
    lv_subject_t* ready = nullptr;

    explicit TwoViews(lv_obj_t* parent) {
        ready = lv_xml_get_subject(nullptr, "print_render_ready");
        REQUIRE(ready != nullptr);
        helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        viewer = make_2d_viewer(parent);
        helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
        ActivePrintRender::instance().set_source(viewer);
        REQUIRE(pump_viewer(viewer));
        small = static_cast<lv_obj_t*>(lv_xml_create(parent, "print_render_view", nullptr));
        large = static_cast<lv_obj_t*>(lv_xml_create(parent, "print_render_view", nullptr));
        REQUIRE(small != nullptr);
        REQUIRE(large != nullptr);
        lv_obj_set_size(small, 100, 60);
        lv_obj_set_size(large, 200, 120);
        lv_obj_set_pos(large, 0, 80);
        lv_obj_update_layout(parent);
        ActivePrintRender::instance().refresh();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(lv_subject_get_int(ready) == 1);
    }
    ~TwoViews() {
        ActivePrintRender::instance().set_source(nullptr);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_obj_delete(small);
        lv_obj_delete(large);
        helix::ui::gcode_viewer_clear(viewer);
        lv_obj_delete(viewer);
    }
};

bool has_size(const lv_draw_buf_t* buf, uint32_t w, uint32_t h) {
    return buf && buf->header.w == w && buf->header.h == h;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "each print_render_view draws its own backdrop at its own size",
                 "[print_render]") {
    TwoViews views(test_screen());
    using helix::ui::print_render_view_backdrop;
    const lv_draw_buf_t* small_buf = print_render_view_backdrop(views.small);
    const lv_draw_buf_t* large_buf = print_render_view_backdrop(views.large);
    CHECK(has_size(small_buf, 100, 60));
    CHECK(has_size(large_buf, 200, 120));
    const uint32_t builds = helix::ui::print_render_view_backdrop_builds();

    // Drawing them in turn, frame after frame, builds nothing new.
    for (int i = 0; i < 4; ++i) {
        for (lv_obj_t* view : {views.small, views.large}) {
            lv_draw_buf_t* snap = lv_snapshot_take(view, LV_COLOR_FORMAT_ARGB8888);
            REQUIRE(snap != nullptr);
            lv_draw_buf_destroy(snap);
        }
    }
    CHECK(helix::ui::print_render_view_backdrop_builds() == builds);
    CHECK(print_render_view_backdrop(views.small) == small_buf);
    CHECK(print_render_view_backdrop(views.large) == large_buf);
    CHECK(has_size(print_render_view_backdrop(views.small), 100, 60));
    CHECK(has_size(print_render_view_backdrop(views.large), 200, 120));

    // No render, no backdrop.
    ActivePrintRender::instance().set_source(nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(lv_subject_get_int(views.ready) == 0);
    CHECK(print_render_view_backdrop(views.small) == nullptr);
    CHECK(print_render_view_backdrop(views.large) == nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a theme change rebuilds each view's backdrop before any draw",
                 "[print_render]") {
    TwoViews views(test_screen());
    const uint32_t builds = helix::ui::print_render_view_backdrop_builds();

    theme_manager_toggle_dark_mode();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(helix::ui::print_render_view_backdrop_builds() == builds + 2);
    CHECK(has_size(helix::ui::print_render_view_backdrop(views.small), 100, 60));
    CHECK(has_size(helix::ui::print_render_view_backdrop(views.large), 200, 120));

    theme_manager_toggle_dark_mode();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE_METHOD(print_status_panel_test::PrintStatusPanelFixture,
                 "a memory-pressure clear of the print status viewer takes the tile's render down",
                 "[print_render][print_status][memory_pressure]") {
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    lv_obj_t* viewer = PrintStatusPanelTestAccess::gcode_viewer(panel());
    REQUIRE(viewer != nullptr);
    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Layer2D);
    helix::test_access::gcode_viewer_install_loaded_file(viewer, make_tower());
    REQUIRE(pump_viewer(viewer));
    auto& render = ActivePrintRender::instance();
    render.refresh();
    REQUIRE(render_ready() == 1);

    helix::ui::gcode_viewer_clear_all_active();
    CHECK(render_ready() == 0);
}

TEST_CASE_METHOD(print_status_preview_test::PrintStatusPreviewFixture,
                 "closing the print status overlay keeps the load the home tile waits on",
                 "[print_render][print_status]") {
    constexpr const char* kFile = "pause_markers_demo.gcode";
    helix::ui::gcode_viewer_set_render_mode(viewer_, helix::GcodeViewerRenderMode::Layer2D);
    helix::test::set_wire_state(state_, PrintJobState::PRINTING);
    drain();
    auto& render = ActivePrintRender::instance();
    render.add_view();
    report_print(kFile);
    REQUIRE(transfers_.held_count() == 0);

    panel_->on_deactivating(DeactivateReason::NavigateAway);

    CHECK(wait_until([&] { return transfers_.held_count() > 0; }, 2000));
    render.remove_view();
    transfers_.release(kFile);
    drain();
}
