// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/breadcrumb_capture.h"
#include "../ui_test_utils.h"
#include "gcode_layer_renderer.h"
#include "gcode_parser.h"
#include "gcode_projection.h"
#include "gcode_selection_style.h"
#include "gcode_streaming_controller.h"
#include "test_helpers/gcode_layer_renderer_test_access.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unistd.h>
#include <unordered_set>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

namespace {

// Helper to build a ParsedGCodeFile with named objects and an unnamed segment.
//
// Layout (TOP_DOWN, world coords):
//   "cube1" : segment from (10,20) to (50,20)   -- y=20
//   "cube2" : segment from (10,80) to (50,80)   -- y=80
//   unnamed : segment from (10,50) to (50,50)   -- y=50
//
// All at z=0.2, single layer.
ParsedGCodeFile make_test_gcode() {
    ParsedGCodeFile gcode;
    Layer layer;
    layer.z_height = 0.2f;

    // Expand bounding box to cover all segments
    layer.bounding_box.expand(glm::vec3(10.0f, 20.0f, 0.2f));
    layer.bounding_box.expand(glm::vec3(50.0f, 80.0f, 0.2f));

    // Object "cube1" - segments at x=[10,50], y=20
    ToolpathSegment seg1;
    seg1.start = glm::vec3(10.0f, 20.0f, 0.2f);
    seg1.end = glm::vec3(50.0f, 20.0f, 0.2f);
    seg1.is_extrusion = true;
    seg1.object_name_index = gcode.intern_object_name("cube1");
    layer.segments.push_back(seg1);

    // Object "cube2" - segments at x=[10,50], y=80
    ToolpathSegment seg2;
    seg2.start = glm::vec3(10.0f, 80.0f, 0.2f);
    seg2.end = glm::vec3(50.0f, 80.0f, 0.2f);
    seg2.is_extrusion = true;
    seg2.object_name_index = gcode.intern_object_name("cube2");
    layer.segments.push_back(seg2);

    // Unnamed segment at y=50
    ToolpathSegment seg3;
    seg3.start = glm::vec3(10.0f, 50.0f, 0.2f);
    seg3.end = glm::vec3(50.0f, 50.0f, 0.2f);
    seg3.is_extrusion = true;
    // object_name_index left as -1 (default)
    layer.segments.push_back(seg3);

    layer.segment_count_extrusion = 3;
    layer.segment_count_travel = 0;

    gcode.layers.push_back(std::move(layer));
    gcode.total_segments = 3;

    // Set global bounding box
    gcode.global_bounding_box.expand(glm::vec3(10.0f, 20.0f, 0.2f));
    gcode.global_bounding_box.expand(glm::vec3(50.0f, 80.0f, 0.2f));

    return gcode;
}

} // namespace

// Exclude Object Support

// Pick Object At - the top-down fixture

// Crash-diagnostics breadcrumb

// Pick Object At - whole-stack hit testing
//
// The view draws every layer up to current_layer_, so picking has to match. A
// full preview parks current_layer_ on the TOP layer, whose segments are often
// a sliver in one corner. The fixtures below populate ParsedGCodeFile::objects with 3D
// boxes, which the projected-AABB stage of the picker consumes.

