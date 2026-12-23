// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_geometry_builder.h"
#include "gcode_parser.h"
#include "gcode_selection_style.h"
#include "geometry_budget_manager.h"

#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <optional>
#include <set>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
using Catch::Approx;

namespace {

/// An extrusion from `a` to `b`.
ToolpathSegment extrusion(glm::vec3 a, glm::vec3 b, FeatureType feature = FeatureType::Unknown,
                          float width = 0.4f, float amount = 1.0f) {
    ToolpathSegment seg;
    seg.start = a;
    seg.end = b;
    seg.is_extrusion = true;
    seg.extrusion_amount = amount;
    seg.width = width;
    seg.feature_type = feature;
    return seg;
}

/// One layer per entry, each at its Z, inside the given box (none: the box stays empty).
ParsedGCodeFile file_of(const std::vector<std::pair<float, std::vector<ToolpathSegment>>>& layers,
                        std::optional<std::pair<glm::vec3, glm::vec3>> box = std::pair{
                            glm::vec3{0, 0, 0}, glm::vec3{100, 100, 10}}) {
    ParsedGCodeFile gcode;
    if (box) {
        gcode.global_bounding_box.min = box->first;
        gcode.global_bounding_box.max = box->second;
    }
    for (const auto& [z, segments] : layers) {
        Layer layer;
        layer.z_height = z;
        layer.segments = segments;
        gcode.total_segments += segments.size();
        gcode.layers.push_back(std::move(layer));
    }
    return gcode;
}

/// `n` segments end to end along +X from the origin, `step` mm each, at `z`.
std::vector<ToolpathSegment> line_x(int n, float step, float z) {
    std::vector<ToolpathSegment> out;
    for (int i = 0; i < n; i++) {
        out.push_back(extrusion({i * step, 0, z}, {(i + 1) * step, 0, z}));
    }
    return out;
}

/// `n` zig-zag segments `step` mm apart, which no merging tolerance can fuse.
ParsedGCodeFile zigzag(int n, float step) {
    std::vector<ToolpathSegment> segs;
    for (int i = 0; i < n; ++i) {
        const float x = static_cast<float>(i) * step;
        const bool even = i % 2 == 0;
        ToolpathSegment seg =
            extrusion({x, even ? 0.0f : 1.0f, 0.2f}, {x + step, even ? 1.0f : 0.0f, 0.2f});
        seg.extrusion_amount = 0.0f;
        segs.push_back(seg);
    }
    ParsedGCodeFile gcode = file_of({{0.2f, segs}}, std::nullopt);
    gcode.global_bounding_box.expand({0, 0, 0});
    gcode.global_bounding_box.expand({n * step + 1.0f, 2, 1});
    return gcode;
}

SimplificationOptions merging(bool on, float tolerance_mm = 0.1f) {
    SimplificationOptions opts;
    opts.enable_merging = on;
    opts.tolerance_mm = tolerance_mm;
    return opts;
}

} // namespace

// QuantizationParams and SimplificationOptions

TEST_CASE("Geometry Builder: QuantizationParams keeps the box and round-trips inside it",
          "[gcode][geometry][quantization][edge]") {
    struct Row {
        glm::vec3 min, max, point;
        float margin;
    };
    const Row rows[] = {
        {{0, 0, 0}, {200, 200, 200}, {50, 100, 150}, 0.01f},
        {{-100, -100, 0}, {100, 100, 100}, {-100, -100, 0}, 0.01f},
        {{-150, -150, 0}, {150, 150, 300}, {150, 150, 300}, 0.02f},
    };
    for (const auto& row : rows) {
        CAPTURE(row.point.x, row.point.y, row.point.z);
        AABB box;
        box.min = row.min;
        box.max = row.max;
        QuantizationParams q;
        q.calculate_scale(box);
        CHECK(q.min_bounds == row.min);
        CHECK(q.max_bounds == row.max);
        CHECK(q.scale_factor > 0.0f);
        const glm::vec3 d = q.dequantize_vec3(q.quantize_vec3(row.point));
        CHECK(d.x == Approx(row.point.x).margin(row.margin));
        CHECK(d.y == Approx(row.point.y).margin(row.margin));
        CHECK(d.z == Approx(row.point.z).margin(row.margin));
    }

    // A zero-size box falls back to the default scale.
    AABB zero;
    zero.min = zero.max = glm::vec3(0.0f);
    QuantizationParams fallback;
    fallback.calculate_scale(zero);
    CHECK(fallback.scale_factor == Approx(1000.0f));
}

// RibbonGeometry

/// Inverse of PackedVertex::encode_normal (the vertex shader's oct_decode).
static glm::vec3 decode_normal(const int8_t enc[2]) {
    glm::vec3 n(enc[0] / 127.0f, enc[1] / 127.0f, 0.0f);
    n.z = 1.0f - std::abs(n.x) - std::abs(n.y);
    if (n.z < 0.0f) {
        const float sx = n.x >= 0.0f ? 1.0f : -1.0f;
        const float sy = n.y >= 0.0f ? 1.0f : -1.0f;
        const float x = (1.0f - std::abs(n.y)) * sx;
        n.y = (1.0f - std::abs(n.x)) * sy;
        n.x = x;
    }
    return glm::normalize(n);
}

