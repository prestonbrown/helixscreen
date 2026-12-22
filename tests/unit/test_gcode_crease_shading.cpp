// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_layer_renderer_test_access.h"
#include "../test_helpers/streaming_test_sources.h"
#include "gcode_crease_shading.h"
#include "gcode_data_source.h"
#include "gcode_layer_renderer.h"
#include "gcode_streaming_controller.h"
#include "gcode_viewer_watchdog.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
using namespace helix::gcode::crease;
using namespace helix::gcode::test;
using Catch::Approx;

namespace {

constexpr float kDz = 0.2f;
constexpr float kDeg = 3.14159265f / 180.0f;

Neighbour found(glm::vec2 offset, float dz = kDz) {
    Neighbour n;
    n.kind = Neighbour::Kind::Found;
    n.offset = offset;
    n.dz = dz;
    return n;
}

Neighbour missing() {
    Neighbour n;
    n.kind = Neighbour::Kind::Missing;
    n.dz = kDz;
    return n;
}

ToolpathSegment wall(glm::vec2 a, glm::vec2 b, float z, FeatureType type = FeatureType::OuterWall) {
    ToolpathSegment s;
    s.start = {a.x, a.y, z};
    s.end = {b.x, b.y, z};
    s.is_extrusion = true;
    s.feature_type = type;
    return s;
}

/// Outer wall of an axis-aligned square, x/y in [lo, hi].
std::vector<ToolpathSegment> square(float lo, float hi, float z,
                                    FeatureType type = FeatureType::OuterWall) {
    return {wall({lo, lo}, {hi, lo}, z, type), wall({hi, lo}, {hi, hi}, z, type),
            wall({hi, hi}, {lo, hi}, z, type), wall({lo, hi}, {lo, lo}, z, type)};
}

} // namespace

TEST_CASE("crease: the neighbors above and below decide how dark a wall is", "[gcode][crease]") {
    const Neighbour none; // no layer there at all
    Neighbour unknown;
    unknown.kind = Neighbour::Kind::Unknown;
    const float right = 90.0f * kDeg;
    struct Row {
        const char* name;
        Neighbour below, above;
        float bend_lo, bend_hi, bright_lo, bright_hi;
    };
    const float any = 4.0f;
    const Row rows[] = {
        {"vertical wall", found({0, 0}), found({0, 0}), 0, 1e-4f, 1, 1},
        {"even slope", found({-0.15f, 0}), found({0.15f, 0}), 0, 1e-3f, 1, 1},
        {"wall stops", found({0, 0}), missing(), right - 1e-3f, right + 1e-3f, kCreaseFloor,
         kCreaseFloor},
        {"top layer of the file", found({0, 0}), none, right - 1e-3f, right + 1e-3f, 0, 1},
        {"step in near the search radius", found({0, 0}), found({-0.9f, 0}), 75 * kDeg, any, 0,
         0.62f},
        {"ledge past the radius", missing(), found({0, 0}), right - 1e-3f, right + 1e-3f,
         kCreaseFloor, kCreaseFloor},
        {"ledge of 0.6mm", found({-0.6f, 0}), found({0, 0}), 60 * kDeg, any, 0, 0.8f},
        {"one-layer fin", found({-0.8f, 0}), found({-0.8f, 0}), 140 * kDeg, any, kCreaseFloor,
         kCreaseFloor},
        // A shallow roof steps past the radius on both sides and must not stripe.
        {"terrace", missing(), missing(), 0, 0, 1, 1},
        {"terrace, open top", missing(), none, 0, 0, 1, 1},
        {"slope of about a radius", found({0.95f, 0}), missing(), 0, kBendStartRad, 1, 1},
        {"first layer on the bed", none, found({0, 0}), 0, 0, 1, 1},
        {"first layer, wall stops", none, missing(), 0, 0, 1, 1},
        // Unreadable is no evidence, not an edge.
        {"unknown above", found({0, 0}), unknown, 0, 0, 1, 1},
        {"unknown below", unknown, found({0, 0}), 0, 0, 1, 1},
        {"unknown and missing", unknown, missing(), 0, 0, 1, 1},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const float bend = profile_bend(r.below, r.above);
        CHECK(bend >= r.bend_lo);
        CHECK(bend <= r.bend_hi);
        CHECK(crease_brightness(bend) >= r.bright_lo - 1e-4f);
        CHECK(crease_brightness(bend) <= r.bright_hi + 1e-4f);
    }

    // The steeper the found side, the sharper the edge.
    CHECK(profile_bend(found({0.3f, 0}), missing()) > profile_bend(found({0.6f, 0}), missing()));
    CHECK(profile_bend(missing(), found({0, 0})) > profile_bend(missing(), found({0.3f, 0})));

    CHECK(crease_brightness(kBendStartRad) == Approx(1.0f));
    CHECK(crease_brightness(kBendFullRad) == Approx(kCreaseFloor));
    CHECK(crease_brightness((kBendStartRad + kBendFullRad) * 0.5f) ==
          Approx((1.0f + kCreaseFloor) * 0.5f).margin(1e-3));
    float prev = 1.0f;
    for (float b = 0.0f; b <= 1.8f; b += 0.05f) {
        const float v = crease_brightness(b);
        REQUIRE(v <= prev + 1e-6f);
        prev = v;
    }
}