namespace {

constexpr int kPickCanvas = 200;

// Mirror of the renderer's own projection so these tests can name a click point
// in world millimetres instead of hard-coded pixels. auto_fit() feeds
// compute_auto_fit() the global bounding box with the default 5% padding, and
// content_offset_y_percent_ defaults to 0. The view mode is a parameter because
// TOP_DOWN discards Z entirely - only FRONT maps Z to a screen
// coordinate, so only FRONT can show the drawn-Z clamp moving a footprint.
glm::ivec2 project_expected(const AABB& fit_box, float x, float y, float z = 0.0f,
                            ViewMode view = ViewMode::TOP_DOWN) {
    auto fit = compute_auto_fit(fit_box, view, kPickCanvas, kPickCanvas);
    ProjectionParams params;
    params.view_mode = view;
    params.scale = fit.scale;
    params.offset_x = fit.offset_x;
    params.offset_y = fit.offset_y;
    params.offset_z = fit.offset_z;
    params.canvas_width = kPickCanvas;
    params.canvas_height = kPickCanvas;
    return project(params, x, y, z);
}

bool xy_inside(const AABB& box, float x, float y) {
    return x >= box.min.x && x <= box.max.x && y >= box.min.y && y <= box.max.y;
}

// Grow `layer` and `gcode` by one extrusion segment attributed to `object`,
// mirroring GCodeParser: the object's bounding_box is expanded over that
// object's own extrusion endpoints, so it spans the object's full Z range
// rather than a single layer.
void add_object_segment(ParsedGCodeFile& gcode, Layer& layer, const std::string& object,
                        const glm::vec3& start, const glm::vec3& end) {
    ToolpathSegment seg;
    seg.start = start;
    seg.end = end;
    seg.is_extrusion = true;
    seg.object_name_index = gcode.intern_object_name(object);
    layer.segments.push_back(seg);
    layer.segment_count_extrusion++;
    layer.bounding_box.expand(start);
    layer.bounding_box.expand(end);

    gcode.global_bounding_box.expand(start);
    gcode.global_bounding_box.expand(end);
    gcode.total_segments++;

    GCodeObject& obj = gcode.objects[object];
    obj.name = object;
    obj.bounding_box.expand(start);
    obj.bounding_box.expand(end);
}

// Object "body" spans layers 0..3 as two rails across XY [10,50]x[10,50]. The
// TOP layer (4) holds only a short patch parked at y=90, far from the body.
ParsedGCodeFile make_tall_object_gcode() {
    ParsedGCodeFile gcode;
    for (int i = 0; i < 4; ++i) {
        Layer layer;
        layer.z_height = 0.2f * static_cast<float>(i);
        const float z = layer.z_height;
        add_object_segment(gcode, layer, "body", {10.0f, 10.0f, z}, {50.0f, 10.0f, z});
        add_object_segment(gcode, layer, "body", {10.0f, 50.0f, z}, {50.0f, 50.0f, z});
        gcode.layers.push_back(std::move(layer));
    }
    Layer top;
    top.z_height = 0.8f;
    add_object_segment(gcode, top, "body", {10.0f, 90.0f, 0.8f}, {14.0f, 90.0f, 0.8f});
    gcode.layers.push_back(std::move(top));
    return gcode;
}

// Two L-shaped objects on one layer whose projected boxes overlap in
// XY [40,60]x[40,60], so a click there is a candidate for both:
//   "alpha": rail x=10 (y 10..60) + rail y=50 (x 10..60)  -> box [10,60]x[10,60]
//   "beta" : rail x=90 (y 40..90) + rail y=90 (x 40..90)
//            + rail x=55 (y 40..90)                       -> box [40,90]x[40,90]
// "alpha" sorts first in the std::map, so a picker that just returned the first
// containing box would always answer "alpha".
ParsedGCodeFile make_overlapping_boxes_gcode() {
    ParsedGCodeFile gcode;
    Layer layer;
    layer.z_height = 0.2f;
    const float z = 0.2f;
    add_object_segment(gcode, layer, "alpha", {10.0f, 10.0f, z}, {10.0f, 60.0f, z});
    add_object_segment(gcode, layer, "alpha", {10.0f, 50.0f, z}, {60.0f, 50.0f, z});
    add_object_segment(gcode, layer, "beta", {90.0f, 40.0f, z}, {90.0f, 90.0f, z});
    add_object_segment(gcode, layer, "beta", {40.0f, 90.0f, z}, {90.0f, 90.0f, z});
    add_object_segment(gcode, layer, "beta", {55.0f, 40.0f, z}, {55.0f, 90.0f, z});
    gcode.layers.push_back(std::move(layer));
    return gcode;
}

// 12 z-steps. The bottom layer is object "base" in the low XY corner; every
// layer above is object "tower" in the high corner. As slicers write it, each
// EXCLUDE_OBJECT_START comes before the Z move that opens its layer.
std::string make_streaming_pick_gcode() {
    std::ostringstream out;
    out << "; streaming pick fixture\nG28\nG90\nM82\n";
    int e = 1;
    for (int i = 0; i < 12; ++i) {
        const char* name = (i == 0) ? "base" : "tower";
        const int x0 = (i == 0) ? 10 : 70;
        const int y0 = (i == 0) ? 10 : 70;
        out << "EXCLUDE_OBJECT_START NAME=" << name << "\n";
        out << "G1 Z" << (0.2f * static_cast<float>(i + 1)) << " F1000\n";
        out << "G1 X" << x0 << " Y" << y0 << " F3000\n";
        out << "G1 X" << (x0 + 20) << " Y" << y0 << " E" << e++ << "\n";
        out << "G1 X" << (x0 + 20) << " Y" << (y0 + 20) << " E" << e++ << "\n";
        out << "EXCLUDE_OBJECT_END NAME=" << name << "\n";
    }
    return out.str();
}

class TempPickGCodeFile {
  public:
    explicit TempPickGCodeFile(const std::string& content) {
        char temp_path[] = "/tmp/gcode_pick_test_XXXXXX";
        int fd = ::mkstemp(temp_path);
        REQUIRE(fd != -1);
        ::close(fd);
        path_ = temp_path;
        std::ofstream file(path_);
        file << content;
    }
    ~TempPickGCodeFile() {
        ::remove(path_.c_str());
    }
    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

// Full-file renderer wired the way the preview panel wires it.
void configure(GCodeLayerRenderer& renderer, const ParsedGCodeFile& gcode, int layer,
               GCodeLayerRenderer::ViewMode view = GCodeLayerRenderer::ViewMode::TOP_DOWN) {
    renderer.set_gcode(&gcode);
    renderer.set_canvas_size(kPickCanvas, kPickCanvas);
    GCodeLayerRendererTestAccess::set_view_mode(renderer, view);
    renderer.auto_fit();
    renderer.set_current_layer(layer);
}

// A part and a separate exclude-object whose name trips
// name_looks_like_support(), on one layer, disjoint in XY.
ParsedGCodeFile make_support_object_gcode() {
    ParsedGCodeFile gcode;
    Layer layer;
    layer.z_height = 0.2f;
    const float z = 0.2f;
    add_object_segment(gcode, layer, "widget", {10.0f, 10.0f, z}, {50.0f, 10.0f, z});
    add_object_segment(gcode, layer, "widget", {10.0f, 50.0f, z}, {50.0f, 50.0f, z});
    add_object_segment(gcode, layer, "widget_Support", {70.0f, 10.0f, z}, {110.0f, 10.0f, z});
    add_object_segment(gcode, layer, "widget_Support", {70.0f, 50.0f, z}, {110.0f, 50.0f, z});
    gcode.layers.push_back(std::move(layer));
    return gcode;
}

} // namespace

// current_layer_ is the top layer, whose only segments sit at y=90; the click is
// in the middle of the object's body, 20mm clear of every rail on every layer,
// so only the projected-box stage can find it.
TEST_CASE("pick_object_at picks an object whose body is below the current layer",
          "[layer_renderer][pick]") {
    GCodeLayerRenderer renderer;
    auto gcode = make_tall_object_gcode();
    // EXCLUDE_OBJECT_DEFINE with no extrusion after it: the box is still +/-inf.
    GCodeObject& ghost = gcode.objects["ghost"];
    ghost.name = "ghost";
    REQUIRE(ghost.bounding_box.is_empty());
    configure(renderer, gcode, 4);

    const AABB& fit_box = gcode.global_bounding_box;
    const glm::ivec2 body = project_expected(fit_box, 30.0f, 30.0f);
    const glm::ivec2 top_patch = project_expected(fit_box, 12.0f, 90.0f);
    const glm::ivec2 lower_rail = project_expected(fit_box, 30.0f, 10.0f);
    // Far from any segment, so a pass cannot come from segment proximity.
    REQUIRE(glm::distance(glm::vec2(body), glm::vec2(top_patch)) > 15.0f);
    REQUIRE(glm::distance(glm::vec2(body), glm::vec2(lower_rail)) > 15.0f);

    const auto result = renderer.pick_object_at(body.x, body.y);
    REQUIRE(result.has_value());
    CHECK(result.value() == "body");

    // 40px past either side of the box is clear of PICK_THRESHOLD_PX.
    const glm::ivec2 left = project_expected(fit_box, 10.0f, 30.0f);
    const glm::ivec2 right = project_expected(fit_box, 50.0f, 30.0f);
    CHECK_FALSE(renderer.pick_object_at(left.x - 40, left.y).has_value());
    CHECK_FALSE(renderer.pick_object_at(right.x + 40, right.y).has_value());
}

TEST_CASE("pick_object_at disambiguates overlapping projected boxes by segment distance",
          "[layer_renderer][pick]") {
    GCodeLayerRenderer renderer;
    auto gcode = make_overlapping_boxes_gcode();
    configure(renderer, gcode, 0);

    const AABB& fit_box = gcode.global_bounding_box;
    const AABB& alpha_box = gcode.objects.at("alpha").bounding_box;
    const AABB& beta_box = gcode.objects.at("beta").bounding_box;

    // Fixture guard: this click is inside BOTH boxes, so the tie has to be
    // broken by geometry. It sits on beta's x=55 rail and 9mm (~20px) from
    // alpha's nearest rail.
    REQUIRE(xy_inside(alpha_box, 55.0f, 41.0f));
    REQUIRE(xy_inside(beta_box, 55.0f, 41.0f));

    const glm::ivec2 on_beta = project_expected(fit_box, 55.0f, 41.0f);
    auto beta_hit = renderer.pick_object_at(on_beta.x, on_beta.y);
    REQUIRE(beta_hit.has_value());
    CHECK(beta_hit.value() == "beta");

    // And a click only alpha's box contains still resolves to alpha.
    REQUIRE_FALSE(xy_inside(beta_box, 10.0f, 20.0f));
    const glm::ivec2 on_alpha = project_expected(fit_box, 10.0f, 20.0f);
    auto alpha_hit = renderer.pick_object_at(on_alpha.x, on_alpha.y);
    REQUIRE(alpha_hit.has_value());
    CHECK(alpha_hit.value() == "alpha");
}

TEST_CASE("pick_object_at in streaming mode walks past uncached layers",
          "[layer_renderer][pick][streaming]") {
    TempPickGCodeFile file(make_streaming_pick_gcode());
    GCodeStreamingController controller;
    REQUIRE(controller.open_file(file.path()));

    const int layer_count = static_cast<int>(controller.get_layer_count());
    REQUIRE(layer_count >= 12);

    GCodeLayerRenderer renderer;
    renderer.set_streaming_controller(&controller);
    renderer.set_canvas_size(kPickCanvas, kPickCanvas);
    GCodeLayerRendererTestAccess::set_view_mode(renderer, GCodeLayerRenderer::ViewMode::TOP_DOWN);
    renderer.auto_fit();

    // Cache only the bottom of the file. kDefaultPrefetchRadius is 3, so
    // everything above layer 3 stays uncached and try_get_layer_segments()
    // returns null there - the downward walk has to skip it, never seek.
    (void)controller.get_layer_segments(0);
    controller.wait_for_prefetch_idle();
    REQUIRE_FALSE(controller.is_layer_cached(static_cast<size_t>(layer_count - 1)));

    renderer.set_current_layer(layer_count - 1);

    const auto& stats = controller.get_index_stats();
    REQUIRE(stats.has_xy_bounds());
    AABB fit_box;
    fit_box.min = {stats.min_x, stats.min_y, stats.min_z};
    fit_box.max = {stats.max_x, stats.max_y, stats.max_z};

    // On "base"'s rail, which lives only on the bottom (cached) layer.
    const glm::ivec2 on_base = project_expected(fit_box, 20.0f, 10.0f);
    std::optional<std::string> result;
    REQUIRE_NOTHROW(result = renderer.pick_object_at(on_base.x, on_base.y));
    REQUIRE(result.has_value());
    CHECK(result.value() == "base");
}

// Pick Object At - an invisible object must not be pickable
//
// Stage 1 projects each object's whole 3D bounding box, but render() only draws
// layers 0..current_layer_. Without clamping the box to the drawn Z range, an
// object that has not started printing is fully pickable while completely
// invisible, and a partly-printed one claims screen area above its drawn top.
// You cannot exclude what you cannot see, so both are UX failures.

// Picking under FRONT, the projection the preview ships with. FRONT rotates XY
// by 45 degrees and folds Z into screen y, so a footprint and a segment
// distance there differ from TOP_DOWN's; these cases name every click in world
// millimetres and derive the pixels through the same projection.

// Selection index-map wiring.
//
// Selection is classified by interned object index through SelectionState, which
// only answers correctly once rebuild_index_map() has been fed the object-name
// table. Miss a wiring site and selection silently stops working while the
// setter cases above, which only check that the setters accept a set, stay green.
//
// These assert the rendered colour, which is the end of the chain.

namespace {

/// True when `seg` draws as the grey of what it would draw as un-excluded.
bool is_excluded_colour(const GCodeLayerRenderer& renderer, const ParsedGCodeFile& gcode,
                        const ToolpathSegment& seg) {
    GCodeLayerRenderer plain;
    plain.set_gcode(&gcode);
    const lv_color_t base = plain.get_segment_color(seg);
    const lv_color_t want =
        lv_color_hex(helix::gcode::selection::excluded_grey(lv_color_to_u32(base) & 0xFFFFFF));
    const lv_color_t c = renderer.get_segment_color(seg);
    return c.red == want.red && c.green == want.green && c.blue == want.blue;
}

} // namespace

TEST_CASE("an exclusion greys its object and is re-mapped when another file loads",
          "[layer_renderer][exclude]") {
    // PrinterState can deliver excluded_objects before the file has parsed, so set it first.
    ParsedGCodeFile first = make_test_gcode();
    GCodeLayerRenderer renderer;
    renderer.set_excluded_objects({"cube1"});
    renderer.set_gcode(&first);
    const auto& segs = first.layers[0].segments;
    REQUIRE(is_excluded_colour(renderer, first, segs[0]));       // cube1
    REQUIRE_FALSE(is_excluded_colour(renderer, first, segs[1])); // cube2
    REQUIRE_FALSE(is_excluded_colour(renderer, first, segs[2])); // unnamed

    // The same object count must not keep the first file's name-to-index map.
    ParsedGCodeFile second;
    Layer layer;
    layer.z_height = 0.2f;
    for (const auto& [name, y] : {std::pair{"cubeA", 20.0f}, std::pair{"cubeB", 80.0f}}) {
        ToolpathSegment seg;
        seg.start = glm::vec3(10.0f, y, 0.2f);
        seg.end = glm::vec3(50.0f, y, 0.2f);
        seg.is_extrusion = true;
        seg.object_name_index = second.intern_object_name(name);
        layer.bounding_box.expand(seg.start);
        layer.bounding_box.expand(seg.end);
        layer.segments.push_back(seg);
    }
    second.layers.push_back(layer);
    renderer.set_gcode(&second);
    CHECK_FALSE(is_excluded_colour(renderer, second, second.layers[0].segments[0]));
    CHECK_FALSE(is_excluded_colour(renderer, second, second.layers[0].segments[1]));
}

// Selection halo (the white silhouette outline).
//
// A selected object keeps its filament colour and is marked by a white halo
// drawn beneath its strokes: the halo pass runs first at a wider width, then the
// normal pass paints over it, so only the object's outer boundary stays white.
// That is what traces the real toolpath contour rather than the convex hull the
// slicer's EXCLUDE_OBJECT_DEFINE POLYGON gives us.
//
// Asserted by counting white pixels rather than probing coordinates: FRONT view
// is isometric, so where a segment lands is a projection detail, but "white
// appears only when something is selected" is the actual contract.

namespace {

// Drive enough frames to get past kWarmupFrames and run the solid cache path,
// then report how many canvas pixels are near-white and how many are painted.
// Drive frames until the progressive solid cache reports it is complete.
//
// A fixed frame count is NOT deterministic here: layers_per_frame_ is adaptive
// when config_layers_per_frame_ is 0, so under machine load a frame can advance
// the cache by zero layers and a "render 6 frames" harness silently measures a
// half-built cache. That produced painted=0 for one render and painted=141 for
// an identical one. needs_more_frames() is the renderer's own completion signal.
void drive_until_cached(GCodeLayerRenderer& renderer, lv_obj_t* canvas) {
    // The canvas must have a resolved size/position before init_layer, or the
    // first layer of a test gets an unusable clip area and the blit lands
    // nowhere -- which showed up as the FIRST drive in each test case painting
    // zero pixels while later ones in the same case worked.
    lv_obj_update_layout(canvas);

    auto frame = [&]() {
        lv_layer_t layer;
        lv_area_t clip = {0, 0, 199, 199};
        lv_canvas_init_layer(canvas, &layer);
        renderer.render(&layer, &clip);
        lv_canvas_finish_layer(canvas, &layer);
        lv_timer_handler_safe();
    };
    // kWarmupFrames deliberately skips heavy caching; get past it first.
    for (int i = 0; i < 3; ++i) {
        frame();
    }
    int guard = 0;
    while (renderer.needs_more_frames() && guard++ < 500) {
        frame();
    }
    REQUIRE(guard < 500); // cache never completed: harness bug, not a halo bug
    frame();              // final frame blits the completed cache to the canvas
}

struct RenderCounts {
    int white = 0;
    int painted = 0; ///< by alpha: black segments count too
    int red = 0;     ///< red over blue (ARGB8888 is BGRA)
    int blue = 0;
};

/// Draw the finished cache onto a cleared canvas and count its pixels.
RenderCounts draw_and_count(GCodeLayerRenderer& renderer, uint8_t* buf, lv_obj_t* canvas) {
    std::fill(buf, buf + 200 * 200 * 4, uint8_t{0});
    drive_until_cached(renderer, canvas);
    RenderCounts c;
    for (int i = 0; i < 200 * 200; ++i) {
        const uint8_t b = buf[i * 4 + 0];
        const uint8_t g = buf[i * 4 + 1];
        const uint8_t r = buf[i * 4 + 2];
        if (buf[i * 4 + 3] == 0) {
            continue;
        }
        ++c.painted;
        c.white += r >= 240 && g >= 240 && b >= 240;
        c.red += r > b;
        c.blue += b > r;
    }
    return c;
}

/// A renderer on layer 0 with every source of stray white or per-frame variation off.
void configure_for_count(GCodeLayerRenderer& renderer, ParsedGCodeFile& gcode) {
    renderer.set_gcode(&gcode);
    renderer.set_ghost_mode(false);   // no background thread: deterministic
    renderer.set_ssao_enabled(false); // the shading pass would add white of its own
    // A selected stroke is always drawn aliased, so an AA fringe would skew the footprint.
    renderer.set_antialias_enabled(false);
    renderer.set_canvas_size(200, 200);
    renderer.set_current_layer(0);
}

struct CountCanvasFixture : LVGLTestFixture {
    CountCanvasFixture() {
        canvas = lv_canvas_create(test_screen());
        REQUIRE(canvas != nullptr);
        lv_canvas_set_buffer(canvas, buf, 200, 200, LV_COLOR_FORMAT_ARGB8888);
    }
    lv_obj_t* canvas = nullptr;
    static inline uint8_t buf[200 * 200 * 4];
};

RenderCounts render_and_count(const std::unordered_set<std::string>& highlighted,
                              ParsedGCodeFile& gcode, uint8_t* buf, lv_obj_t* canvas) {
    GCodeLayerRenderer renderer;
    configure_for_count(renderer, gcode);
    renderer.set_highlighted_objects(highlighted);
    return draw_and_count(renderer, buf, canvas);
}

} // namespace

TEST_CASE_METHOD(CountCanvasFixture,
                 "a selection draws a white rim inside each selected object and nowhere else",
                 "[layer_renderer][halo]") {
    auto gcode = make_test_gcode();
    const auto plain = render_and_count({}, gcode, buf, canvas);
    const auto one = render_and_count({"cube1"}, gcode, buf, canvas);
    const auto both = render_and_count({"cube1", "cube2"}, gcode, buf, canvas);
    INFO("plain: painted=" << plain.painted << " white=" << plain.white);
    INFO("one: painted=" << one.painted << " white=" << one.white);
    INFO("both: white=" << both.white);

    // The default teal only darkens with depth, so nothing is white unselected;
    // if this fails the white threshold is wrong, not the halo.
    REQUIRE(plain.painted > 0);
    REQUIRE(plain.white == 0);
    // The rim is the only source of white.
    REQUIRE(one.white > 0);
    // The object covers the same pixels selected: a rim painted wider than the
    // object grows the footprint and floods sloped walls with white nothing covers.
    REQUIRE(one.painted == plain.painted);
    // A rim is a boundary, so a minority of the object's pixels; a flood would
    // still satisfy "white > 0".
    REQUIRE(one.white * 2 < one.painted);
    // A halo keyed on anything but the selected objects would not grow with them.
    REQUIRE(both.white > one.white);
}

TEST_CASE_METHOD(CountCanvasFixture, "clearing the selection removes the halo",
                 "[layer_renderer][halo]") {
    auto gcode = make_test_gcode();
    GCodeLayerRenderer renderer;
    configure_for_count(renderer, gcode);
    renderer.set_highlighted_objects({"cube1"});
    REQUIRE(draw_and_count(renderer, buf, canvas).white > 0);
    // The rim is stamped into the solid cache, so deselecting must invalidate it.
    renderer.set_highlighted_objects({});
    REQUIRE(draw_and_count(renderer, buf, canvas).white == 0);
}

// Both caches hold pixels, so a color change must drop them.
TEST_CASE_METHOD(CountCanvasFixture, "a new extrusion color repaints a completed solid cache",
                 "[layer_renderer][color]") {
    auto gcode = make_test_gcode();
    GCodeLayerRenderer renderer;
    configure_for_count(renderer, gcode);

    renderer.set_extrusion_color(lv_color_hex(0xFF0000));
    const auto first = draw_and_count(renderer, buf, canvas);
    REQUIRE(first.red > 0);
    REQUIRE(first.blue == 0);

    renderer.set_extrusion_color(lv_color_hex(0x0000FF));
    const auto second = draw_and_count(renderer, buf, canvas);
    INFO("red=" << second.red << " blue=" << second.blue);
    CHECK(second.red == 0);
    CHECK(second.blue > 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "a new extrusion colour or a tool palette drops the built ghost",
                 "[layer_renderer][color][ghost]") {
    auto gcode = make_test_gcode();
    GCodeLayerRenderer renderer;
    renderer.set_gcode(&gcode);
    renderer.set_extrusion_color(lv_color_hex(0xFF0000));

    renderer.pump_offscreen_build(200, 200);
    GCodeLayerRendererTestAccess::join_ghost_build(renderer);
    renderer.pump_offscreen_build(200, 200);
    REQUIRE(renderer.has_ghost_output());

    SECTION("extrusion colour") {
        // The same color is not a change, so a healthy ghost survives it.
        renderer.set_extrusion_color(lv_color_hex(0xFF0000));
        CHECK(renderer.has_ghost_output());
        renderer.set_extrusion_color(lv_color_hex(0x0000FF));
        CHECK_FALSE(renderer.has_ghost_output());
    }
    SECTION("tool palette") {
        renderer.set_tool_color_palette({"#112233", "#445566"});
        CHECK_FALSE(renderer.has_ghost_output());
    }
}

// First-output reveal gate
//
// The viewer fires its one-shot first-frame callback (which hides the slicer
// thumbnail) once the 2D canvas holds real content. The ghost copy is that
// moment: the ghost buffer blit is the first frame with anything on it, and
// the solid cache keeps building visibly on top of it afterwards. Waiting for
// the full build instead left the render drawing behind a mostly-transparent
// OrcaSlicer thumbnail for the whole build window.

// Ownership of the one ghost buffer: ghost_raw_buffer_ owns the pixels and the
// published header only points at them. Every way the ghost goes away (a
// replacement build, a cancel mid-build, the renderer's end) must drop the
// header before the pixels are freed or rewritten. Run under ASAN this also
// catches a leak or a read of freed pixels.
TEST_CASE_METHOD(LVGLTestFixture, "a ghost replaced, cancelled or torn down drops its view first",
                 "[layer_renderer][ghost][memory]") {
    constexpr int kPx = 200;
    auto gcode = make_support_object_gcode();
    auto publish = [&](GCodeLayerRenderer& r) {
        r.pump_offscreen_build(kPx, kPx);
        GCodeLayerRendererTestAccess::join_ghost_build(r);
        r.pump_offscreen_build(kPx, kPx);
    };

    SECTION("the ghost is published from the buffer it was drawn in, then replaced") {
        // One canvas-sized buffer for its whole life: the worker draws it, LVGL blits it.
        GCodeLayerRenderer renderer;
        renderer.set_gcode(&gcode);
        renderer.pump_offscreen_build(kPx, kPx);
        GCodeLayerRendererTestAccess::join_ghost_build(renderer);
        REQUIRE(renderer.is_ghost_build_complete());
        CHECK(GCodeLayerRendererTestAccess::published_ghost(renderer) == nullptr);
        renderer.pump_offscreen_build(kPx, kPx);
        REQUIRE(renderer.has_ghost_output());
        const lv_draw_buf_t* published = GCodeLayerRendererTestAccess::published_ghost(renderer);
        REQUIRE(published != nullptr);
        CHECK(published->data == GCodeLayerRendererTestAccess::ghost_pixels(renderer));
        CHECK(published->header.w == static_cast<uint32_t>(kPx));
        CHECK(published->header.h == static_cast<uint32_t>(kPx));
        CHECK(published->header.stride == GCodeLayerRendererTestAccess::ghost_stride(renderer));
        CHECK(renderer.memory_report().bytes_for("ghost_cache") ==
              static_cast<size_t>(kPx) * kPx * 4);
        CHECK(renderer.memory_report().bytes_for("ghost_raw") == 0);

        renderer.set_tool_color_overrides({0xFF0000u}); // invalidates both caches
        CHECK(GCodeLayerRendererTestAccess::published_ghost(renderer) == nullptr);
        CHECK_FALSE(renderer.has_ghost_output());

        publish(renderer);
        REQUIRE(renderer.has_ghost_output());
        CHECK(GCodeLayerRendererTestAccess::published_ghost(renderer)->data ==
              GCodeLayerRendererTestAccess::ghost_pixels(renderer));
    }

    SECTION("invalidation discards a built, unpublished ghost instead of copying it stale") {
        GCodeLayerRenderer renderer;
        renderer.set_gcode(&gcode);
        renderer.pump_offscreen_build(kPx, kPx);
        GCodeLayerRendererTestAccess::join_ghost_build(renderer);
        REQUIRE(renderer.is_ghost_build_complete());
        REQUIRE_FALSE(renderer.has_ghost_output());

        renderer.set_tool_color_overrides({0xFF0000u});
        renderer.pump_offscreen_build(kPx, kPx);
        REQUIRE_FALSE(renderer.has_ghost_output());

        GCodeLayerRendererTestAccess::join_ghost_build(renderer);
        renderer.pump_offscreen_build(kPx, kPx);
        REQUIRE(renderer.has_ghost_output());
    }

    SECTION("a build cancelled before it finishes publishes nothing") {
        GCodeLayerRenderer renderer;
        renderer.set_gcode(&gcode);
        publish(renderer);
        REQUIRE(renderer.has_ghost_output());

        // Restart the build, then cancel it by swapping the data source.
        renderer.set_tool_color_overrides({0x00FF00u});
        renderer.pump_offscreen_build(kPx, kPx);
        CHECK(GCodeLayerRendererTestAccess::published_ghost(renderer) == nullptr);
        renderer.set_gcode(nullptr);
        CHECK(GCodeLayerRendererTestAccess::published_ghost(renderer) == nullptr);
        CHECK_FALSE(renderer.has_ghost_output());
    }

    SECTION("a resize while a build is finishing rebuilds at the new size") {
        GCodeLayerRenderer renderer;
        renderer.set_gcode(&gcode);
        renderer.pump_offscreen_build(kPx, kPx);
        GCodeLayerRendererTestAccess::join_ghost_build(renderer);
        REQUIRE(renderer.is_ghost_build_complete()); // built for kPx, not yet published

        // The finished build is for the old size and is thrown away. A new one
        // must be under way, or nothing asks for the frames that would start it.
        renderer.pump_offscreen_build(kPx + 40, kPx);
        CHECK(GCodeLayerRendererTestAccess::published_ghost(renderer) == nullptr);
        CHECK((renderer.is_ghost_build_running() || renderer.is_ghost_build_complete()));

        GCodeLayerRendererTestAccess::join_ghost_build(renderer);
        renderer.pump_offscreen_build(kPx + 40, kPx);
        const lv_draw_buf_t* view = GCodeLayerRendererTestAccess::published_ghost(renderer);
        REQUIRE(view != nullptr);
        CHECK(view->header.w == static_cast<uint32_t>(kPx + 40));
        CHECK(view->header.h == static_cast<uint32_t>(kPx));
    }

    SECTION("the renderer ends with a published ghost and one still building") {
        auto published = std::make_unique<GCodeLayerRenderer>();
        published->set_gcode(&gcode);
        publish(*published);
        REQUIRE(published->has_ghost_output());
        CHECK(GCodeLayerRendererTestAccess::published_ghost(*published) != nullptr);
        published.reset();

        auto building = std::make_unique<GCodeLayerRenderer>();
        building->set_gcode(&gcode);
        building->pump_offscreen_build(kPx, kPx);
        CHECK(GCodeLayerRendererTestAccess::published_ghost(*building) == nullptr);
        building.reset(); // joins the worker before the buffer goes
    }
}

TEST_CASE("adaptive layers per frame climbs from 1 under budget, shrinks over it, stays in bounds",
          "[layer_renderer][adaptive_lpf]") {
    for (const float cap : {1.3f, 2.0f}) {
        int lpf = 1;
        for (int frame = 0; frame < 10 && lpf < 15; ++frame) {
            const int next = next_adaptive_layers_per_frame(lpf, 8, 16, cap, 15);
            REQUIRE(next > lpf);
            lpf = next;
        }
    }
    CHECK(next_adaptive_layers_per_frame(20, 160, 16, 2.0f, 100) == 2); // 10x over: scaled
    CHECK(next_adaptive_layers_per_frame(20, 20, 16, 2.0f, 100) == 15); // slightly over: 75%
    CHECK(next_adaptive_layers_per_frame(1, 500, 16, 2.0f, 100) == 1);
    CHECK(next_adaptive_layers_per_frame(15, 1, 16, 1.3f, 15) == 15);
    CHECK(next_adaptive_layers_per_frame(7, 16, 16, 2.0f, 100) == 7); // on budget
    CHECK(next_adaptive_layers_per_frame(7, 0, 16, 2.0f, 100) == 7);  // no sample yet
}

TEST_CASE_METHOD(LVGLTestFixture, "a new layer changes no pixel outside the area it reports",
                 "[layer_renderer][gcode]") {
    ParsedGCodeFile gcode;
    for (int i = 0; i < 5; ++i) {
        Layer layer;
        layer.z_height = 8.0f * static_cast<float>(i + 1);
        const float lo = 10.0f + 4.0f * static_cast<float>(i);
        const float hi = 90.0f - 4.0f * static_cast<float>(i);
        const glm::vec2 corners[] = {{lo, lo}, {hi, lo}, {hi, hi}, {lo, hi}, {lo, lo}};
        for (int c = 0; c < 4; ++c) {
            ToolpathSegment seg;
            seg.start = glm::vec3(corners[c], layer.z_height);
            seg.end = glm::vec3(corners[c + 1], layer.z_height);
            seg.is_extrusion = true;
            layer.bounding_box.expand(seg.start);
            layer.bounding_box.expand(seg.end);
            layer.segments.push_back(seg);
        }
        gcode.global_bounding_box.expand(layer.bounding_box.min);
        gcode.global_bounding_box.expand(layer.bounding_box.max);
        gcode.layers.push_back(std::move(layer));
    }

    constexpr int kSize = 200;
    GCodeLayerRenderer renderer;
    renderer.set_gcode(&gcode);
    renderer.set_canvas_size(kSize, kSize);
    renderer.set_ghost_mode(false);
    const auto pixels = [&] {
        std::vector<uint32_t> px;
        for (int i = 0; i < kSize * kSize; ++i) {
            px.push_back(GCodeLayerRendererTestAccess::cache_pixel(renderer, i % kSize, i / kSize));
        }
        return px;
    };

    REQUIRE_FALSE(renderer.advance_to_layer(0)); // nothing drawn yet: repaint everything
    for (int i = 0; i < 20; ++i) {
        renderer.advance_cache();
    }
    REQUIRE_FALSE(renderer.needs_more_frames());

    for (int layer = 1; layer < 5; ++layer) {
        const auto before = pixels();
        const auto area = renderer.advance_to_layer(layer);
        REQUIRE(area);
        const auto after = pixels();
        int inside = 0;
        int outside = 0;
        for (int i = 0; i < kSize * kSize; ++i) {
            const int x = i % kSize;
            const int y = i / kSize;
            const bool in = x >= area->x1 && x <= area->x2 && y >= area->y1 && y <= area->y2;
            (in ? inside : outside) += before[i] != after[i];
        }
        CHECK(inside > 0);
        CHECK(outside == 0);
        CHECK(lv_area_get_height(&*area) < kSize * 3 / 4);
    }
    CHECK_FALSE(renderer.advance_to_layer(1)); // backwards starts over
}