// A bead is wide and flat (a 0.506 mm first-layer line is 0.2 mm tall). Lit
// with normals pointing radially out from the tube's centre, the band of its top
// surface either side of the crest tilts 70-80 degrees and draws the seam
// between neighbouring lines black. The surface itself tilts far less there.
TEST_CASE("Geometry Builder: a flat bead's normals follow its surface, not its centre",
          "[gcode][geometry][ribbon]") {
    GeometryBuilder builder;
    builder.set_layer_height(0.2f);
    builder.set_budget_tube_sides(16);
    RibbonGeometry geometry = builder.build(
        file_of({{0.2f, {extrusion({0, 0, 0.2f}, {10, 0, 0.2f}, FeatureType::Unknown, 0.506f)}}}),
        merging(false));
    REQUIRE_FALSE(geometry.vertices.empty());

    // Along +X, the cross-section lies in the Y-Z plane; caps face along X.
    int upper_side = 0;
    for (const auto& v : geometry.vertices) {
        const glm::vec3 n = decode_normal(v.normal);
        if (std::abs(n.x) > 0.5f || n.z <= 0.05f) {
            continue; // a cap, or the lower half or the bead's very side
        }
        ++upper_side;
        const float tilt_deg = glm::degrees(std::acos(std::min(1.0f, n.z)));
        INFO("normal " << n.x << "," << n.y << "," << n.z);
        CHECK(tilt_deg < 50.0f);
    }
    CHECK(upper_side > 0);
}

TEST_CASE("Geometry Builder: RibbonGeometry - clear", "[gcode][geometry][ribbon]") {
    RibbonGeometry geometry;
    geometry.vertices.push_back({{100, 200, 300}, {0, 0}});
    geometry.strips.push_back({0, 1, 2, 3});
    geometry.strip_color_index.push_back(0);
    geometry.color_palette.push_back(0xFF0000);
    geometry.extrusion_triangle_count = 10;
    geometry.moving_mesh = std::make_unique<RibbonGeometry>();
    geometry.strip_layer_index.push_back(2);
    geometry.layer_strip_ranges.push_back({0, 1});
    geometry.max_layer_index = 2;
    REQUIRE(geometry.memory_usage() > 0);

    geometry.clear();

    REQUIRE(geometry.vertices.empty());
    REQUIRE(geometry.strips.empty());
    REQUIRE(geometry.strip_color_index.empty());
    REQUIRE(geometry.color_palette.empty());
    REQUIRE(geometry.extrusion_triangle_count == 0);
    REQUIRE(geometry.moving_mesh == nullptr);
    // The layer index goes too, or a cleared viewer keeps drawing layers from
    // the previous file.
    CHECK(geometry.strip_layer_index.empty());
    CHECK(geometry.layer_strip_ranges.empty());
    CHECK(geometry.max_layer_index == 0);
    CHECK(geometry.memory_usage() == 0);
}

// GeometryBuilder - colour

TEST_CASE("Geometry Builder: auxiliary geometry never reaches the ribbon",
          "[gcode][geometry][aux_skip]") {
    // The 3D builder's budget is the scarce resource on low-RAM devices; a
    // multi-color prime tower can be a large fraction of a file's segments.
    // Purge/tower segments (already outside the fit bounds) must not be
    // collected at all - not drawn, not budgeted.
    auto make_gcode = []() {
        return file_of({{0.2f,
                         {extrusion({10, 10, 0.2f}, {100, 100, 0.2f}, FeatureType::OuterWall),
                          extrusion({200, 200, 0.2f}, {250, 250, 0.2f}, FeatureType::WipeTower)}}},
                       std::nullopt);
    };

    SimplificationOptions options;
    options.enable_merging = false;

    GeometryBuilder builder;
    RibbonGeometry geometry = builder.build(make_gcode(), options);

    // The tower segment is never collected: one input segment, and no vertex
    // lands at the tower's coordinates.
    REQUIRE(builder.last_stats().input_segments == 1);
}

TEST_CASE("Geometry Builder: the filament colour lands in the palette, a bad one changes nothing",
          "[gcode][geometry][color]") {
    struct Row {
        const char* what;
        const char* color;
        uint32_t present;
        std::optional<uint32_t> absent;
    };
    const Row rows[] = {
        {"with # (OrcaSlicer teal)", "#26A69A", 0x26A69A, std::nullopt},
        {"without #", "FF0000", 0xFF0000, std::nullopt},
        {"another red", "#ED1C24", 0xED1C24, std::nullopt},
        // A rejected colour is a no-op: the default teal stays, never black.
        {"not hex", "XYZ", 0x26A69A, 0x000000u},
        // #RRGGBBAA drops alpha; shifting channels would read 0x0080FF.
        {"8 digits with alpha", "#800080FF", 0x800080, 0x0080FFu},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        GeometryBuilder builder;
        builder.set_filament_color(row.color);
        RibbonGeometry geometry = builder.build(
            file_of({{0.2f, {extrusion({0, 0, 0.2f}, {10, 0, 0.2f})}}}), merging(false));
        REQUIRE(geometry.vertices.size() > 0);
        REQUIRE(geometry.color_palette.size() >= 1);
        const auto has = [&](uint32_t c) {
            return std::find(geometry.color_palette.begin(), geometry.color_palette.end(), c) !=
                   geometry.color_palette.end();
        };
        CHECK(has(row.present));
        if (row.absent) {
            CHECK_FALSE(has(*row.absent));
        }
    }
}

