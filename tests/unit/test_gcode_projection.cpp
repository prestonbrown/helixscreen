// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_camera.h"
#include "gcode_projection.h"

#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
using Catch::Approx;

TEST_CASE("project: world points land on their pixels", "[projection]") {
    // 100x100 canvas at scale 1. Positive Y and higher Z move up (lower pixel Y).
    struct Row {
        ViewMode view;
        float offset, offset_z, shift;
        glm::vec3 world;
        int x, y;
    };
    const Row rows[] = {
        {ViewMode::TOP_DOWN, 50, 0, 0, {50, 50, 0}, 50, 50},
        {ViewMode::TOP_DOWN, 0, 0, 0, {0, 0, 0}, 50, 50},
        {ViewMode::TOP_DOWN, 0, 0, 0, {0, 10, 0}, 50, 40},
        {ViewMode::TOP_DOWN, 0, 0, 0, {0, 10, 100}, 50, 40}, // Z ignored
        {ViewMode::TOP_DOWN, 0, 0, 0.1f, {0, 0, 0}, 50, 60}, // 10% of 100 px down
        {ViewMode::FRONT, 50, 5, 0, {50, 50, 5}, 50, 50},
    };
    for (const auto& r : rows) {
        CAPTURE(static_cast<int>(r.view), r.world.x, r.world.y, r.world.z, r.shift);
        ProjectionParams params;
        params.view_mode = r.view;
        params.scale = 1.0f;
        params.offset_x = r.offset;
        params.offset_y = r.offset;
        params.offset_z = r.offset_z;
        params.canvas_width = 100;
        params.canvas_height = 100;
        params.content_offset_y_percent = r.shift;

        const auto p = project(params, r.world.x, r.world.y, r.world.z);
        CHECK(p.x == r.x);
        CHECK(p.y == r.y);
    }

    ProjectionParams front;
    front.view_mode = ViewMode::FRONT;
    front.scale = 1.0f;
    front.canvas_width = 100;
    front.canvas_height = 100;
    CHECK(project(front, 0.0f, 0.0f, 10.0f).y < project(front, 0.0f, 0.0f, 0.0f).y);
}

TEST_CASE("compute_auto_fit: centers the box, stays finite and fits the canvas", "[projection]") {
    struct Row {
        const char* what;
        glm::vec3 max; ///< box from the origin
        ViewMode view;
        int width, height;
        float offset_z;
    };
    const Row rows[] = {
        {"square", {100, 100, 0}, ViewMode::TOP_DOWN, 100, 100, 0},
        {"TOP_DOWN ignores height", {100, 100, 50}, ViewMode::TOP_DOWN, 100, 100, 0},
        {"zero size", {0, 0, 0}, ViewMode::TOP_DOWN, 100, 100, 0},
        {"FRONT centers on Z", {100, 100, 200}, ViewMode::FRONT, 100, 100, 100},
    };
    for (const auto& r : rows) {
        INFO(r.what);
        AABB bb;
        bb.expand(glm::vec3(0.0f));
        bb.expand(r.max);
        const auto fit = compute_auto_fit(bb, r.view, r.width, r.height);
        CHECK(std::isfinite(fit.scale));
        CHECK(fit.scale > 0.0f);
        CHECK(fit.offset_x == Approx(r.max.x / 2));
        CHECK(fit.offset_y == Approx(r.max.y / 2));
        CHECK(fit.offset_z == Approx(r.offset_z));
    }

    // The smaller canvas side limits the scale, a taller box needs a smaller one, and
    // padding shrinks it.
    AABB flat, tall;
    flat.expand({0, 0, 0});
    flat.expand({100, 100, 0.2f});
    tall.expand({0, 0, 0});
    tall.expand({100, 100, 200});
    CHECK(compute_auto_fit(flat, ViewMode::TOP_DOWN, 200, 100).scale ==
          Approx(compute_auto_fit(flat, ViewMode::TOP_DOWN, 100, 200).scale));
    CHECK(compute_auto_fit(tall, ViewMode::FRONT, 100, 100).scale <
          compute_auto_fit(flat, ViewMode::FRONT, 100, 100).scale);
    CHECK(compute_auto_fit(flat, ViewMode::TOP_DOWN, 100, 100, 0.1f).scale <
          compute_auto_fit(flat, ViewMode::TOP_DOWN, 100, 100, 0.0f).scale);

    // With nothing covering the canvas, squat and elongated models both just center.
    for (float dz : {10.0f, 200.0f}) {
        AABB bb;
        bb.expand({95, 95, 0});
        bb.expand({105, 105, dz});
        CHECK(
            compute_auto_fit(bb, ViewMode::FRONT, 368, 390, 0.05f, 0.0f).content_offset_y_percent ==
            Approx(0.0f).margin(1e-6));
    }
}

// ELONGATION — who is allowed under the strip

namespace {

/// Bounding box of a rectangular solid, centred on the bed.
AABB solid(float dx, float dy, float dz) {
    AABB bb;
    bb.min = {100.0f - dx * 0.5f, 100.0f - dy * 0.5f, 0.0f};
    bb.max = {100.0f + dx * 0.5f, 100.0f + dy * 0.5f, dz};
    return bb;
}

} // namespace