TEST_CASE("crease: WallGrid finds the nearest wall point within the radius", "[gcode][crease]") {
    WallGrid grid;
    glm::vec2 hit;
    REQUIRE(grid.empty());
    REQUIRE_FALSE(grid.nearest({0, 0}, hit));

    grid.build(square(10.0f, 30.0f, 0.4f));
    REQUIRE(grid.piece_count() == 80); // four 20mm edges in 1mm pieces
    struct Row {
        glm::vec2 point;
        std::optional<glm::vec2> wall_point;
    };
    const Row rows[] = {
        {{20.0f, 10.3f}, glm::vec2{20.0f, 10.0f}}, // mid-edge: indexed along the length
        {{29.6f, 29.9f}, glm::vec2{29.6f, 30.0f}}, // the closer wall wins near a corner
        {{20.0f, 20.0f}, std::nullopt},
        {{20.0f, 8.8f}, std::nullopt},
    };
    for (const auto& r : rows) {
        CAPTURE(r.point.x, r.point.y);
        REQUIRE(grid.nearest(r.point, hit) == r.wall_point.has_value());
        if (r.wall_point) {
            CHECK(hit.x == Approx(r.wall_point->x));
            CHECK(hit.y == Approx(r.wall_point->y));
        }
    }

    // A hint follows along the wall, lets go after a jump and is ignored off the end.
    uint32_t hint = UINT32_MAX;
    for (float x = 10.5f; x < 30.0f; x += 0.7f) {
        const glm::vec2 q(x, 10.02f);
        REQUIRE(grid.nearest(q, hit, &hint, snap_distance_mm(kDz)));
        REQUIRE(glm::length(hit - q) < snap_distance_mm(kDz));
    }
    REQUIRE(grid.nearest({20.0f, 29.5f}, hit, &hint, snap_distance_mm(kDz)));
    CHECK(hit.y == Approx(30.0f));
    hint = 1000000;
    REQUIRE(grid.nearest({20.0f, 10.3f}, hit, &hint));
    CHECK(hit.y == Approx(10.0f));

    // Rebuilt in place for the next layer, at negative coordinates too.
    grid.build(square(-30.0f, -10.0f, 0.2f));
    CHECK_FALSE(grid.nearest({20.0f, 10.0f}, hit));
    REQUIRE(grid.nearest({-20.0f, -9.5f}, hit));
    CHECK(hit.y == Approx(-10.0f));
    CHECK(grid.piece_count() == 80);
    CHECK(grid.memory_bytes() > 0);
    grid.release();
    CHECK(grid.empty());
    CHECK(grid.memory_bytes() == 0);
    CHECK_FALSE(grid.nearest({-20.0f, -9.5f}, hit));

    // Only walls are indexed.
    auto not_walls = square(10.0f, 30.0f, 0.2f, FeatureType::InnerWall);
    not_walls.push_back(wall({10, 20}, {30, 20}, 0.2f, FeatureType::TopSurface));
    grid.build(not_walls);
    CHECK(grid.empty());
    CHECK_FALSE(grid.nearest({20.0f, 10.0f}, hit));

    // Separate walls are not merged into a chord across the gap.
    grid.build({wall({0.0f, 0.0f}, {0.3f, 0.0f}, 0.2f), wall({5.0f, 0.0f}, {5.3f, 0.0f}, 0.2f)});
    CHECK(grid.piece_count() == 2);
    CHECK_FALSE(grid.nearest({2.5f, 0.0f}, hit));
}

