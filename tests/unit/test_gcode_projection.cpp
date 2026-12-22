// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_camera.h"
#include "gcode_projection.h"

#include <cmath>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <string>
#include <utility>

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
        {ViewMode::ISOMETRIC, 50, 0, 0, {50, 50, 0}, 50, 50},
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

// CONTENT OFFSET — framing against a translucent bottom strip

namespace {

/// Where the content lands, in canvas pixels, once the offset is applied.
struct Placed {
    float top;
    float bottom;
};

Placed place(float content_h, int canvas_h, float occlusion) {
    const float off = compute_content_offset_y(content_h, canvas_h, occlusion);
    const float centre = static_cast<float>(canvas_h) * 0.5f + off * static_cast<float>(canvas_h);
    return Placed{centre - content_h * 0.5f, centre + content_h * 0.5f};
}

} // namespace

TEST_CASE("compute_content_offset_y - no occlusion leaves content centred", "[gcode][projection]") {
    // A layout whose metadata strip is a flex sibling BELOW the preview occludes
    // nothing. Any shift there is pure loss: it clips the top and buys no room.
    for (float h : {40.0f, 150.0f, 286.0f, 287.0f}) {
        REQUIRE(compute_content_offset_y(h, 287, 0.0f) == Approx(0.0f).margin(1e-6));
    }
}

TEST_CASE("compute_content_offset_y - squat content clears the strip entirely",
          "[gcode][projection]") {
    // "Square or round": width-limited, so it is short enough to sit wholly in
    // the clear area. It must be fully visible AND centred in that area, not
    // jammed against the top.
    const int canvas_h = 390;
    const float occlusion = 1.0f / 3.0f;
    const float clear_h = static_cast<float>(canvas_h) * (1.0f - occlusion);
    const float content_h = 150.0f; // comfortably shorter than clear_h (260)

    const Placed p = place(content_h, canvas_h, occlusion);

    REQUIRE(p.top > 0.0f);
    REQUIRE(p.bottom <= Approx(clear_h).margin(0.5f));
    // Centred within the clear area: equal gaps above and below.
    REQUIRE(p.top == Approx(clear_h - p.bottom).margin(0.5f));
}

TEST_CASE("compute_content_offset_y - tall content runs under the strip", "[gcode][projection]") {
    // "Long and skinny": height-limited, so it fills the canvas. Top pinned to
    // the top edge, surplus deliberately behind the translucent strip rather
    // than shrinking the model to dodge it.
    const int canvas_h = 390;
    const float occlusion = 1.0f / 3.0f;
    const float clear_h = static_cast<float>(canvas_h) * (1.0f - occlusion);

    const Placed p = place(static_cast<float>(canvas_h), canvas_h, occlusion);

    REQUIRE(p.top == Approx(0.0f).margin(0.5f));
    REQUIRE(p.bottom > clear_h); // genuinely overlapping the strip
    REQUIRE(p.bottom <= Approx(static_cast<float>(canvas_h)).margin(0.5f));
}

TEST_CASE("compute_content_offset_y - degenerate inputs are inert", "[gcode][projection]") {
    REQUIRE(compute_content_offset_y(100.0f, 0, 0.5f) == Approx(0.0f));
    REQUIRE(compute_content_offset_y(100.0f, -10, 0.5f) == Approx(0.0f));
    // Content taller than the canvas cannot have an unclipped top — nothing can
    // place it. What the clamp buys is that it degrades to the tall-content
    // branch instead of running away proportionally to how oversized it is.
    // (auto_fit never produces this; a stale height from a larger canvas can.)
    REQUIRE(compute_content_offset_y(10000.0f, 287, 0.3f) ==
            Approx(compute_content_offset_y(287.0f, 287, 0.3f)));
    // Occlusion outside 0..1 is clamped, not trusted.
    REQUIRE(place(100.0f, 287, 5.0f).top >= -0.5f);
    REQUIRE(compute_content_offset_y(100.0f, 287, -2.0f) ==
            Approx(compute_content_offset_y(100.0f, 287, 0.0f)));
}