TEST_CASE("Geometry Builder: Color computation - no palette or color is one color at every Z",
          "[gcode][geometry][color]") {
    // The 2D renderer paints a file with no palette and no filament color in one
    // color, so the 3D mesh must not shade it by height.
    std::vector<std::pair<float, std::vector<ToolpathSegment>>> layers;
    for (float z : {0.2f, 5.0f, 10.0f}) {
        layers.push_back({z, {extrusion({0, 0, z}, {10, 0, z})}});
    }
    GeometryBuilder builder;
    RibbonGeometry geometry = builder.build(file_of(layers), merging(false));

    REQUIRE(geometry.vertices.size() > 0);
    REQUIRE(geometry.color_palette.size() == 1);
    CHECK((geometry.color_palette[0] & 0xFFFFFFu) == 0x26A69Au);
}

// GeometryBuilder - what a build collects, merges and emits

TEST_CASE("Geometry Builder: a build counts its input, merges only collinear runs, and emits "
          "geometry for extrusions",
          "[gcode][geometry][simplification][generation][config][realworld][edge]") {
    ToolpathSegment travel;
    travel.start = {0, 0, 0.2f};
    travel.end = {10, 0, 0.2f};
    travel.is_extrusion = false;
    ToolpathSegment no_width = extrusion({0, 0, 0.2f}, {10, 0, 0.2f});
    no_width.width = 0.0f; // the configured width applies

    struct Row {
        const char* what;
        std::vector<ToolpathSegment> segments;
        bool merge;
        size_t output;
    };
    const Row rows[] = {
        {"three collinear segments merge", line_x(3, 10, 0.2f), true, 1},
        {"a right angle does not merge",
         {extrusion({0, 0, 0.2f}, {10, 0, 0.2f}), extrusion({10, 0, 0.2f}, {10, 10, 0.2f})},
         true,
         2},
        {"merging off keeps every segment", line_x(5, 10, 0.2f), false, 5},
        {"a travel is counted but draws nothing",
         {travel, extrusion({10, 0, 0.2f}, {20, 0, 0.2f})},
         false,
         2},
        {"a 0.01 mm segment",
         {extrusion({10, 10, 0.2f}, {10.01f, 10, 0.2f}, FeatureType::Unknown, 0.4f, 0.001f)},
         true,
         1},
        {"a segment with no width", {no_width}, true, 1},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        GeometryBuilder builder;
        builder.set_extrusion_width(0.5f);
        RibbonGeometry geometry =
            builder.build(file_of({{0.2f, row.segments}}), merging(row.merge));
        CHECK(builder.last_stats().input_segments == row.segments.size());
        CHECK(builder.last_stats().output_segments == row.output);
        if (!row.merge) {
            CHECK(builder.last_stats().simplification_ratio == Approx(0.0f));
        }
        CHECK(geometry.vertices.size() > 0);
        CHECK(geometry.extrusion_triangle_count > 0);
        CHECK(geometry.travel_triangle_count == 0);
        REQUIRE(geometry.strips.size() > 0);
        CHECK(geometry.strip_color_index.size() == geometry.strips.size());
    }

    GeometryBuilder builder;
    RibbonGeometry empty = builder.build(file_of({}), {});
    CHECK(empty.vertices.empty());
    CHECK(empty.strips.empty());
}

// Budget integration tests

TEST_CASE("GeometryBuilder: budget abort returns with flag set", "[gcode][budget][builder]") {
    const ParsedGCodeFile gcode = zigzag(10000, 0.5f);

    GeometryBuilder builder;
    builder.set_budget_tube_sides(4);
    builder.set_budget_limit(1024); // 1KB budget — impossibly small

    SimplificationOptions opts;
    opts.enable_merging = false; // Ensure all segments are processed
    auto geom = builder.build(gcode, opts);

    // Build should have aborted
    REQUIRE(builder.was_budget_exceeded());
}

// The in-build check charges each strip's GPU copy too, as the tier estimate
// does: a limit the compact geometry alone stays under still trips (#2227).
TEST_CASE("GeometryBuilder: budget check counts the GPU copy of each strip",
          "[gcode][budget][builder][2227]") {
    const ParsedGCodeFile gcode = zigzag(10000, 0.5f);
    SimplificationOptions opts;
    opts.enable_merging = false;

    GeometryBuilder unlimited;
    unlimited.set_budget_tube_sides(4);
    const size_t compact = unlimited.build(gcode, opts).memory_usage();

    GeometryBuilder builder;
    builder.set_budget_tube_sides(4);
    builder.set_budget_limit(compact + compact / 5);
    builder.build(gcode, opts);
    REQUIRE(builder.was_budget_exceeded());
}

// expand_strips() Tests