TEST_CASE("crease: find_neighbour classifies each side", "[gcode][crease]") {
    WallGrid grid;
    grid.build(square(10.0f, 30.0f, 0.4f));
    const WallGrid empty_layer;
    using K = Neighbour::Kind;
    struct Row {
        const WallGrid* grid;
        glm::vec2 point;
        K kind;
        float offset_y;
    };
    const Row rows[] = {
        {nullptr, {20.0f, 10.0f}, K::NoLayer, 0},
        {&grid, {20.0f, 5.0f}, K::Missing, 0},
        {&grid, {20.0f, 9.5f}, K::Found, 0.5f},
        {&grid, {20.0f, 10.07f}, K::Found, 0}, // slicer jitter is no step
        {&empty_layer, {20.0f, 10.0f}, K::Missing, 0},
    };
    for (const auto& r : rows) {
        CAPTURE(r.point.y);
        const Neighbour n = find_neighbour(r.grid, r.point, 0.2f);
        REQUIRE(n.kind == r.kind);
        if (r.kind == K::Found) {
            CHECK(n.offset.x == Approx(0.0f).margin(1e-5));
            CHECK(n.offset.y == Approx(r.offset_y));
            CHECK(n.dz == Approx(0.2f));
        }
    }
}

// Wiring: the solid cache build applies the crease to wall colours.