// THUMBNAIL-PARITY FRAMING — the print-file detail view
//
// The detail view shows the slicer's embedded thumbnail and swaps in the live
// render once it has content. THUMBNAIL_PARITY frames that render the way the
// thumbnail itself is framed — a square of the canvas's short side, lifted
// 12% (the #preview_offset_y token), contain-fit — so the swap is not a jump
// in size or position. The cases below pin that geometry on the real detail
// card (368x390, the same numbers the occlusion cases above use).

namespace {

/// The detail card's canvas, from the same measurement as the occlusion cases.
constexpr int kParityCw = 368;
constexpr int kParityCh = 390;

/// A box whose FRONT projection has the aspect of the measured OrcaSlicer
/// sample: 81.0% of the thumbnail frame tall, 70.3% wide. FRONT extents are
/// range_x = (dx+dy)*kCosH and range_y = dz*kCosE + (dx+dy)*kCosH*kSinE, so
/// the height is solved from the target aspect.
AABB orca_aspect_box() {
    constexpr float target_aspect = 81.0f / 70.3f;
    const float footprint = 50.0f + 50.0f; // dx + dy
    const float dz = (target_aspect * footprint * projection::kCosH -
                      footprint * projection::kCosH * projection::kSinE) /
                     projection::kCosE;
    return solid(50.0f, 50.0f, dz);
}

/// Pixel-space extent of a box rendered with a fit applied — project() over
/// the eight corners, so the cases assert what actually lands on the canvas
/// (scale + offsets + shift together) rather than re-deriving the fit's own
/// arithmetic.
struct PixelBox {
    // mins start at +inf so the first projected corner always replaces them;
    // zero would stick wherever every coordinate is positive.
    float min_x = std::numeric_limits<float>::max();
    float max_x = std::numeric_limits<float>::lowest();
    float min_y = std::numeric_limits<float>::max();
    float max_y = std::numeric_limits<float>::lowest();

    float width() const {
        return max_x - min_x;
    }
    float height() const {
        return max_y - min_y;
    }
    float center_x() const {
        return (min_x + max_x) * 0.5f;
    }
    float center_y() const {
        return (min_y + max_y) * 0.5f;
    }
};

PixelBox projected_box(const AABB& bb, const AutoFitResult& fit, ViewMode view, int cw, int ch) {
    ProjectionParams p;
    p.view_mode = view;
    p.scale = fit.scale;
    p.offset_x = fit.offset_x;
    p.offset_y = fit.offset_y;
    p.offset_z = fit.offset_z;
    p.canvas_width = cw;
    p.canvas_height = ch;
    p.content_offset_y_percent = fit.content_offset_y_percent;

    PixelBox box;
    for (const glm::vec3& corner : bb.corners()) {
        const glm::ivec2 px = project(p, corner.x, corner.y, corner.z);
        box.min_x = std::min(box.min_x, static_cast<float>(px.x));
        box.max_x = std::max(box.max_x, static_cast<float>(px.x));
        box.min_y = std::min(box.min_y, static_cast<float>(px.y));
        box.max_y = std::max(box.max_y, static_cast<float>(px.y));
    }
    return box;
}

} // namespace

// Clip-space projection helpers
//
// One copy of the eight-corner / point-to-segment math shared by
// gcode_gles_renderer.cpp and gcode_layer_renderer.cpp. These cases pin the
// predicate that matters.