TEST_CASE("expand_strips data matches manual expansion", "[gcode][geometry][expand_strips]") {
    // An outer wall's strips carry the rim flag in alpha; any other line, 0.
    const ParsedGCodeFile gcode =
        file_of({{0.2f,
                  {extrusion({10, 10, 0.2f}, {20, 10, 0.2f}, FeatureType::OuterWall),
                   extrusion({10, 20, 0.2f}, {20, 20, 0.2f}, FeatureType::InnerWall)}}});
    GeometryBuilder builder;
    auto geom = builder.build(gcode, merging(false));
    REQUIRE(!geom.strips.empty());
    REQUIRE(!geom.color_palette.empty());

    // The first strip belongs to the outer wall, the last to the inner one.
    for (const bool outer_wall : {true, false}) {
        CAPTURE(outer_wall);
        const size_t index = outer_wall ? 0 : geom.strips.size() - 1;
        REQUIRE(geom.strip_is_outer_wall(index) == outer_wall);

        std::vector<PackedVertex> packed(6);
        geom.expand_strips(index, 1, packed.data());
        uint8_t color[4];
        PackedVertex::encode_color(geom.strip_color(index), color);

        static constexpr int kTriIndices[6] = {0, 1, 2, 1, 3, 2};
        for (int ti = 0; ti < 6; ++ti) {
            const auto& vert =
                geom.vertices[geom.strips[index][static_cast<size_t>(kTriIndices[ti])]];
            const auto& pv = packed[ti];
            // Positions and normals are straight copies, dequantized on the GPU.
            REQUIRE(pv.position[0] == vert.position.x);
            REQUIRE(pv.position[1] == vert.position.y);
            REQUIRE(pv.position[2] == vert.position.z);
            REQUIRE(pv.normal[0] == vert.normal[0]);
            REQUIRE(pv.normal[1] == vert.normal[1]);
            // Color is per strip; the flag shares the index byte.
            REQUIRE(pv.color[0] == color[0]);
            REQUIRE(pv.color[1] == color[1]);
            REQUIRE(pv.color[2] == color[2]);
            REQUIRE(pv.color[3] == (outer_wall ? 255 : 0));
        }
    }
}

// PackedVertex GPU layout

TEST_CASE("Geometry Builder: moving RibbonGeometry preserves every member",
          "[gcode][geometry][move]") {
    // The move operations are hand-written, so a member added to the struct is
    // silently dropped unless it is also added here, and ui_gcode_viewer moves
    // the built geometry into its owning pointer.
    RibbonGeometry src;
    src.layer_height_mm = 0.32f;
    src.max_layer_index = 7;
    src.quantization.scale_factor = 123.5f;
    src.quantization.min_bounds = {1.0f, 2.0f, 3.0f};
    src.strips.push_back({0, 1, 2, 3});
    src.strips.push_back({4, 5, 6, 7});
    src.strip_color_index = {3, 9};
    src.strip_layer_index = {0, 1};
    src.color_palette = {0x111111, 0x222222, 0x333333, 0x444444, 0x555555,
                         0x666666, 0x777777, 0x888888, 0x999999, 0xAAAAAA};
    src.object_runs = {ObjectRun{0, 12, 3}, ObjectRun{12, 6, 5}};
    src.layer_object_run_ranges = {{0, 1}, {1, 1}};
    src.vertices.push_back({{100, 200, 300}, {0, 0}});
    src.extrusion_triangle_count = 42;
    src.moving_mesh = std::make_unique<RibbonGeometry>();
    src.moving_mesh->max_layer_index = 4;

    const auto check_moved = [](const RibbonGeometry& dst) {
        CHECK(dst.vertices.size() == 1);
        CHECK(dst.extrusion_triangle_count == 42);
        CHECK(dst.color_cache != nullptr);
        CHECK(dst.layer_height_mm == Approx(0.32f));
        CHECK(dst.max_layer_index == 7);
        CHECK(dst.quantization.scale_factor == Approx(123.5f));
        // Dropping moving_mesh on a move would silently disable the weak-GPU
        // moving view even though the mesh was built.
        REQUIRE(dst.moving_mesh != nullptr);
        CHECK(dst.moving_mesh->max_layer_index == 4);
        // Dropping strip_color_index on a move would recolor the whole model to
        // the default teal, since strip_color() falls back when the index is missing.
        REQUIRE(dst.strip_color_index.size() == dst.strips.size());
        CHECK(dst.strip_color_index[0] == 3);
        CHECK(dst.strip_color_index[1] == 9);
        CHECK(dst.strip_color(1) == 0xAAAAAA);
        CHECK(dst.strip_layer_index.size() == 2);
        // Dropping the run tables on a move would leave the GLES shell pass with
        // nothing to draw, which looks exactly like the feature not existing.
        REQUIRE(dst.object_runs.size() == 2);
        CHECK(dst.object_runs[1].object_index == 5);
        REQUIRE(dst.layer_object_runs(1).count == 1);
        CHECK(dst.layer_object_runs(1).first->vertex_offset == 12);
    };
    SECTION("move construction") {
        RibbonGeometry dst(std::move(src));
        check_moved(dst);
    }
    SECTION("move assignment") {
        RibbonGeometry dst;
        dst = std::move(src);
        check_moved(dst);
    }
}

// Per-object vertex runs (GLES selection silhouette)
//
// The 3D shell pass needs to draw one object's triangles out of a VBO that is
// grouped per LAYER and carries no object identity. RibbonGeometry::object_runs is
// that indirection, and it is only correct if every run indexes its own layer's
// VBO exactly. A run that is off by one strip draws part of the neighbouring
// object's silhouette; a run past the end reads past the buffer.