TEST_CASE("compute_auto_fit - reports the projected content extent", "[gcode][projection]") {
    // content_height is what feeds the offset rule, so it has to match what the
    // limiting axis actually fills.
    AABB bb;
    bb.min = {0.0f, 0.0f, 0.0f};
    bb.max = {100.0f, 100.0f, 10.0f};

    SECTION("height-limited box fills the canvas height") {
        auto fit = compute_auto_fit(bb, ViewMode::TOP_DOWN, 1000, 200);
        REQUIRE(fit.content_height == Approx(200.0f).margin(0.5f));
        REQUIRE(fit.content_width <= Approx(1000.0f).margin(0.5f));
    }

    SECTION("width-limited box fills the canvas width") {
        auto fit = compute_auto_fit(bb, ViewMode::TOP_DOWN, 200, 1000);
        REQUIRE(fit.content_width == Approx(200.0f).margin(0.5f));
        REQUIRE(fit.content_height <= Approx(1000.0f).margin(0.5f));
    }

    SECTION("empty box reports no extent") {
        auto fit = compute_auto_fit(AABB{}, ViewMode::FRONT, 377, 287);
        REQUIRE(fit.content_height == Approx(0.0f));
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

/// Bottom of the content relative to the top of the occluding strip.
/// <= 0 means the model sits entirely clear of it.
float overlap_into_strip(const AABB& bb, int cw, int ch, float occlusion) {
    auto fit = compute_auto_fit(bb, ViewMode::FRONT, cw, ch, 0.05f, occlusion);
    const float centre =
        static_cast<float>(ch) * 0.5f + fit.content_offset_y_percent * static_cast<float>(ch);
    const float bottom = centre + fit.content_height * 0.5f;
    return bottom - static_cast<float>(ch) * (1.0f - occlusion);
}

} // namespace

TEST_CASE("compute_auto_fit - squat models are framed clear of the strip", "[gcode][projection]") {
    // None of these is tall and thin, so each must be fully visible above the metadata.
    const int cw = 368, ch = 390;
    const float occ = 119.0f / 390.0f; // measured on the real detail card

    for (auto [name, bb] : {std::pair{"10mm cube", solid(10, 10, 10)},
                            std::pair{"50 dia x 50 cylinder", solid(50, 50, 50)},
                            std::pair{"100x100x10 plate", solid(100, 100, 10)}}) {
        INFO(name);
        auto fit = compute_auto_fit(bb, ViewMode::FRONT, cw, ch, 0.05f, occ);
        REQUIRE_FALSE(fit.elongated);
        REQUIRE(overlap_into_strip(bb, cw, ch, occ) <= Approx(0.0f).margin(0.5f));
    }
}

TEST_CASE("compute_auto_fit - a tower keeps its size and runs under the strip",
          "[gcode][projection]") {
    const int cw = 368, ch = 390;
    const float occ = 119.0f / 390.0f;
    const AABB tower = solid(10, 10, 50);

    auto fit = compute_auto_fit(tower, ViewMode::FRONT, cw, ch, 0.05f, occ);
    REQUIRE(fit.elongated);
    // It genuinely reaches past the strip's top edge...
    REQUIRE(overlap_into_strip(tower, cw, ch, occ) > 0.0f);
    // ...and that buys real size: bigger than if it had been made to fit clear.
    auto squashed = compute_auto_fit(tower, ViewMode::FRONT, cw,
                                     static_cast<int>(ch * (1.0f - occ)), 0.05f, 0.0f);
    REQUIRE(fit.scale > squashed.scale);
}

TEST_CASE("compute_auto_fit - top is never clipped either way", "[gcode][projection]") {
    // The invariant that holds across the elongation branch, not just within it.
    const int cw = 368, ch = 390;
    for (float occ : {0.0f, 0.15f, 0.305f, 0.5f}) {
        for (float dz : {1.0f, 10.0f, 25.0f, 50.0f, 200.0f}) {
            const AABB bb = solid(10, 10, dz);
            auto fit = compute_auto_fit(bb, ViewMode::FRONT, cw, ch, 0.05f, occ);
            const float centre = static_cast<float>(ch) * 0.5f +
                                 fit.content_offset_y_percent * static_cast<float>(ch);
            INFO("occ=" << occ << " dz=" << dz);
            REQUIRE(centre - fit.content_height * 0.5f >= -0.5f);
        }
    }
}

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

/// Top of the parity frame in pixels: the square of the short side, centred,
/// lifted by the thumbnail's -12% translate. Negative is expected — the
/// thumbnail's own image top sits there.
float parity_frame_top() {
    const float side = std::min<float>(kParityCw, kParityCh);
    return (kParityCh - side) * 0.5f - 0.12f * kParityCh;
}

/// Where the model's vertical centre lands: 55% of the frame height.
float parity_model_center_y() {
    const float side = std::min<float>(kParityCw, kParityCh);
    return parity_frame_top() + 0.55f * side;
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

/// The measured Orca thumbnail on this card: the model reads 297px tall.
constexpr float kMeasuredThumbnailModelPx = 297.0f;

} // namespace

TEST_CASE("compute_auto_fit - parity reproduces the measured thumbnail box",
          "[gcode][projection][parity]") {
    auto fit = compute_auto_fit(orca_aspect_box(), ViewMode::FRONT, kParityCw, kParityCh, 0.05f,
                                119.0f / kParityCh, FitFraming::THUMBNAIL_PARITY);

    // The padded box fills the limiting axis of the square exactly, so the
    // model itself covers 1 / (1 + 2*0.14) = 78.1% of the 368px side.
    REQUIRE(fit.content_height == Approx(368.0f).margin(0.5f));
    REQUIRE(fit.content_width < 368.0f);

    const PixelBox box =
        projected_box(orca_aspect_box(), fit, ViewMode::FRONT, kParityCw, kParityCh);

    // The whole point: within 5% of what the slicer thumbnail showed.
    REQUIRE(box.height() == Approx(kMeasuredThumbnailModelPx).epsilon(0.05f));
    // ...which is the square's side at the parity fill, exactly.
    REQUIRE(box.height() == Approx(368.0f / 1.28f).margin(2.5f));

    // Horizontal: centred on the canvas.
    REQUIRE(box.center_x() == Approx(kParityCw * 0.5f).margin(1.0f));
    // Vertical: model centre at 55% of the lifted frame — above canvas centre,
    // tracking the thumbnail's -12% lift.
    REQUIRE(box.center_y() == Approx(parity_model_center_y()).margin(2.0f));
}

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

// A point behind the camera has a large negative w: rejecting only |w| near 0 would divide
// it to a mirrored, confidently wrong screen position.
TEST_CASE("project_clip_to_screen rejects a point behind the camera", "[projection][clip]") {
    // The camera sits at z = +100 looking toward the origin, so z = +500 is
    // well behind it.
    const glm::vec3 behind(0.0f, 0.0f, 500.0f);

    const glm::vec4 clip = test_mvp() * glm::vec4(behind, 1.0f);
    REQUIRE(clip.w < 0.0f);              // precondition: it IS behind
    REQUIRE(std::abs(clip.w) > 0.0001f); // an abs() test would pass it

    CHECK_FALSE(helix::gcode::project_clip_to_screen(test_mvp(), behind, 200, 100).has_value());
}

TEST_CASE("point_segment_distance measures to the segment, not the infinite line",
          "[projection][pick]") {
    const glm::vec2 a(0.0f, 0.0f);
    const glm::vec2 b(10.0f, 0.0f);

    // Perpendicular, over the middle of the span.
    CHECK(helix::gcode::point_segment_distance({5.0f, 3.0f}, a, b) == Catch::Approx(3.0f));

    // Past the far end: clamped to b, so 5 out and 3 up is a 3-4-5 triangle.
    // The infinite-line answer would be 3.0.
    CHECK(helix::gcode::point_segment_distance({14.0f, 3.0f}, a, b) == Catch::Approx(5.0f));

    // Past the near end, symmetrically.
    CHECK(helix::gcode::point_segment_distance({-4.0f, 3.0f}, a, b) == Catch::Approx(5.0f));
}

TEST_CASE("point_segment_distance handles a zero-length segment", "[projection][pick]") {
    // Two identical endpoints: the distance to the point, never NaN.
    const glm::vec2 p(3.0f, 4.0f);
    CHECK(helix::gcode::point_segment_distance(p, glm::vec2(0.0f), glm::vec2(0.0f)) ==
          Catch::Approx(5.0f));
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