namespace {

/// A perspective camera at +Z looking back toward the origin. With this MVP,
/// clip.w is the view-space depth: positive in front, negative behind.
glm::mat4 test_mvp() {
    const glm::mat4 proj = glm::perspective(glm::radians(60.0f), 1.0f, 0.1f, 1000.0f);
    const glm::mat4 view =
        glm::lookAt(glm::vec3(0.0f, 0.0f, 100.0f), glm::vec3(0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    return proj * view;
}

} // namespace

TEST_CASE("project_clip_to_screen and project_aabb_to_screen place what is in front of the camera",
          "[projection][clip]") {
    const auto s = helix::gcode::project_clip_to_screen(test_mvp(), glm::vec3(0.0f), 200, 100);
    REQUIRE(s.has_value());
    CHECK(s->x == Catch::Approx(100.0f));
    CHECK(s->y == Catch::Approx(50.0f));

    helix::gcode::AABB box;
    box.min = glm::vec3(-10.0f, -10.0f, -10.0f);
    box.max = glm::vec3(10.0f, 10.0f, 10.0f);
    const auto sb = helix::gcode::project_aabb_to_screen(test_mvp(), box, 200, 100);
    REQUIRE(sb.valid);
    CHECK(sb.min_x < sb.max_x);
    CHECK(sb.min_y < sb.max_y);
    CHECK(sb.contains(100.0f, 50.0f));
    CHECK_FALSE(sb.contains(sb.max_x + 20.0f, 50.0f));
    CHECK(sb.contains(sb.max_x + 20.0f, 50.0f, /*slack=*/25.0f));

    box.min.z = 400.0f; // the whole box behind the camera
    box.max.z = 600.0f;
    CHECK_FALSE(helix::gcode::project_aabb_to_screen(test_mvp(), box, 200, 100).valid);
}

TEST_CASE("2D and GLES parity framings agree on the model's on-screen height",
          "[gcode][projection][parity]") {
    // The parity rule is hand-derived twice - compute_auto_fit() in scale form
    // and GCodeCamera::fit_to_bounds() in zoom form - so the two can drift
    // apart when someone tunes one. This pins them to each other on the real
    // detail card: whatever the square, fill and lift resolve to, both paths
    // must put the same box on screen.
    const AABB bb = orca_aspect_box();
    auto fit = compute_auto_fit(bb, ViewMode::FRONT, kParityCw, kParityCh, 0.05f, 0.0f,
                                FitFraming::THUMBNAIL_PARITY);
    const PixelBox box = projected_box(bb, fit, ViewMode::FRONT, kParityCw, kParityCh);

    GCodeCamera camera;
    camera.set_viewport_size(kParityCw, kParityCh);
    camera.set_framing(FitFraming::THUMBNAIL_PARITY);
    camera.fit_to_bounds(bb);

    REQUIRE(camera.get_content_height_fraction() * kParityCh == Approx(box.height()).margin(2.0f));
}

TEST_CASE("thumbnail_parity::LIFT matches the #preview_offset_y design token",
          "[gcode][projection][parity]") {
    // The lift must equal what the XML applies to the thumbnail itself
    // (ui_xml/globals.xml), or the render lands displaced from where the
    // thumbnail sat at the swap. The token is hot-reloadable XML with no
    // rebuild, so only a test reading the file catches someone tuning it
    // without the C++ constant.
    std::ifstream in("ui_xml/globals.xml");
    REQUIRE(in.is_open());

    std::string line;
    bool found = false;
    float token = 0.0f;
    while (std::getline(in, line)) {
        const auto name_at = line.find("name=\"preview_offset_y\"");
        if (name_at == std::string::npos) {
            continue;
        }
        const auto value_at = line.find("value=\"", name_at);
        if (value_at == std::string::npos) {
            continue;
        }
        token = std::stof(line.substr(value_at + 7));
        found = true;
        break;
    }
    REQUIRE(found);
    REQUIRE(token == Approx(-100.0f * projection::thumbnail_parity::kLift).margin(0.05f));
}

// DEPTH SHADING: dark filaments

namespace {
/// apply_shading on a grey: every channel is `c`, and stays equal.
uint8_t shade_grey(uint8_t c, float brightness, float rim = 0.0f) {
    uint8_t r = c, g = c, b = c;
    apply_shading(r, g, b, brightness, rim);
    return r;
}
} // namespace

TEST_CASE("apply_shading lifts dark filament, barely moves light and keeps the hue",
          "[projection][depth_shading]") {
    // The FRONT camera looks along world (1, 1): a wall running that way is seen edge-on.
    const float edge_on = outer_wall_rim(1.0f, 1.0f);
    CHECK(edge_on >= 0.4f);
    CHECK(outer_wall_rim(1.0f, -1.0f) < 0.03f); // facing the camera
    CHECK(outer_wall_rim(-3.0f, -3.0f) == Approx(edge_on));
    CHECK(outer_wall_rim(0.0f, 0.0f) == 0.0f);

    // Grays at brightness 1.0, the top front of the model, where the lift is largest.
    struct Row {
        uint8_t gray;
        float rim;
        int lo, hi;
    };
    const Row rows[] = {
        {0, 0.0f, 1, 51}, // lifted so the depth gradient reads, at most 20% gray
        {230, 0.0f, 0, 234},
        {230, edge_on, 0, 250}, // the rim adds at most 3/4 of the 25 levels of headroom
        {255, edge_on, 255, 255},
    };
    for (const auto& row : rows) {
        CAPTURE(row.gray, row.rim);
        const int out = shade_grey(row.gray, 1.0f, row.rim);
        CHECK(out >= row.lo);
        CHECK(out <= row.hi);
    }
    // The rim is what makes a black wall stand out.
    CHECK(shade_grey(0, 1.0f, edge_on) >= shade_grey(0, 1.0f) + 80);

    // Red (#ED1C24) on its darkest face with a full rim: the added light is white, scaled by
    // the 18 levels red has left.
    uint8_t r = 237, g = 28, b = 36;
    apply_shading(r, g, b, depth_shading::kBrightnessFloor, edge_on);
    CHECK(r > g + 60);
    CHECK(b > g);
    CHECK(b - g <= 3);
    CHECK(g <= 28 + 18);

    // Teal (#26DCD9): red is its weakest channel and must not overtake.
    uint8_t tr = 0x26, tg = 0xDC, tb = 0xD9;
    apply_shading(tr, tg, tb, depth_shading::kBrightnessFloor, edge_on);
    CHECK(tg > tr + 50);
    CHECK(tb > tr + 50);
}