namespace {

/// One extrusion segment, deliberately placed 5mm from the previous segment's end
/// so the builder never shares vertices between them. Sharing changes how many
/// strips a segment emits (the start cap is skipped), which would make the
/// per-object strip proportions below untestable.
ToolpathSegment run_test_segment(int slot, float z, int16_t object_index,
                                 FeatureType feature = FeatureType::Unknown) {
    const float x = static_cast<float>(slot % 40) * 4.0f;
    const float y = static_cast<float>(slot / 40) * 4.0f;
    ToolpathSegment seg = extrusion({x, y, z}, {x + 1.0f, y, z}, feature);
    seg.object_name_index = object_index;
    return seg;
}

SimplificationOptions no_merge_options() {
    SimplificationOptions opts;
    // Merging is object-aware, but leaving it on makes the strip count per object
    // depend on collinearity rather than on the run bookkeeping under test.
    opts.enable_merging = false;
    return opts;
}

ParsedGCodeFile make_run_fixture(const std::vector<std::vector<int16_t>>& layers_objects,
                                 const std::vector<std::string>& object_names) {
    ParsedGCodeFile gcode;
    gcode.global_bounding_box.min = glm::vec3(0, 0, 0);
    gcode.global_bounding_box.max = glm::vec3(200, 200, 20);
    gcode.object_name_table = object_names;

    int slot = 0;
    float z = 0.2f;
    for (const auto& objects : layers_objects) {
        Layer layer;
        layer.z_height = z;
        for (int16_t obj : objects) {
            layer.segments.push_back(run_test_segment(slot++, z, obj));
        }
        gcode.layers.push_back(layer);
        gcode.total_segments += objects.size();
        z += 0.2f;
    }
    return gcode;
}

} // namespace

TEST_CASE("Geometry Builder: object runs cover each object's vertices with no gaps or overlap",
          "[gcode][geometry][objectruns]") {
    // Layer 0 interleaves A A B B A, so the trailing A is its own run. Layer 1 holds
    // an unowned segment (purge, tower) between two of A, which no run may cover.
    ParsedGCodeFile gcode = make_run_fixture({{0, 0, 1, 1, 0}, {0, -1, 0}}, {"objA", "objB"});

    GeometryBuilder builder;
    RibbonGeometry geometry = builder.build(gcode, no_merge_options());
    REQUIRE(geometry.layer_object_run_ranges.size() == 2);

    const size_t first_vertices = geometry.layer_strip_ranges[0].second * 6;
    auto runs = geometry.layer_object_runs(0);
    REQUIRE(runs.count == 3);
    CHECK(runs.first[0].object_index == 0);
    CHECK(runs.first[1].object_index == 1);
    CHECK(runs.first[2].object_index == 0);
    // Offsets index THIS layer's VBO and partition it.
    size_t expected_offset = 0;
    for (const auto& run : runs) {
        CHECK(run.vertex_offset == expected_offset);
        CHECK(run.vertex_count % 6 == 0); // strip-aligned
        expected_offset += run.vertex_count;
    }
    CHECK(expected_offset == first_vertices);
    CHECK(runs.first[0].vertex_count == runs.first[1].vertex_count);
    CHECK(runs.first[0].vertex_count == 2 * runs.first[2].vertex_count);

    auto gapped = geometry.layer_object_runs(1);
    REQUIRE(gapped.count == 2);
    CHECK(gapped.first[0].object_index == 0);
    CHECK(gapped.first[1].object_index == 0);
    CHECK(gapped.first[1].vertex_offset >
          static_cast<uint32_t>(gapped.first[0].vertex_offset + gapped.first[0].vertex_count));
    CHECK(static_cast<size_t>(gapped.first[1].vertex_offset) + gapped.first[1].vertex_count <=
          geometry.layer_strip_ranges[1].second * 6);
}

TEST_CASE("Geometry Builder: an object run longer than uint16 splits at a strip boundary",
          "[gcode][geometry][objectruns]") {
    // One object, one layer, enough contiguous segments that its vertex stretch
    // cannot fit in ObjectRun::vertex_count. Truncating instead of splitting would
    // silently drop most of the silhouette.
    std::vector<int16_t> single_object(400, int16_t{0});
    ParsedGCodeFile gcode = make_run_fixture({single_object}, {"objA"});

    GeometryBuilder builder;
    SimplificationOptions opts = no_merge_options();
    RibbonGeometry geometry = builder.build(gcode, opts);

    const size_t layer_vertices = geometry.layer_strip_ranges[0].second * 6;
    REQUIRE(layer_vertices > kMaxRunVertices);

    auto runs = geometry.layer_object_runs(0);
    REQUIRE(runs.count >= 2);

    size_t expected_offset = 0;
    for (const auto& run : runs) {
        CHECK(run.object_index == 0);
        CHECK(run.vertex_count <= kMaxRunVertices);
        CHECK(run.vertex_count % 6 == 0);
        CHECK(run.vertex_offset == expected_offset);
        expected_offset += run.vertex_count;
    }
    // Split, not truncated: the pieces still cover the whole stretch.
    CHECK(expected_offset == layer_vertices);
}