namespace {

constexpr int kCanvasPx = 240;
constexpr float kLayerMm = 1.0f; // tall layers so each one owns a few pixel rows

/// Layers 0-9 a 20mm box, layers 10-19 a 30mm box around it: layer 10 is an
/// overhang ledge and layer 9 is the rim the wall steps out from.
ParsedGCodeFile make_stepped_tower(FeatureType type) {
    ParsedGCodeFile gcode;
    for (int i = 0; i < 20; ++i) {
        Layer layer;
        layer.z_height = kLayerMm * static_cast<float>(i + 1);
        layer.segments = i < 10 ? square(20.0f, 40.0f, layer.z_height, type)
                                : square(15.0f, 45.0f, layer.z_height, type);
        gcode.layers.push_back(std::move(layer));
    }
    return gcode;
}

uint32_t luma(uint32_t argb) {
    return ((argb >> 16) & 0xFF) + ((argb >> 8) & 0xFF) + (argb & 0xFF);
}

struct WallProbe {
    int visible = 0; ///< wall midpoints that landed on painted pixels
    int darker = 0;  ///< ...that the crease made darker
    int lighter = 0; ///< ...that the crease made lighter
};

/// Render layers 0..top with crease shading off and on, and compare the pixel
/// under each of `mids` (points on layer `top`'s walls, which nothing later
/// paints over). `attach` points a renderer at its data.
template <typename Attach>
WallProbe probe_walls(Attach&& attach, int top, const std::vector<glm::vec3>& mids) {
    std::vector<uint32_t> px[2];
    for (int on = 0; on < 2; ++on) {
        GCodeLayerRenderer r;
        attach(r);
        r.set_ghost_mode(false);
        r.set_crease_shading(on == 1);
        r.set_canvas_size(kCanvasPx, kCanvasPx);
        r.auto_fit();
        GCodeLayerRendererTestAccess::pin_layers_per_frame(r, 100);
        // A layer may wait one frame for a streamed neighbour; a few batches
        // always reach the top.
        int done = -1;
        for (int i = 0; i < 8 && done < top; ++i) {
            done = GCodeLayerRendererTestAccess::render_solid_batch(r, done + 1, top, kCanvasPx,
                                                                    kCanvasPx);
        }
        REQUIRE(done == top);
        for (const auto& m : mids) {
            const glm::ivec2 sp = r.project_to_screen(m.x, m.y, m.z);
            px[on].push_back(GCodeLayerRendererTestAccess::cache_pixel(r, sp.x, sp.y));
        }
    }

    WallProbe p;
    for (size_t k = 0; k < mids.size(); ++k) {
        if ((px[0][k] >> 24) == 0) {
            continue;
        }
        ++p.visible;
        if (luma(px[1][k]) < luma(px[0][k])) {
            ++p.darker;
        } else if (luma(px[1][k]) > luma(px[0][k])) {
            ++p.lighter;
        }
    }
    return p;
}

/// Midpoints of the four edges of the square [lo, hi] at height z.
std::vector<glm::vec3> square_mids(float lo, float hi, float z) {
    const float mid = (lo + hi) * 0.5f;
    return {{mid, lo, z}, {hi, mid, z}, {mid, hi, z}, {lo, mid, z}};
}

WallProbe probe_layer(const ParsedGCodeFile& gcode, int top) {
    const float lo = top < 10 ? 20.0f : 15.0f;
    const float hi = top < 10 ? 40.0f : 45.0f;
    return probe_walls([&](GCodeLayerRenderer& r) { r.set_gcode(&gcode); }, top,
                       square_mids(lo, hi, gcode.layers[top].z_height));
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "crease: the cache build darkens creased walls only",
                 "[gcode][crease][layer_renderer]") {
    const auto gcode = make_stepped_tower(FeatureType::OuterWall);

    SECTION("a flat stretch of wall is untouched") {
        const WallProbe p = probe_layer(gcode, 5);
        REQUIRE(p.visible >= 2);
        REQUIRE(p.darker == 0);
        REQUIRE(p.lighter == 0);
    }
    SECTION("the overhang ledge darkens") {
        const WallProbe p = probe_layer(gcode, 10);
        REQUIRE(p.visible >= 2);
        REQUIRE(p.darker == p.visible);
    }
    SECTION("the rim the wall steps out from darkens") {
        const WallProbe p = probe_layer(gcode, 9);
        REQUIRE(p.visible >= 2);
        REQUIRE(p.darker == p.visible);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "crease: wall indexes live only while the cache builds",
                 "[gcode][crease][layer_renderer]") {
    const auto gcode = make_stepped_tower(FeatureType::OuterWall);
    GCodeLayerRenderer r;
    r.set_gcode(&gcode);
    r.set_ghost_mode(false);
    r.set_canvas_size(kCanvasPx, kCanvasPx);
    r.auto_fit();

    // A partial batch leaves the neighbours of its last layer indexed, and the
    // memory report counts them.
    GCodeLayerRendererTestAccess::pin_layers_per_frame(r, 100);
    GCodeLayerRendererTestAccess::freeze_batch_clock(r);
    REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(r, 0, 5, kCanvasPx, kCanvasPx) == 5);
    REQUIRE(r.memory_report().bytes_for("crease_grids") > 0);

    // Once render() sees the cache complete, they are given back.
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    static uint8_t buf[static_cast<size_t>(kCanvasPx) * kCanvasPx * 4];
    lv_canvas_set_buffer(canvas, buf, kCanvasPx, kCanvasPx, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_update_layout(canvas);
    r.set_current_layer(19);
    auto frame = [&]() {
        lv_layer_t layer;
        lv_area_t clip = {0, 0, kCanvasPx - 1, kCanvasPx - 1};
        lv_canvas_init_layer(canvas, &layer);
        r.render(&layer, &clip);
        lv_canvas_finish_layer(canvas, &layer);
    };
    for (int i = 0; i < 3; ++i) {
        frame();
    }
    int guard = 0;
    while (r.needs_more_frames() && guard++ < 500) {
        frame();
    }
    REQUIRE(guard < 500);
    REQUIRE(r.get_cached_up_to_layer() == 19);
    frame();
    REQUIRE(r.memory_report().bytes_for("crease_grids") == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "crease: a neighbour that fails to stream in darkens nothing",
                 "[gcode][crease][layer_renderer][streaming]") {
    std::vector<size_t> starts;
    TempGCode file(make_tower_text(10, starts));
    GCodeStreamingController controller;
    REQUIRE(controller.open_source(std::make_unique<FailingSource>(file.path(), starts[6], -1)));
    REQUIRE(controller.get_layer_count() == 10);
    // The layer drawn on top reads; the one above it comes back empty, which
    // is how the controller reports a failed read.
    const auto five = controller.get_layer_segments(5);
    REQUIRE(five);
    REQUIRE_FALSE(five->empty());
    const auto six = controller.get_layer_segments(6);
    REQUIRE((!six || six->empty()));
    REQUIRE(controller.get_layer_line_count(6) > 0);

    const WallProbe p =
        probe_walls([&](GCodeLayerRenderer& r) { r.set_streaming_controller(&controller); }, 5,
                    square_mids(20.0f, 40.0f, controller.get_layer_z(5)));
    REQUIRE(p.visible >= 2);
    REQUIRE(p.darker == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "crease: a sequential print's next object is not a ledge",
                 "[gcode][crease][layer_renderer]") {
    // Object A prints whole (layers 0-9, z 1-10), then object B starts back
    // at the bed (layers 10-14, z 1-5), right after A's top in file order.
    ParsedGCodeFile gcode;
    for (int i = 0; i < 15; ++i) {
        Layer layer;
        const bool b = i >= 10;
        layer.z_height = kLayerMm * static_cast<float>((b ? i - 10 : i) + 1);
        layer.segments =
            b ? square(60.0f, 80.0f, layer.z_height) : square(20.0f, 40.0f, layer.z_height);
        gcode.layers.push_back(std::move(layer));
    }
    const WallProbe p = probe_walls([&](GCodeLayerRenderer& r) { r.set_gcode(&gcode); }, 11,
                                    square_mids(60.0f, 80.0f, gcode.layers[11].z_height));
    REQUIRE(p.visible >= 2);
    REQUIRE(p.darker == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "crease: objects at different layer heights do not crease",
                 "[gcode][crease][layer_renderer]") {
    // A at 1mm layers, B at 1.5mm: z order 1.0 A, 1.5 B, 2.0 A, 3.0 A+B, ...
    // The layer under A's z=2.0 holds only B.
    struct L {
        float z;
        bool a, b;
    };
    const L plan[] = {{1.0f, true, false}, {1.5f, false, true}, {2.0f, true, false},
                      {3.0f, true, true},  {4.0f, true, false}, {4.5f, false, true},
                      {5.0f, true, false}};
    ParsedGCodeFile gcode;
    for (const auto& l : plan) {
        Layer layer;
        layer.z_height = l.z;
        if (l.a) {
            layer.segments = square(20.0f, 40.0f, l.z);
        }
        if (l.b) {
            const auto bs = square(60.0f, 80.0f, l.z);
            layer.segments.insert(layer.segments.end(), bs.begin(), bs.end());
        }
        gcode.layers.push_back(std::move(layer));
    }
    const WallProbe p = probe_walls([&](GCodeLayerRenderer& r) { r.set_gcode(&gcode); }, 2,
                                    square_mids(20.0f, 40.0f, 2.0f));
    REQUIRE(p.visible >= 2);
    REQUIRE(p.darker == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "crease: an evenly flaring spiral vase does not crease",
                 "[gcode][crease][layer_renderer]") {
    // Each layer is one climbing revolution: segment Z rises through the
    // layer's height, and the square grows 0.5mm per layer (a constant slope).
    ParsedGCodeFile gcode;
    std::vector<glm::vec3> top_mids;
    constexpr int kTop = 5;
    for (int i = 0; i < 10; ++i) {
        Layer layer;
        layer.z_height = kLayerMm * static_cast<float>(i + 1);
        const float lo = 20.0f - 0.5f * static_cast<float>(i);
        const float hi = 40.0f + 0.5f * static_cast<float>(i);
        const glm::vec2 c[4] = {{lo, lo}, {hi, lo}, {hi, hi}, {lo, hi}};
        for (int k = 0; k < 4; ++k) {
            const float z0 = layer.z_height + kLayerMm * static_cast<float>(k) / 4.0f;
            const float z1 = layer.z_height + kLayerMm * static_cast<float>(k + 1) / 4.0f;
            ToolpathSegment s = wall(c[k], c[(k + 1) % 4], 0.0f);
            s.start.z = z0;
            s.end.z = z1;
            layer.segments.push_back(s);
            if (i == kTop) {
                const glm::vec2 m = (c[k] + c[(k + 1) % 4]) * 0.5f;
                top_mids.emplace_back(m.x, m.y, (z0 + z1) * 0.5f);
            }
        }
        gcode.layers.push_back(std::move(layer));
    }
    const WallProbe p =
        probe_walls([&](GCodeLayerRenderer& r) { r.set_gcode(&gcode); }, kTop, top_mids);
    REQUIRE(p.visible >= 2);
    REQUIRE(p.darker == 0);
}

namespace {

/// An outer wall wound as a spiral of 1.5mm segments out to 25mm, its radius
/// scaled by `scale`: one layer with far more segments than one clock check
/// covers, each long enough on screen to take its own crease sample.
std::vector<ToolpathSegment> spiral(float scale, float z) {
    constexpr float kPitchMm = 2.5f;
    constexpr float kStepMm = 1.5f;
    std::vector<ToolpathSegment> out;
    auto at = [&](float theta) {
        const float r = scale * (3.0f + kPitchMm * theta / 6.2831853f);
        return glm::vec2(30.0f + r * std::cos(theta), 30.0f + r * std::sin(theta));
    };
    float theta = 0.0f;
    while (3.0f + kPitchMm * theta / 6.2831853f < 25.0f) {
        const float r = 3.0f + kPitchMm * theta / 6.2831853f;
        const float next = theta + kStepMm / r;
        out.push_back(wall(at(theta), at(next), z));
        theta = next;
    }
    return out;
}

/// Six dense layers, every other one wound 4% wider, so the step to each
/// neighbour grows along the wall and the crease shade changes all along it:
/// a cut that lost the walk's place would show.
ParsedGCodeFile make_dense_tower() {
    ParsedGCodeFile gcode;
    for (int i = 0; i < 6; ++i) {
        Layer layer;
        layer.z_height = kLayerMm * static_cast<float>(i + 1);
        layer.segments = spiral(i < 3 ? 1.0f : 1.06f, layer.z_height);
        for (const auto& seg : layer.segments) {
            gcode.global_bounding_box.expand(seg.start);
            gcode.global_bounding_box.expand(seg.end);
        }
        gcode.layers.push_back(std::move(layer));
    }
    return gcode;
}

/// `layers` layers, each one straight wall of 3000 pieces of 0.01mm: a layer
/// several batches long.
ParsedGCodeFile make_piece_runs(int layers) {
    ParsedGCodeFile gcode;
    for (int i = 0; i < layers; ++i) {
        Layer layer;
        layer.z_height = kLayerMm * static_cast<float>(i + 1);
        for (int k = 0; k < 3000; ++k) {
            const float x = 10.0f + 0.01f * static_cast<float>(k);
            layer.segments.push_back(wall({x, 20.0f}, {x + 0.01f, 20.0f}, layer.z_height));
        }
        for (const auto& seg : layer.segments) {
            gcode.global_bounding_box.expand(seg.start);
            gcode.global_bounding_box.expand(seg.end);
        }
        gcode.layers.push_back(std::move(layer));
    }
    return gcode;
}

/// Drive advance_cache() the way the preview timer does until the build is
/// done; returns how many calls drew into the cache.
int build_to(GCodeLayerRenderer& r, int layer) {
    r.set_current_layer(layer);
    int calls = 0;
    for (int i = 0; i < 400 && r.needs_more_frames(); ++i) {
        const int before = r.get_cached_up_to_layer();
        const int partial_before = GCodeLayerRendererTestAccess::partial_layer(r);
        r.advance_cache();
        if (r.get_cached_up_to_layer() != before ||
            GCodeLayerRendererTestAccess::partial_layer(r) != partial_before) {
            ++calls;
        }
    }
    return calls;
}

void attach_dense(GCodeLayerRenderer& r, const ParsedGCodeFile& gcode) {
    r.set_gcode(&gcode);
    r.set_ghost_mode(false);
    r.set_canvas_size(kCanvasPx, kCanvasPx);
    r.auto_fit();
    GCodeLayerRendererTestAccess::pin_layers_per_frame(r, 100);
}

/// Count of pixels that differ between two finished caches.
int differing_pixels(const GCodeLayerRenderer& a, const GCodeLayerRenderer& b,
                     int size = kCanvasPx) {
    int diff = 0;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            if (GCodeLayerRendererTestAccess::cache_pixel(a, x, y) !=
                GCodeLayerRendererTestAccess::cache_pixel(b, x, y)) {
                ++diff;
            }
        }
    }
    return diff;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a layer denser than the batch budget is drawn across frames to the same pixels",
                 "[gcode][layer_renderer][budget]") {
    const auto gcode = make_dense_tower();
    REQUIRE(gcode.layers[0].segments.size() >
            3 * GCodeLayerRendererTestAccess::segments_per_clock_check());

    GCodeLayerRenderer whole;
    attach_dense(whole, gcode);
    GCodeLayerRendererTestAccess::freeze_batch_clock(whole);
    build_to(whole, 5);
    REQUIRE(whole.get_cached_up_to_layer() == 5);

    // Every clock read moves 3ms against the 8ms box, so a batch stops a few
    // clock checks into whichever layer it is drawing.
    GCodeLayerRenderer cut;
    attach_dense(cut, gcode);
    GCodeLayerRendererTestAccess::step_batch_clock<3>(cut);
    const int calls = build_to(cut, 5);
    REQUIRE(cut.get_cached_up_to_layer() == 5);
    CHECK(GCodeLayerRendererTestAccess::partial_layer(cut) == -1);
    CHECK(calls > 6); // more batches than layers: some layer was split
    CHECK(differing_pixels(whole, cut) == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the viewer watchdog sees a layer drawn across batches as progress",
                 "[gcode][layer_renderer][budget][watchdog]") {
    // One layer of 3000 pieces takes several batches, so the cached layer
    // count stands still between them while the build is healthy.
    const auto gcode = make_piece_runs(2);
    GCodeLayerRenderer r;
    attach_dense(r, gcode);
    GCodeLayerRendererTestAccess::step_batch_clock<3>(r);
    r.set_current_layer(1);
    // Past the warm-up frames, which draw nothing by design.
    for (int i = 0; i < 10 && r.get_partial_layer_segments() == 0; ++i) {
        r.advance_cache();
    }
    REQUIRE(r.get_partial_layer_segments() > 0);

    using helix::gcode_viewer::WatchdogObservation;
    int prev_cached = -2;
    int streak = 0;
    size_t prev_partial = 0;
    int still_batches = 0;
    int kicks = 0;
    for (int i = 0; i < 100 && r.needs_more_frames(); ++i) {
        r.advance_cache();
        const int cached = r.get_cached_up_to_layer();
        const size_t partial = r.get_partial_layer_segments();
        if (cached == prev_cached && cached < 1) {
            ++still_batches;
        }
        const WatchdogObservation obs{cached, 1,    prev_cached, 1,
                                      streak, true, partial,     prev_partial};
        const auto d = helix::gcode_viewer::watchdog_evaluate(obs, 30);
        kicks += d.kick ? 1 : 0;
        streak = d.stall_streak;
        prev_cached = cached;
        prev_partial = partial;
    }
    REQUIRE(r.get_cached_up_to_layer() == 1);
    REQUIRE(still_batches >= 2);
    CHECK(kicks == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "a cache reset forgets the part-drawn layer",
                 "[gcode][layer_renderer][budget]") {
    // Layer 0 is cut, then the cache is reset under it. The next batch must
    // draw layer 0 whole, not resume at the cut over a cleared canvas.
    const auto gcode = make_dense_tower();
    const lv_color_t kRed = lv_color_hex(0xFF0000);

    GCodeLayerRenderer cut;
    attach_dense(cut, gcode);
    GCodeLayerRendererTestAccess::step_batch_clock<3>(cut);
    REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(cut, 0, 0, kCanvasPx, kCanvasPx) ==
            -1);
    REQUIRE(GCodeLayerRendererTestAccess::partial_layer(cut) == 0);
    GCodeLayerRendererTestAccess::freeze_batch_clock(cut);

    GCodeLayerRenderer whole;
    attach_dense(whole, gcode);
    GCodeLayerRendererTestAccess::freeze_batch_clock(whole);

    SECTION("an invalidate (a new extrusion color)") {
        cut.set_extrusion_color(kRed);
        whole.set_extrusion_color(kRed);
        REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(cut, 0, 0, kCanvasPx, kCanvasPx) ==
                0);
        REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(whole, 0, 0, kCanvasPx,
                                                                 kCanvasPx) == 0);
        CHECK(differing_pixels(whole, cut) == 0);
    }
    SECTION("a new cache buffer (a resized canvas)") {
        constexpr int kSmaller = kCanvasPx - 40;
        REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(cut, 0, 0, kSmaller, kSmaller) ==
                0);
        REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(whole, 0, 0, kSmaller, kSmaller) ==
                0);
        CHECK(differing_pixels(whole, cut, kSmaller) == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a batch that draws only part of a layer reports new pixels",
                 "[gcode][layer_renderer][budget]") {
    const auto gcode = make_piece_runs(1);
    GCodeLayerRenderer r;
    attach_dense(r, gcode);
    GCodeLayerRendererTestAccess::step_batch_clock<3>(r);
    REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(r, 0, 0, kCanvasPx, kCanvasPx) == -1);
    const size_t first_cut = r.get_partial_layer_segments();
    const uint32_t before = r.frame_version();
    REQUIRE(GCodeLayerRendererTestAccess::render_solid_batch(r, 0, 0, kCanvasPx, kCanvasPx) == -1);
    REQUIRE(r.get_partial_layer_segments() > first_cut);
    CHECK(r.frame_version() != before);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "scrubbing back to the last whole layer drops the part-drawn one above it",
                 "[gcode][layer_renderer][budget]") {
    const auto gcode = make_dense_tower();

    GCodeLayerRenderer cut;
    attach_dense(cut, gcode);
    GCodeLayerRendererTestAccess::step_batch_clock<3>(cut);
    cut.set_current_layer(5);
    for (int i = 0; i < 400 && GCodeLayerRendererTestAccess::partial_layer(cut) < 2; ++i) {
        cut.advance_cache();
    }
    const int whole_layers = cut.get_cached_up_to_layer();
    REQUIRE(GCodeLayerRendererTestAccess::partial_layer(cut) == whole_layers + 1);
    build_to(cut, whole_layers);
    REQUIRE(cut.get_cached_up_to_layer() == whole_layers);

    GCodeLayerRenderer whole;
    attach_dense(whole, gcode);
    GCodeLayerRendererTestAccess::freeze_batch_clock(whole);
    build_to(whole, whole_layers);
    CHECK(differing_pixels(whole, cut) == 0);
}