TEST_CASE("Geometry Builder: every feature type of a selected object joins a run",
          "[gcode][geometry][objectruns]") {
    // The runs are what render_selection_tag() draws, and the rim is derived from
    // the boundary of the tagged region. Restricting collection to walls leaves
    // the interior untagged on any ;TYPE-annotated file, which is most of them: the
    // top face reads as a hole, every real hole gets its own ring, and the
    // silhouette fragments when the object is viewed from above.
    const std::vector<FeatureType> features{FeatureType::OuterWall,   FeatureType::InnerWall,
                                            FeatureType::SolidInfill, FeatureType::TopSurface,
                                            FeatureType::Bridge,      FeatureType::SparseInfill,
                                            FeatureType::Support,     FeatureType::BottomSurface};

    ParsedGCodeFile gcode;
    gcode.global_bounding_box.min = glm::vec3(0, 0, 0);
    gcode.global_bounding_box.max = glm::vec3(200, 200, 20);
    gcode.object_name_table = {"objA"};

    Layer layer;
    layer.z_height = 0.2f;
    int slot = 0;
    for (FeatureType f : features) {
        layer.segments.push_back(run_test_segment(slot++, 0.2f, 0, f));
    }
    gcode.layers.push_back(layer);
    gcode.total_segments = features.size();

    GeometryBuilder builder;
    SimplificationOptions opts = no_merge_options();
    RibbonGeometry geometry = builder.build(gcode, opts);

    // One object, one layer, every segment adjacent in the VBO: the runs must
    // coalesce into a single run spanning the whole layer.
    auto runs = geometry.layer_object_runs(0);
    REQUIRE(runs.count == 1);
    CHECK(runs.first[0].object_index == 0);
    CHECK(runs.first[0].vertex_offset == 0);

    const size_t layer_vertices = geometry.layer_strip_ranges[0].second * 6;
    REQUIRE(layer_vertices > 0);
    // Seven of the eight segments are not walls, so a wall-only filter still
    // yields one run but drops vertex_count to an eighth of the layer.
    CHECK(runs.first[0].vertex_count == layer_vertices);
}

// AABB helpers + the tube-expansion constants

// [slow]: builds a large enough model to cancel part way.
TEST_CASE("Geometry Builder: a cancelled build emits no geometry",
          "[gcode][geometry][cancel][slow]") {
    // The viewer's build thread runs this pass after parsing; leaving the
    // preview joins that thread on the UI thread, so the pass must be
    // stoppable rather than costing a full build's wall clock (#1706).
    // The predicate fires from the first check, so a build that honours it
    // returns at once and empty.
    auto make_gcode = []() {
        ParsedGCodeFile gcode;
        Layer layer;
        layer.z_height = 0.2f;
        layer.segment_count_extrusion = 50000;
        for (int i = 0; i < 50000; ++i) {
            ToolpathSegment seg;
            seg.start = glm::vec3(i % 100, (i / 100) % 100, 0.2f);
            seg.end = seg.start + glm::vec3(1.0f, 0.3f, 0.0f);
            seg.is_extrusion = true;
            seg.extrusion_amount = 1.0f;
            seg.width = 0.4f;
            layer.segments.push_back(seg);
        }
        gcode.layers.push_back(std::move(layer));
        gcode.total_segments = 50000;
        gcode.drawable_segments = 50000;
        return gcode;
    };

    SimplificationOptions options;
    options.enable_merging = false;

    GeometryBuilder full_builder;
    RibbonGeometry full = full_builder.build(make_gcode(), options);
    REQUIRE_FALSE(full.vertices.empty());

    GeometryBuilder cancelled_builder;
    RibbonGeometry cancelled = cancelled_builder.build(make_gcode(), options, [] { return true; });
    REQUIRE(cancelled.vertices.empty());
}

// Moving mesh band layers
//
// The weak-GPU moving mesh is this builder run with set_band_layers(n): exterior
// shells are kept on every n-th layer, counted from the first printed layer, and
// drawn n layer-heights tall so consecutive bands touch with no gaps. The first
// printed layer and the horizontal skins are kept one layer tall.

namespace {

/// 9 layers of one outer wall plus one sparse-infill extrusion each, 0.2 mm layers.
ParsedGCodeFile make_banded_gcode(int layer_count) {
    std::vector<std::pair<float, std::vector<ToolpathSegment>>> layers;
    for (int li = 0; li < layer_count; ++li) {
        const float z = 0.2f * static_cast<float>(li + 1);
        layers.push_back({z,
                          {extrusion({10, 10, z}, {60, 10, z}, FeatureType::OuterWall),
                           extrusion({10, 20, z}, {60, 20, z}, FeatureType::SparseInfill)}});
    }
    return file_of(layers, std::pair{glm::vec3{0, 0, 0}, glm::vec3{100, 100, 4}});
}

SimplificationOptions band_options() {
    SimplificationOptions opts;
    opts.enable_merging = false;
    return opts;
}

ToolpathSegment band_extrusion(float y, float z, FeatureType type) {
    return extrusion({10, y, z}, {60, y, z}, type);
}

/// Dequantized Z extent of the strips built from one source layer.
std::pair<float, float> layer_z_extent(const RibbonGeometry& geometry, uint16_t layer) {
    float lo = std::numeric_limits<float>::max();
    float hi = std::numeric_limits<float>::lowest();
    for (size_t s = 0; s < geometry.strips.size(); ++s) {
        if (geometry.strip_layer_index[s] != layer) {
            continue;
        }
        for (uint32_t vi : geometry.strips[s]) {
            const float z = geometry.quantization.dequantize_vec3(geometry.vertices[vi].position).z;
            lo = std::min(lo, z);
            hi = std::max(hi, z);
        }
    }
    return {lo, hi};
}

} // namespace

TEST_CASE("Geometry Builder: bands keep the exterior of every n-th printed layer",
          "[gcode][geometry][bands]") {
    // The first printed layer is kept whole; infill is dropped above it. A file with no
    // ;TYPE: comments has no known interior, so everything on a band layer stays.
    struct Row {
        const char* what;
        int layer_count, band, exterior_only;
        bool untyped, purge_layer;
        std::set<uint16_t> layers;
        size_t input;
    };
    const Row rows[] = {
        {"stride 3", 9, 3, 0, false, false, {0, 3, 6}, 4},
        {"stride 1, exterior only", 9, 1, 1, false, false, {0, 1, 2, 3, 4, 5, 6, 7, 8}, 10},
        {"stride 1 is no banding", 9, 1, 0, false, false, {0, 1, 2, 3, 4, 5, 6, 7, 8}, 18},
        {"no feature types", 4, 2, 0, true, false, {0, 2}, 4},
        {"a start-gcode purge alone on layer 0", 10, 3, 0, false, true, {1, 4, 7}, 4},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        ParsedGCodeFile gcode = make_banded_gcode(row.layer_count);
        if (row.untyped) {
            for (auto& layer : gcode.layers) {
                for (auto& seg : layer.segments) {
                    seg.feature_type = FeatureType::Unknown;
                }
            }
        }
        if (row.purge_layer) {
            gcode.layers[0].segments = {band_extrusion(5, 0.2f, FeatureType::Custom)};
        }
        GeometryBuilder builder;
        if (row.exterior_only) {
            builder.set_band_layers(row.band, true, /*exterior_only=*/true);
        } else {
            builder.set_band_layers(row.band);
        }
        RibbonGeometry geometry = builder.build(gcode, band_options());

        CHECK(builder.last_stats().input_segments == row.input);
        CHECK(std::set<uint16_t>(geometry.strip_layer_index.begin(),
                                 geometry.strip_layer_index.end()) == row.layers);
        // Layers keep their original index: the renderer splits solid from ghost by it.
        REQUIRE(geometry.layer_strip_ranges.size() == static_cast<size_t>(row.layer_count));
    }
}

TEST_CASE("Geometry Builder: a band is n layer heights tall, touches the next and stops at the top",
          "[gcode][geometry][bands][ribbons]") {
    // 3-layer bands of 0.2 mm layers. With 8 layers the last band has only two.
    struct Row {
        bool ribbons;
        int layer_count;
        uint16_t layer;
        float lo, hi;
    };
    const Row rows[] = {
        {false, 9, 0, 0.0f, 0.6f}, {false, 9, 3, 0.6f, 1.2f}, {false, 8, 6, 1.2f, 1.6f},
        {true, 9, 3, 0.6f, 1.2f},  {true, 9, 6, 1.2f, 1.8f},  {true, 8, 6, 1.2f, 1.6f},
    };
    for (const auto& row : rows) {
        CAPTURE(row.ribbons, row.layer_count, row.layer);
        GeometryBuilder builder;
        builder.set_band_layers(3);
        builder.set_wall_ribbons(row.ribbons);
        RibbonGeometry geometry = builder.build(make_banded_gcode(row.layer_count), band_options());
        const auto [lo, hi] = layer_z_extent(geometry, row.layer);
        CHECK(lo == Approx(row.lo).margin(0.02f));
        CHECK(hi == Approx(row.hi).margin(0.02f));
    }
}

TEST_CASE("Geometry Builder: skins survive the band stride, one layer tall",
          "[gcode][geometry][bands]") {
    // A top surface on layer 4 (not a band layer at n=3) and a bottom surface
    // on layer 6 (a band layer).
    ParsedGCodeFile gcode = make_banded_gcode(9);
    gcode.layers[4].segments.push_back(
        band_extrusion(30, gcode.layers[4].z_height, FeatureType::TopSurface));
    gcode.layers[6].segments.push_back(
        band_extrusion(30, gcode.layers[6].z_height, FeatureType::BottomSurface));

    SECTION("every layer") {
        GeometryBuilder builder;
        builder.set_band_layers(3);
        RibbonGeometry geometry = builder.build(gcode, band_options());
        REQUIRE(geometry.layer_strip_ranges[4].second > 0);

        // One layer tall, top edge at the layer's Z: 0.8 to 1.0 mm.
        const auto [lo, hi] = layer_z_extent(geometry, 4);
        REQUIRE(hi - lo == Approx(0.2f).margin(0.02f));
        REQUIRE(hi == Approx(gcode.layers[4].z_height).margin(0.02f));
    }

    SECTION("band layers only") {
        GeometryBuilder builder;
        builder.set_band_layers(3, false);
        RibbonGeometry geometry = builder.build(gcode, band_options());
        REQUIRE(geometry.layer_strip_ranges[4].second == 0);
        REQUIRE(geometry.layer_strip_ranges[6].second > 0); // on a band layer it stays
    }
}

TEST_CASE("Geometry Builder: a band shell and a skin never merge into one tube",
          "[gcode][geometry][bands]") {
    // On band layer 3, a wall runs straight on into a top surface: the same
    // line, width and layer, so plain merging would fuse them.
    ParsedGCodeFile gcode = make_banded_gcode(6);
    const float z = gcode.layers[3].z_height;
    ToolpathSegment skin = band_extrusion(10, z, FeatureType::TopSurface);
    skin.start = glm::vec3(60, 10, z);
    skin.end = glm::vec3(90, 10, z);
    gcode.layers[3].segments.insert(gcode.layers[3].segments.begin() + 1, skin);

    SimplificationOptions merging;
    merging.enable_merging = true;
    GeometryBuilder builder;
    builder.set_band_layers(3);
    RibbonGeometry geometry = builder.build(gcode, merging);

    // The wall's band rises two layers above its path; the skin's top edge is
    // the path itself. Fused, the skin's span would rise with the band.
    float skin_hi = std::numeric_limits<float>::lowest();
    for (size_t s = 0; s < geometry.strips.size(); ++s) {
        if (geometry.strip_layer_index[s] != 3) {
            continue;
        }
        for (uint32_t vi : geometry.strips[s]) {
            const glm::vec3 p =
                geometry.quantization.dequantize_vec3(geometry.vertices[vi].position);
            if (p.x > 70.0f) {
                skin_hi = std::max(skin_hi, p.z);
            }
        }
    }
    REQUIRE(skin_hi == Approx(z).margin(0.03f));
}

// Wall ribbons

TEST_CASE("Geometry Builder: wall ribbons draw an outer wall as one two-sided strip",
          "[gcode][geometry][bands][ribbons]") {
    GeometryBuilder builder;
    builder.set_band_layers(1, true, /*exterior_only=*/true);
    builder.set_wall_ribbons(true);
    RibbonGeometry geometry = builder.build(make_banded_gcode(9), band_options());

    // Layer 3 keeps only its outer wall: a two-sided wall strip and a one-sided tread.
    const auto [first, count] = geometry.layer_strip_ranges[3];
    REQUIRE(count == 2);
    REQUIRE(geometry.strip_is_two_sided(first));
    REQUIRE(geometry.strip_is_outer_wall(first));
    REQUIRE(geometry.strip_is_outer_wall(first + 1));
    REQUIRE_FALSE(geometry.strip_is_two_sided(first + 1));

    // The tread lies flat on the wall's top edge (0.8 mm), one 0.4 mm bead wide.
    const auto& tread = geometry.strips[first + 1];
    const glm::vec3 a = geometry.quantization.dequantize_vec3(geometry.vertices[tread[0]].position);
    const glm::vec3 b = geometry.quantization.dequantize_vec3(geometry.vertices[tread[2]].position);
    REQUIRE(a.z == Approx(0.8f).margin(0.02f));
    REQUIRE(b.z == Approx(0.8f).margin(0.02f));
    REQUIRE(glm::distance(a, b) == Approx(0.4f).margin(0.01f));

    // The first printed layer is the footprint and keeps its tubes.
    const auto [first0, count0] = geometry.layer_strip_ranges[0];
    REQUIRE(count0 > 2);
    REQUIRE_FALSE(geometry.strip_is_two_sided(first0));

    // Four more ribbon layers cost four walls' worth of triangles and nothing else.
    GeometryBuilder shorter;
    shorter.set_band_layers(1, true, /*exterior_only=*/true);
    shorter.set_wall_ribbons(true);
    RibbonGeometry five = shorter.build(make_banded_gcode(5), band_options());
    REQUIRE(geometry.extrusion_triangle_count - five.extrusion_triangle_count ==
            4 * GeometryBudgetManager::kTrisPerSegRibbon);
}

namespace {
/// Two connected outer-wall segments on the second layer, each `length` mm,
/// turning by `turn_deg`.
RibbonGeometry ribbon_bend(float turn_deg, float length = 2.0f) {
    const float t = glm::radians(turn_deg);
    const glm::vec3 corner{60, 10, 0.4f};
    const glm::vec3 start = corner - glm::vec3(length, 0, 0);
    const glm::vec3 next = corner + length * glm::vec3(std::cos(t), std::sin(t), 0.0f);
    ParsedGCodeFile gcode =
        file_of({{0.2f, {extrusion({10, 10, 0.2f}, {60, 10, 0.2f}, FeatureType::OuterWall)}},
                 {0.4f,
                  {extrusion(start, corner, FeatureType::OuterWall),
                   extrusion(corner, next, FeatureType::OuterWall)}}},
                std::pair{glm::vec3{0, 0, 0}, glm::vec3{150, 150, 4}});
    GeometryBuilder builder;
    builder.set_band_layers(1, true, /*exterior_only=*/true);
    builder.set_wall_ribbons(true);
    return builder.build(gcode, band_options());
}

/// The normal of a tread's -side edge on a wall running along `dir`: a 4-sided
/// tube's top corner (0.4 mm bead: half width 0.22 mm with margin, half
/// height 0.1 mm), octahedral-encoded.
std::array<int8_t, 2> tread_a_normal(const glm::vec3& dir) {
    const glm::vec3 side = glm::normalize(glm::cross(dir, glm::vec3(0, 0, 1)));
    std::array<int8_t, 2> enc{};
    PackedVertex::encode_normal(glm::normalize(-side / 0.22f + glm::vec3(0, 0, 1) / 0.1f),
                                enc.data());
    return enc;
}
} // namespace
