// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// G-Code Geometry Builder Implementation

#include "gcode_geometry_builder.h"

#include "color_utils.h"
#include "config.h"
#include "geometry_budget_manager.h"

#include <spdlog/spdlog.h>

#define GLM_ENABLE_EXPERIMENTAL
#include <algorithm>
#include <chrono>
#include <cmath>
#include <glm/gtx/norm.hpp>
#include <limits>
#include <unordered_map>

namespace helix {
namespace gcode {

// A strip expands to two triangles of PackedVertex (expand_strips), and the
// budget charges exactly that for the GPU copy of each strip.
static_assert(GeometryBudgetManager::kUploadBytesPerStrip == 6 * PackedVertex::stride(),
              "the budget's GPU copy per strip must match the PackedVertex expansion");

namespace {

// The unused tail of a reserve is never written, so it costs address space rather
// than memory, while shrink_to_fit writes a second copy of the data beside the
// first. Worth it only when most of the buffer is unused.
template <typename T> void release_unused(std::vector<T>& buffer) {
    if (buffer.capacity() - buffer.size() > buffer.size()) {
        buffer.shrink_to_fit();
    }
}

} // namespace

// PackedVertex Encoding Helpers

void PackedVertex::encode_normal(const glm::vec3& n_in, int8_t out[2]) {
    glm::vec3 n = n_in;
    float len2 = glm::dot(n, n);
    if (len2 > 0.0f) {
        n *= 1.0f / std::sqrt(len2);
    } else {
        n = glm::vec3(0.0f, 0.0f, 1.0f);
    }
    float sum = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
    if (sum > 0.0f) {
        n *= 1.0f / sum;
    }
    glm::vec2 oct{n.x, n.y};
    if (n.z < 0.0f) {
        oct.x = (1.0f - std::abs(n.y)) * (n.x >= 0.0f ? 1.0f : -1.0f);
        oct.y = (1.0f - std::abs(n.x)) * (n.y >= 0.0f ? 1.0f : -1.0f);
    }
    auto quantize = [](float v) -> int8_t {
        v = std::max(-1.0f, std::min(1.0f, v));
        return static_cast<int8_t>(std::lround(v * 127.0f));
    };
    out[0] = quantize(oct.x);
    out[1] = quantize(oct.y);
}

void PackedVertex::encode_color(uint32_t rgb, uint8_t out[4]) {
    out[0] = static_cast<uint8_t>((rgb >> 16) & 0xFF);
    out[1] = static_cast<uint8_t>((rgb >> 8) & 0xFF);
    out[2] = static_cast<uint8_t>(rgb & 0xFF);
    out[3] = 255;
}

// Debug Face Colors

namespace debug_colors {
constexpr uint32_t TOP = 0xFF0000;       // Bright Red
constexpr uint32_t BOTTOM = 0x0000FF;    // Bright Blue
constexpr uint32_t LEFT = 0x00FF00;      // Bright Green
constexpr uint32_t RIGHT = 0xFFFF00;     // Bright Yellow
constexpr uint32_t kStartCap = 0xFF00FF; // Bright Magenta
constexpr uint32_t kEndCap = 0x00FFFF;   // Bright Cyan
} // namespace debug_colors

// QuantizationParams Implementation

void QuantizationParams::calculate_scale(const AABB& bbox) {
    min_bounds = bbox.min;
    max_bounds = bbox.max;

    glm::vec3 extents = max_bounds - min_bounds;
    float max_extent = std::max({extents.x, extents.y, extents.z});

    // 16-bit signed int range: -32768 to +32767
    // Quantization formula: (value - min_bound) * scale
    // Maximum quantized value = (max_bound - min_bound) * scale = extent * scale
    // Constraint: extent * scale <= 32767
    // Reserve 10% headroom to avoid edge cases
    constexpr float kInt16MaxWithHeadroom = 32767.0f * 0.9f;

    if (max_extent > 0.0f) {
        scale_factor = kInt16MaxWithHeadroom / max_extent;
    } else {
        // Fallback for degenerate bounding box
        scale_factor = 1000.0f; // 1 unit = 1mm
    }

    spdlog::debug(
        "[GCode Geometry] Quantization: bounds=[{:.2f},{:.2f},{:.2f}] to [{:.2f},{:.2f},{:.2f}], "
        "scale={:.2f} units/mm, resolution={:.4f}mm",
        min_bounds.x, min_bounds.y, min_bounds.z, max_bounds.x, max_bounds.y, max_bounds.z,
        scale_factor, 1.0f / scale_factor);
}

int16_t QuantizationParams::quantize(float value, float min_bound) const {
    float normalized = (value - min_bound) * scale_factor;

    normalized = std::max(-32768.0f, std::min(32767.0f, normalized));

    return static_cast<int16_t>(std::round(normalized));
}

float QuantizationParams::dequantize(int16_t value, float min_bound) const {
    // Use double precision intermediates to avoid float rounding accumulation
    // when scale_factor and min_bound differ by several orders of magnitude.
    return static_cast<float>(static_cast<double>(value) / static_cast<double>(scale_factor) +
                              static_cast<double>(min_bound));
}

QuantizedVertex QuantizationParams::quantize_vec3(const glm::vec3& v) const {
    return QuantizedVertex{quantize(v.x, min_bounds.x), quantize(v.y, min_bounds.y),
                           quantize(v.z, min_bounds.z)};
}

glm::vec3 QuantizationParams::dequantize_vec3(const QuantizedVertex& qv) const {
    return glm::vec3(dequantize(qv.x, min_bounds.x), dequantize(qv.y, min_bounds.y),
                     dequantize(qv.z, min_bounds.z));
}

// RibbonGeometry Implementation

RibbonGeometry::RibbonGeometry()
    : color_cache(std::make_unique<ColorCache>()), extrusion_triangle_count(0),
      travel_triangle_count(0) {}

RibbonGeometry::~RibbonGeometry() = default;

RibbonGeometry::RibbonGeometry(RibbonGeometry&& other) noexcept
    : vertices(std::move(other.vertices)), indices(std::move(other.indices)),
      strips(std::move(other.strips)), strip_color_index(std::move(other.strip_color_index)),
      color_palette(std::move(other.color_palette)),
      tool_palette_map(std::move(other.tool_palette_map)),
      strip_layer_index(std::move(other.strip_layer_index)),
      layer_strip_ranges(std::move(other.layer_strip_ranges)),
      max_layer_index(other.max_layer_index), layer_bboxes(std::move(other.layer_bboxes)),
      object_runs(std::move(other.object_runs)),
      layer_object_run_ranges(std::move(other.layer_object_run_ranges)),
      color_cache(std::move(other.color_cache)),
      extrusion_triangle_count(other.extrusion_triangle_count),
      travel_triangle_count(other.travel_triangle_count), quantization(other.quantization),
      layer_height_mm(other.layer_height_mm), band_layer_tilt(other.band_layer_tilt),
      layer_phase_origin_z(other.layer_phase_origin_z), moving_mesh(std::move(other.moving_mesh)) {}

RibbonGeometry& RibbonGeometry::operator=(RibbonGeometry&& other) noexcept {
    if (this != &other) {
        vertices = std::move(other.vertices);
        indices = std::move(other.indices);
        strips = std::move(other.strips);
        strip_color_index = std::move(other.strip_color_index);
        color_palette = std::move(other.color_palette);
        tool_palette_map = std::move(other.tool_palette_map);
        strip_layer_index = std::move(other.strip_layer_index);
        layer_strip_ranges = std::move(other.layer_strip_ranges);
        layer_bboxes = std::move(other.layer_bboxes);
        object_runs = std::move(other.object_runs);
        layer_object_run_ranges = std::move(other.layer_object_run_ranges);
        max_layer_index = other.max_layer_index;
        color_cache = std::move(other.color_cache);
        extrusion_triangle_count = other.extrusion_triangle_count;
        travel_triangle_count = other.travel_triangle_count;
        quantization = other.quantization;
        layer_height_mm = other.layer_height_mm;
        band_layer_tilt = other.band_layer_tilt;
        layer_phase_origin_z = other.layer_phase_origin_z;
        moving_mesh = std::move(other.moving_mesh);
    }
    return *this;
}

void RibbonGeometry::expand_strips(size_t first_strip, size_t strip_count,
                                   PackedVertex* out) const {
    // Strip order: BL(0), BR(1), TL(2), TR(3)
    // Triangle 1: BL-BR-TL,  Triangle 2: BR-TR-TL
    static constexpr int kTriIndices[6] = {0, 1, 2, 1, 3, 2};

    for (size_t s = 0; s < strip_count; ++s) {
        const size_t strip_idx = first_strip + s;
        const auto& strip = strips[strip_idx];

        // Color is per-strip (a strip is exactly one face), so resolve it once
        // per strip rather than once per expanded vertex.
        uint8_t rgba[4];
        PackedVertex::encode_color(strip_color(strip_idx), rgba);
        // Alpha carries the strip kind: 0 plain, 255 an outer-wall tube, 128 a
        // two-sided outer-wall ribbon (the lit pass decodes both bits from it).
        rgba[3] = strip_is_two_sided(strip_idx) ? 128 : strip_is_outer_wall(strip_idx) ? 255 : 0;

        for (int ti = 0; ti < 6; ++ti) {
            const auto& vert = vertices[strip[static_cast<size_t>(kTriIndices[ti])]];

            // Quantized coordinates go to the GPU as-is; the renderer folds the
            // dequantization into its matrices.
            out->position[0] = vert.position.x;
            out->position[1] = vert.position.y;
            out->position[2] = vert.position.z;

            out->color[0] = rgba[0];
            out->color[1] = rgba[1];
            out->color[2] = rgba[2];
            out->color[3] = rgba[3];

            // Already octahedral-encoded at build time — straight copy.
            out->normal[0] = vert.normal[0];
            out->normal[1] = vert.normal[1];
            ++out;
        }
    }
}

void RibbonGeometry::clear() {
    // shrink_to_fit on every buffer — clear() alone keeps the (multi-MB) allocations alive.
    vertices.clear();
    vertices.shrink_to_fit();
    indices.clear();
    indices.shrink_to_fit();
    strips.clear();
    strips.shrink_to_fit();
    strip_color_index.clear();
    strip_color_index.shrink_to_fit();
    color_palette.clear();
    color_palette.shrink_to_fit();
    tool_palette_map.clear();
    strip_layer_index.clear();
    strip_layer_index.shrink_to_fit();
    layer_strip_ranges.clear();
    layer_strip_ranges.shrink_to_fit();
    layer_bboxes.clear();
    layer_bboxes.shrink_to_fit();
    object_runs.clear();
    object_runs.shrink_to_fit();
    layer_object_run_ranges.clear();
    layer_object_run_ranges.shrink_to_fit();
    max_layer_index = 0;

    if (color_cache) {
        color_cache->clear();
    }

    extrusion_triangle_count = 0;
    travel_triangle_count = 0;
    moving_mesh.reset();
}

// RibbonGeometry Validation

void RibbonGeometry::validate() const {
    size_t issues = 0;

    // Spot-check vertex positions for NaN/Inf (check every 100th vertex, plus first and last)
    if (!vertices.empty()) {
        auto check_vertex = [&](size_t idx) {
            const auto& v = vertices[idx];
            glm::vec3 pos = quantization.dequantize_vec3(v.position);
            if (std::isnan(pos.x) || std::isnan(pos.y) || std::isnan(pos.z) || std::isinf(pos.x) ||
                std::isinf(pos.y) || std::isinf(pos.z)) {
                spdlog::warn("[GCode::Builder] Vertex {} has NaN/Inf position: ({}, {}, {})", idx,
                             pos.x, pos.y, pos.z);
                ++issues;
            }
        };

        check_vertex(0);
        check_vertex(vertices.size() - 1);
        for (size_t i = 100; i < vertices.size(); i += 100) {
            check_vertex(i);
        }
    }

    for (size_t layer = 0; layer < layer_strip_ranges.size(); ++layer) {
        auto [first, count] = layer_strip_ranges[layer];
        if (count == 0)
            continue;
        if (first + count > strips.size()) {
            spdlog::warn("[GCode::Builder] Layer {} strip range [{}, +{}) exceeds strip count {}",
                         layer, first, count, strips.size());
            ++issues;
        }
    }

    // Object runs must land inside their layer's own VBO, since the renderer
    // glDrawArrays over them against that VBO. An out-of-range run reads past the
    // buffer, which is a GPU-side fault rather than a wrong pixel.
    for (size_t layer = 0; layer < layer_object_run_ranges.size(); ++layer) {
        const auto [rfirst, rcount] = layer_object_run_ranges[layer];
        if (rcount == 0) {
            continue;
        }
        if (static_cast<size_t>(rfirst) + rcount > object_runs.size()) {
            spdlog::warn("[GCode::Builder] Layer {} run range [{}, +{}) exceeds run count {}",
                         layer, rfirst, rcount, object_runs.size());
            ++issues;
            continue;
        }
        const size_t layer_verts =
            (layer < layer_strip_ranges.size()) ? layer_strip_ranges[layer].second * 6 : 0;
        for (size_t r = rfirst; r < static_cast<size_t>(rfirst) + rcount; ++r) {
            const auto& run = object_runs[r];
            if (static_cast<size_t>(run.vertex_offset) + run.vertex_count > layer_verts) {
                spdlog::warn("[GCode::Builder] Layer {} run [{}, +{}) exceeds its {} VBO vertices",
                             layer, run.vertex_offset, run.vertex_count, layer_verts);
                ++issues;
                break;
            }
        }
    }

    // strip_color_index is parallel to strips — a length mismatch means some
    // strip push_back lost its matching color push_back and every strip past
    // that point renders the wrong color.
    if (strip_color_index.size() != strips.size()) {
        spdlog::warn("[GCode::Builder] strip_color_index size {} != strips size {}",
                     strip_color_index.size(), strips.size());
        ++issues;
    }

    size_t color_palette_size = color_palette.size();
    for (size_t i = 0; i < strip_color_index.size();
         i += std::max(size_t(1), strip_color_index.size() / 200)) {
        if ((strip_color_index[i] & kStripColorMask) >= color_palette_size) {
            spdlog::warn("[GCode::Builder] Strip {} color_index {} >= palette size {}", i,
                         strip_color_index[i], color_palette_size);
            ++issues;
        }
    }

    for (size_t i = 0; i < strips.size(); i += std::max(size_t(1), strips.size() / 200)) {
        for (uint32_t idx : strips[i]) {
            if (idx >= vertices.size()) {
                spdlog::warn("[GCode::Builder] Strip {} references vertex {} >= vertex count {}", i,
                             idx, vertices.size());
                ++issues;
                break;
            }
        }
    }

    if (issues > 0) {
        spdlog::warn("[GCode::Builder] Geometry validation found {} issue(s)", issues);
    } else {
        spdlog::debug("[GCode::Builder] Geometry validation passed ({} vertices, {} strips, "
                      "{} layers)",
                      vertices.size(), strips.size(), layer_strip_ranges.size());
    }
}

// BuildStats Implementation

void GeometryBuilder::BuildStats::log() const {
    spdlog::debug("[GCode::Builder] ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
    spdlog::debug("[GCode::Builder] Geometry Build Statistics:");
    spdlog::debug("[GCode::Builder]   G-code Parsing:");
    spdlog::debug("[GCode::Builder]     Raw toolpath segments:    {:>8}", input_segments);
    spdlog::debug("[GCode::Builder]     After simplification:     {:>8} ({:.1f}% reduction)",
                  output_segments, simplification_ratio * 100.0f);
    spdlog::debug("[GCode::Builder]   3D Geometry Generation:");
    spdlog::debug("[GCode::Builder]     Vertices (triangle strips): {:>8}", vertices_generated);
    spdlog::debug("[GCode::Builder]     Triangles rendered:         {:>8}", triangles_generated);
    spdlog::debug("[GCode::Builder]   Memory:");
    spdlog::debug("[GCode::Builder]     Total geometry memory:    {:>8} KB ({:.2f} MB)",
                  memory_bytes / 1024, memory_bytes / (1024.0 * 1024.0));

    if (input_segments > 0) {
        float bytes_per_segment = static_cast<float>(memory_bytes) / input_segments;
        spdlog::debug("[GCode::Builder]     Bytes per toolpath segment: {:.1f}", bytes_per_segment);
    }
    spdlog::debug("[GCode::Builder] ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━");
}

// GeometryBuilder Implementation

GeometryBuilder::GeometryBuilder() {
    stats_ = {};

    auto* config = Config::get_instance();
    tube_sides_ = config->get<int>("/gcode_viewer/tube_sides", 16);
    if (tube_sides_ != 4 && tube_sides_ != 8 && tube_sides_ != 16) {
        spdlog::warn(
            "[GCode Geometry] Invalid tube_sides={} (must be 4, 8, or 16), defaulting to 16",
            tube_sides_);
        tube_sides_ = 16;
    }
    spdlog::debug("[GCode Geometry] G-code tube geometry: N={} sides (elliptical cross-section)",
                  tube_sides_);
}

// Palette Management

uint8_t GeometryBuilder::add_to_color_palette(RibbonGeometry& geometry, uint32_t color_rgb) {
    auto it = geometry.color_cache->find(color_rgb);
    if (it != geometry.color_cache->end()) {
        return it->second;
    }

    constexpr size_t kPaletteCapacity = RibbonGeometry::kStripColorMask + 1;
    if (geometry.color_palette.size() >= kPaletteCapacity) {
        static bool color_warned = false;
        if (!color_warned) {
            spdlog::warn("[GCode Geometry] Color palette full ({} entries), reusing last entry",
                         kPaletteCapacity);
            color_warned = true;
        }
        return static_cast<uint8_t>(kPaletteCapacity - 1);
    }

    uint8_t index = static_cast<uint8_t>(geometry.color_palette.size());
    geometry.color_palette.push_back(color_rgb);
    (*geometry.color_cache)[color_rgb] = index;

    return index;
}

size_t first_print_layer(const ParsedGCodeFile& gcode) {
    for (size_t li = 0; li < gcode.layers.size(); ++li) {
        for (const auto& seg : gcode.layers[li].segments) {
            if (seg.is_extrusion && !is_auxiliary_geometry(seg.feature_type)) {
                return li;
            }
        }
    }
    return 0;
}

int GeometryBuilder::band_height_layers(const ToolpathSegment& seg) const {
    const size_t li = seg.layer_index;
    if (!seg.is_extrusion || li < band_first_layer_) {
        return 0;
    }
    const bool band_layer = (li - band_first_layer_) % static_cast<size_t>(band_layers_) == 0;
    if (band_layer && is_band_shell_feature(seg.feature_type)) {
        // The last band stops at the model's last printed layer rather than
        // standing above its top skin.
        const size_t to_top = band_last_layer_ >= li ? band_last_layer_ - li + 1 : 1;
        return static_cast<int>(std::min(static_cast<size_t>(band_layers_), to_top));
    }
    if (li == band_first_layer_) {
        return 1;
    }
    if (is_surface_feature(seg.feature_type) && (band_layer || band_surfaces_every_layer_)) {
        return 1;
    }
    return 0;
}

RibbonGeometry GeometryBuilder::build(const ParsedGCodeFile& gcode,
                                      const SimplificationOptions& options,
                                      const std::function<bool()>& should_cancel) {
    current_gcode_ = &gcode;
    const auto cancelled = [&should_cancel] { return should_cancel && should_cancel(); };

    auto build_start = std::chrono::high_resolution_clock::now();

    RibbonGeometry geometry;
    stats_ = {};
    budget_exceeded_ = false;

    if (budget_tube_sides_ > 0) {
        tube_sides_ = budget_tube_sides_;
        spdlog::debug("[GCode::Builder] Budget override: tube_sides={}", tube_sides_);
    }

    SimplificationOptions validated_opts = options;
    validated_opts.validate();

    spdlog::debug("[GCode::Builder] Config: layer_height={:.3f}mm, extrusion_width={:.3f}mm, "
                  "tube_sides={}, tolerance={:.3f}mm",
                  layer_height_mm_, extrusion_width_mm_, tube_sides_, validated_opts.tolerance_mm);

    // Calculate quantization parameters from bounding box.
    //
    // Expand to cover tube width: vertices sit off the segment centre line, so a
    // box drawn to the centre lines alone would quantize the surface out of
    // range. tube_half_diagonal() is the exact reach; kQuantBoundsSlack keeps the
    // historical margin on top of it, because under-expanding here wraps vertices
    // while over-expanding costs only grid resolution.
    const float max_tube_width = std::max(extrusion_width_mm_, travel_width_mm_);
    const float expansion_margin = tube_half_diagonal(max_tube_width) * kQuantBoundsSlack;
    AABB expanded_bbox = gcode.global_bounding_box;
    expanded_bbox.expand_by(expansion_margin);
    quant_params_.calculate_scale(expanded_bbox);

    spdlog::debug(
        "[GCode Geometry] Expanded quantization bounds by {:.1f}mm for tube width {:.1f}mm",
        expansion_margin, max_tube_width);

    // Collect all segments from all layers, stamping each with its source layer
    // index. Auxiliary geometry (start-gcode purge, prime tower) is dropped
    // here rather than drawn or budgeted: it is not part of the print, it is
    // already outside the fit bounds, and on a multi-color file the tower can
    // be a large fraction of the segment budget on low-RAM devices.
    std::vector<ToolpathSegment> all_segments;
    // Reserve for what survives the auxiliary skip below, not the raw total -
    // a tower-heavy multi-color file otherwise over-allocates by the tower's
    // whole share. Falls back to the total for a file parsed before the
    // counter existed (drawable_segments defaults to 0).
    all_segments.reserve(gcode.drawable_segments > 0 ? gcode.drawable_segments
                                                     : gcode.total_segments);
    band_first_layer_ = (band_filter_ || wall_ribbons_) ? first_print_layer(gcode) : 0;
    band_last_layer_ = gcode.layers.empty() ? 0 : gcode.layers.size() - 1;
    while (band_filter_ && band_last_layer_ > band_first_layer_) {
        const auto& segs = gcode.layers[band_last_layer_].segments;
        if (std::any_of(segs.begin(), segs.end(), [](const ToolpathSegment& seg) {
                return seg.is_extrusion && !is_auxiliary_geometry(seg.feature_type);
            })) {
            break;
        }
        --band_last_layer_;
    }
    for (size_t li = 0; li < gcode.layers.size(); ++li) {
        if (li % 64 == 0 && cancelled()) {
            spdlog::debug("[GCode::Builder] Build cancelled during collection");
            return {};
        }
        for (const auto& seg : gcode.layers[li].segments) {
            if (is_auxiliary_geometry(seg.feature_type)) {
                continue;
            }
            ToolpathSegment stamped = seg;
            stamped.layer_index = static_cast<uint16_t>(li);
            if (band_filter_ && band_height_layers(stamped) == 0) {
                continue;
            }
            all_segments.push_back(stamped);
        }
    }

    stats_.input_segments = all_segments.size();
    spdlog::debug("[GCode::Builder] Collected {} total segments from {} layers",
                  all_segments.size(), gcode.layers.size());

    size_t degenerate_count = 0;
    all_segments.erase(std::remove_if(all_segments.begin(), all_segments.end(),
                                      [&degenerate_count](const ToolpathSegment& seg) {
                                          float length = glm::distance(seg.start, seg.end);
                                          if (length < 0.0001f) {
                                              degenerate_count++;
                                              return true; // Remove this segment
                                          }
                                          return false; // Keep this segment
                                      }),
                       all_segments.end());

    if (degenerate_count > 0) {
        spdlog::debug("[GCode::Builder] Pre-filtered {} degenerate (zero-length) segments",
                      degenerate_count);
    }

    // Step 1: Simplify segments (merge collinear lines)
    std::vector<ToolpathSegment> simplified;
    if (validated_opts.enable_merging) {
        simplified = simplify_segments(all_segments, validated_opts, should_cancel);
        if (cancelled()) {
            spdlog::debug("[GCode::Builder] Build cancelled during simplification");
            return {};
        }

        // all_segments is dead from here on — release it before generating geometry so the
        // raw and simplified copies never coexist with the vertex buffer.
        const size_t raw_segment_count = all_segments.size();
        all_segments.clear();
        all_segments.shrink_to_fit();

        stats_.output_segments = simplified.size();
        stats_.simplification_ratio =
            1.0f - (static_cast<float>(simplified.size()) / raw_segment_count);

        spdlog::debug(
            "[GCode::Builder] Toolpath simplification: {} → {} segments ({:.1f}% reduction)",
            raw_segment_count, simplified.size(), stats_.simplification_ratio * 100.0f);
    } else {
        simplified = std::move(all_segments);
        stats_.output_segments = simplified.size();
        stats_.simplification_ratio = 0.0f;
        spdlog::debug("[GCode::Builder] Toolpath simplification DISABLED: using {} raw segments",
                      simplified.size());
    }

    // Step 2: Generate ribbon geometry with vertex sharing
    // Track previous segment end vertices for reuse
    std::optional<TubeCap> prev_end_cap;
    std::optional<RibbonEnd> prev_ribbon_end;
    glm::vec3 prev_end_pos{0.0f};

    // Layer tracking for ghost layer rendering. Only the first index, the last index and the
    // count are ever needed to derive the per-layer strip range, so accumulate those three
    // scalars per layer instead of retaining every strip index.
    const size_t layer_count = gcode.layers.size();
    std::vector<size_t> layer_first_strip(layer_count, 0);
    std::vector<size_t> layer_last_strip(layer_count, 0);
    std::vector<size_t> layer_strip_totals(layer_count, 0);

    geometry.max_layer_index =
        gcode.layers.empty() ? 0 : static_cast<uint16_t>(gcode.layers.size() - 1);

    geometry.layer_bboxes.resize(gcode.layers.size());

    // Whether simplified[i]'s tube carries on from the previous tube's end cap rather
    // than starting a chain with a cap of its own. The pre-size below and the
    // emission loop both ask, so the reserve counts what gets emitted.
    const auto continues_tube = [&](size_t i) {
        if (i == 0) {
            return false;
        }
        const ToolpathSegment& prev = simplified[i - 1];
        return prev.is_extrusion && !draws_as_ribbon(prev) &&
               glm::distance(simplified[i].start, prev.end) < simplified[i].width * 0.5f;
    };

    // Pre-size the output buffers so none reallocates mid-build, which would hold two
    // copies at once. A tube emits 5N vertices and (2N-2) strips, plus N and (N-2) for
    // the start cap that opens a chain. A wall ribbon emits 2 strips and at most 8
    // vertices (wall and tread, both ends). Travel moves are skipped entirely.
    //
    // Only pre-size when the projection fits the budget. A build that is going to
    // blow the budget must be allowed to grow incrementally so the progressive
    // check below aborts it after a few MB — reserving the full projection first
    // would hand the allocator the whole request up front and OOM the device
    // instead of falling back to the 2D renderer.
    {
        size_t tube_segments = 0;
        size_t tube_chains = 0;
        size_t ribbon_segments = 0;
        for (size_t i = 0; i < simplified.size(); ++i) {
            if (!simplified[i].is_extrusion) {
                continue;
            }
            if (draws_as_ribbon(simplified[i])) {
                ++ribbon_segments;
                continue;
            }
            ++tube_segments;
            if (!continues_tube(i)) {
                ++tube_chains;
            }
        }
        const size_t n = static_cast<size_t>(tube_sides_);
        const size_t vertex_count = tube_segments * 5 * n + tube_chains * n + ribbon_segments * 8;
        const size_t strip_count =
            tube_segments * (2 * n - 2) + tube_chains * (n - 2) + ribbon_segments * 2;
        const size_t projected_bytes = vertex_count * sizeof(RibbonVertex) +
                                       strip_count * sizeof(decltype(geometry.strips)::value_type) +
                                       strip_count * sizeof(uint16_t) + // strip_layer_index
                                       strip_count * sizeof(uint8_t) +  // strip_color_index
                                       // The VBOs each strip expands into, as the in-build
                                       // check counts them (drawn_memory_usage()).
                                       strip_count * GeometryBudgetManager::kUploadBytesPerStrip;

        if (budget_limit_bytes_ == 0 || projected_bytes <= budget_limit_bytes_) {
            geometry.vertices.reserve(vertex_count);
            geometry.strips.reserve(strip_count);
            geometry.strip_layer_index.reserve(strip_count);
            geometry.strip_color_index.reserve(strip_count);
        } else {
            spdlog::debug("[GCode::Builder] Skipping pre-size: projected {}MB exceeds {}MB budget",
                          projected_bytes / (1024 * 1024), budget_limit_bytes_ / (1024 * 1024));
        }
    }

    // Per-object vertex runs, for the GLES selection tag. Collected only when the
    // file carries exclude-object metadata: without it every segment's
    // object_name_index is -1, there is nothing to trace, and both tables stay
    // unallocated.
    //
    // Accumulated in STRIP space here and converted to per-layer VBO vertex offsets
    // after layer_strip_ranges is built below, because a run's offset is relative to
    // its own layer's VBO and that layer's first strip is not known until then.
    const bool collect_runs = !gcode.object_name_table.empty();
    struct PendingRun {
        uint16_t layer;
        int16_t object_index;
        size_t first_strip;
        size_t strip_count;
    };
    std::vector<PendingRun> pending_runs;
    bool runs_abandoned = false;

    size_t segments_since_budget_check = 0;

    for (size_t i = 0; i < simplified.size(); ++i) {
        const auto& segment = simplified[i];

        // Note: Degenerate segments were already filtered before simplification

        // Travel moves never reach the 3D geometry: they would roughly double
        // the segment budget for lines the 3D preview does not draw. The 2D
        // layer renderer, which can draw them, walks the parsed toolpath itself.
        if (!segment.is_extrusion) {
            continue;
        }

        // Progressive budget check
        if (budget_limit_bytes_ > 0) {
            segments_since_budget_check++;
            if (segments_since_budget_check >= GeometryBudgetManager::kCheckIntervalSegments) {
                segments_since_budget_check = 0;
                if (cancelled()) {
                    spdlog::debug("[GCode::Builder] Build cancelled during emission");
                    return {};
                }
                // The VBOs every strip so far expands into are part of what
                // this build will cost.
                size_t current_mem = geometry.drawn_memory_usage();
                float threshold = static_cast<float>(budget_limit_bytes_) *
                                  GeometryBudgetManager::kBudgetThreshold;
                if (static_cast<float>(current_mem) > threshold) {
                    spdlog::debug("[GCode::Builder] Budget exceeded: {}MB / {}MB at segment {}/{}",
                                  current_mem / (1024 * 1024), budget_limit_bytes_ / (1024 * 1024),
                                  i, simplified.size());
                    budget_exceeded_ = true;
                    break;
                }

                // System memory check (less frequent, only at CHECK_INTERVAL boundaries)
                if (i > 0 && i % GeometryBudgetManager::kSystemCheckIntervalSegments == 0) {
                    GeometryBudgetManager budget_mgr;
                    if (budget_mgr.is_system_memory_critical()) {
                        spdlog::error("[GCode::Builder] System memory critical — aborting build");
                        budget_exceeded_ = true;
                        break;
                    }
                }
            }
        }

        // Use source layer index stamped during segment collection
        uint16_t layer_idx = segment.layer_index;

        // Expand per-layer bounding box for frustum culling.
        // Include tube width: geometry extends perpendicular to the segment direction,
        // so expand by max(extrusion_width, segment.width) * 0.5 * sqrt(2).
        if (layer_idx < geometry.layer_bboxes.size()) {
            AABB& layer_bbox = geometry.layer_bboxes[layer_idx];
            const float tube_width = std::max(extrusion_width_mm_, segment.width);
            const float expansion = tube_half_diagonal(tube_width);
            glm::vec3 expand_vec(expansion, expansion, expansion);
            layer_bbox.expand(segment.start - expand_vec);
            layer_bbox.expand(segment.start + expand_vec);
            layer_bbox.expand(segment.end - expand_vec);
            layer_bbox.expand(segment.end + expand_vec);
        }

        size_t strips_before = geometry.strips.size();

        const bool as_ribbon = draws_as_ribbon(segment);
        if (as_ribbon) {
            // A ribbon continues only a ribbon of the same layer and height whose
            // end it starts exactly on (the merge tolerance, 0.01 mm): it reuses
            // those vertices. Anything else starts a new edge.
            const bool continues = prev_ribbon_end.has_value() &&
                                   glm::distance2(segment.start, prev_end_pos) < 0.0001f &&
                                   is_outer_wall(simplified[i - 1].feature_type) &&
                                   simplified[i - 1].layer_index == segment.layer_index &&
                                   (!band_filter_ || band_height_layers(simplified[i - 1]) ==
                                                         band_height_layers(segment));
            prev_ribbon_end = generate_wall_ribbon(segment, geometry, quant_params_,
                                                   continues ? prev_ribbon_end : std::nullopt);
            prev_end_cap.reset();
        } else {
            prev_ribbon_end.reset();
        }
        TubeCap end_cap =
            as_ribbon ? TubeCap{}
                      : generate_ribbon_vertices(segment, geometry, quant_params_,
                                                 continues_tube(i) ? prev_end_cap : std::nullopt);

        size_t strips_after = geometry.strips.size();
        for (size_t s = strips_before; s < strips_after; ++s) {
            geometry.strip_layer_index.push_back(layer_idx);
            if (layer_idx < layer_count) {
                if (layer_strip_totals[layer_idx] == 0) {
                    layer_first_strip[layer_idx] = s;
                }
                layer_last_strip[layer_idx] = s;
                layer_strip_totals[layer_idx]++;
            }
        }

        // Extend or open this object's run. Extends when the previous segment was
        // the same object in the same layer AND its strips end exactly where these
        // begin — layers are not guaranteed contiguous in file order, so the
        // adjacency test is on the strip indices, not on the layer alone.
        // Every extrusion of the object joins a run, whatever its feature type.
        // The runs are what render_selection_tag() draws, and the rim is derived
        // from the boundary of the tagged region rather than painted directly, so
        // leaving the interior untagged makes every infill gap and every hole read
        // as a boundary of its own. Viewed from above that is the whole failure:
        // an untagged top face leaves a perimeter ring narrower than 2 * rim_px,
        // which fuses into solid white and breaks the silhouette into fragments.
        if (collect_runs && !runs_abandoned && segment.object_name_index >= 0 &&
            strips_after > strips_before) {
            const size_t added = strips_after - strips_before;
            bool extended = false;
            if (!pending_runs.empty()) {
                PendingRun& last = pending_runs.back();
                if (last.layer == layer_idx && last.object_index == segment.object_name_index &&
                    last.first_strip + last.strip_count == strips_before) {
                    last.strip_count += added;
                    extended = true;
                }
            }
            if (!extended) {
                if (pending_runs.size() >= kMaxObjectRuns) {
                    // Past the ceiling the side table stops being cheap relative to
                    // the geometry it indexes. Drop it entirely and let the renderer
                    // behave as it does for a file without object runs.
                    spdlog::debug("[GCode::Builder] Object runs exceed {} — abandoning run "
                                  "collection (3D selection silhouette disabled for this file)",
                                  kMaxObjectRuns);
                    pending_runs.clear();
                    pending_runs.shrink_to_fit();
                    runs_abandoned = true;
                } else {
                    pending_runs.push_back(
                        {layer_idx, segment.object_name_index, strips_before, added});
                }
            }
        }

        if (as_ribbon) {
            prev_end_cap.reset();
        } else {
            prev_end_cap = end_cap;
        }
        prev_end_pos = segment.end;
    }

    release_unused(geometry.vertices);
    release_unused(geometry.strips);
    release_unused(geometry.strip_layer_index);
    release_unused(geometry.strip_color_index);

    // The palette is final; the lookup cache is build-only scratch. Drop it entirely —
    // ->clear() would keep the bucket arrays alive for the lifetime of the geometry.
    geometry.color_cache.reset();

    geometry.layer_strip_ranges.resize(gcode.layers.size(), {0, 0});
    size_t non_contiguous_layers = 0;
    for (size_t layer_idx = 0; layer_idx < layer_count; ++layer_idx) {
        size_t strip_total = layer_strip_totals[layer_idx];
        if (strip_total > 0) {
            size_t first = layer_first_strip[layer_idx];
            size_t last = layer_last_strip[layer_idx];
            size_t span = last - first + 1;

            // Contiguity check: if the span exceeds the index count, there are gaps
            if (span != strip_total) {
                non_contiguous_layers++;
                spdlog::trace("[GCode::Builder] Layer {} strips are non-contiguous: "
                              "{} indices spanning {} slots (gaps present)",
                              layer_idx, strip_total, span);
            }

            // Use the full span range (first, span) to cover all strips including gaps.
            // This may include strips from other layers in the gap, but the renderer
            // draws by layer range so this is safe for single-VBO-per-layer upload.
            geometry.layer_strip_ranges[layer_idx] = {first, span};
        }
    }
    if (non_contiguous_layers > 0) {
        spdlog::warn("[GCode::Builder] {} layers have non-contiguous strip ranges "
                     "(using span-based ranges as fallback)",
                     non_contiguous_layers);
    }

    // Convert the accumulated strip-space runs into per-layer VBO vertex ranges.
    // Each strip expands to exactly 6 vertices (expand_strips), and a layer's VBO is
    // built from layer_strip_ranges[layer], so a run's vertex offset is
    // (first_strip - layer_first_strip) * 6.
    if (collect_runs && !runs_abandoned && !pending_runs.empty()) {
        // Group by layer so layer_object_runs() can hand out a contiguous span.
        // Stable, so runs stay in ascending strip order within a layer.
        std::stable_sort(
            pending_runs.begin(), pending_runs.end(),
            [](const PendingRun& x, const PendingRun& y) { return x.layer < y.layer; });

        geometry.layer_object_run_ranges.assign(gcode.layers.size(), {0, 0});
        geometry.object_runs.reserve(pending_runs.size());

        bool overflowed = false;
        for (const PendingRun& pr : pending_runs) {
            if (pr.layer >= geometry.layer_strip_ranges.size()) {
                continue;
            }
            const auto [layer_first_strip, layer_span] = geometry.layer_strip_ranges[pr.layer];
            if (layer_span == 0 || pr.first_strip < layer_first_strip) {
                continue;
            }
            const size_t rel_strip = pr.first_strip - layer_first_strip;
            if (rel_strip + pr.strip_count > layer_span) {
                continue;
            }

            size_t offset = rel_strip * 6;
            size_t remaining = pr.strip_count * 6;
            while (remaining > 0) {
                // Split rather than truncate: vertex_count is uint16, and
                // kMaxRunVertices keeps every piece strip-aligned.
                const size_t chunk = std::min<size_t>(remaining, kMaxRunVertices);
                if (geometry.object_runs.size() >= kMaxObjectRuns) {
                    overflowed = true;
                    break;
                }
                auto& range = geometry.layer_object_run_ranges[pr.layer];
                if (range.second == 0) {
                    range.first = static_cast<uint32_t>(geometry.object_runs.size());
                }
                range.second++;
                geometry.object_runs.push_back(
                    {static_cast<uint32_t>(offset), static_cast<uint16_t>(chunk), pr.object_index});
                offset += chunk;
                remaining -= chunk;
            }
            if (overflowed) {
                break;
            }
        }

        if (overflowed || geometry.object_runs.empty()) {
            if (overflowed) {
                spdlog::debug("[GCode::Builder] Object runs exceed {} after splitting — "
                              "abandoning run collection",
                              kMaxObjectRuns);
            }
            geometry.object_runs.clear();
            geometry.object_runs.shrink_to_fit();
            geometry.layer_object_run_ranges.clear();
            geometry.layer_object_run_ranges.shrink_to_fit();
        } else {
            geometry.object_runs.shrink_to_fit();
            spdlog::debug("[GCode::Builder] Recorded {} object runs across {} layers ({} bytes)",
                          geometry.object_runs.size(), geometry.layer_object_run_ranges.size(),
                          geometry.object_runs.size() * sizeof(ObjectRun) +
                              geometry.layer_object_run_ranges.size() *
                                  sizeof(std::pair<uint32_t, uint32_t>));
        }
    }

    geometry.quantization = quant_params_;

    geometry.layer_height_mm = layer_height_mm_;
    // Same ratio a one-layer tube's corner normals carry.
    geometry.band_layer_tilt = (band_filter_ && band_layers_ > 1 && layer_height_mm_ > 0.0f)
                                   ? bead_tilt_ratio(extrusion_width_mm_, layer_height_mm_)
                                   : 0.0f;
    // The per-layer shading counts layers from the first printed layer's top,
    // which need not sit at a whole number of layer heights.
    geometry.layer_phase_origin_z =
        band_first_layer_ < gcode.layers.size() ? gcode.layers[band_first_layer_].z_height : 0.0f;

    stats_.vertices_generated = geometry.vertices.size();
    // Each TriangleStrip has 4 indices forming 2 triangles
    stats_.triangles_generated = geometry.strips.size() * 2;
    stats_.memory_bytes = geometry.memory_usage();

    stats_.log();

    geometry.validate();

    auto build_end = std::chrono::high_resolution_clock::now();
    auto build_duration =
        std::chrono::duration_cast<std::chrono::milliseconds>(build_end - build_start);
    spdlog::debug("[GCode::Builder] Geometry build completed in {:.3f} seconds",
                  build_duration.count() / 1000.0);

    return geometry;
}

// Segment Simplification

std::vector<ToolpathSegment>
GeometryBuilder::simplify_segments(const std::vector<ToolpathSegment>& segments,
                                   const SimplificationOptions& options,
                                   const std::function<bool()>& should_cancel) {
    if (segments.empty()) {
        return {};
    }

    std::vector<ToolpathSegment> simplified;
    simplified.reserve(segments.size()); // Upper bound

    ToolpathSegment current = segments[0];

    for (size_t i = 1; i < segments.size(); ++i) {
        if ((i % 4096) == 0 && should_cancel && should_cancel()) {
            return {};
        }
        const auto& next = segments[i];

        // Can only merge segments if:
        // 1. Same move type (both extrusion or both travel)
        // 2. Same layer (segments in different layers must NEVER be merged)
        // 3. Endpoints connect (current.end ≈ next.start)
        // 4. Same object (for per-object highlighting)
        // 5. Collinear within tolerance

        bool same_type = (current.is_extrusion == next.is_extrusion);
        bool same_layer = (current.layer_index == next.layer_index);
        bool endpoints_connect = glm::distance2(current.end, next.start) < 0.0001f;
        bool same_object = (current.object_name_index == next.object_name_index);
        bool same_width = (std::abs(current.width - next.width) < 0.001f);
        // A band-tall shell and a one-layer skin must not become one tube.
        bool same_height = !band_filter_ || band_height_layers(current) == band_height_layers(next);

        if (same_type && same_layer && endpoints_connect && same_object && same_width &&
            same_height) {
            // Direction check: prevent merging segments with significantly different directions.
            // This preserves zigzag fill patterns where perpendicular distance is small but
            // the direction changes sharply (e.g., 90-degree turns in solid infill).
            glm::vec3 merged_dir = next.end - current.start;
            glm::vec3 candidate_dir = next.end - next.start;
            float merged_len2 = glm::length2(merged_dir);
            float candidate_len2 = glm::length2(candidate_dir);

            bool direction_ok = true;
            if (merged_len2 > 1e-8f && candidate_len2 > 1e-8f) {
                glm::vec3 d1 = merged_dir / std::sqrt(merged_len2);
                glm::vec3 d2 = candidate_dir / std::sqrt(candidate_len2);
                float dot = glm::dot(d1, d2);
                dot = std::max(-1.0f, std::min(1.0f, dot)); // Clamp for acos safety
                float angle_deg = glm::degrees(std::acos(dot));
                direction_ok = (angle_deg <= options.max_direction_change_deg);
            }

            if (direction_ok) {
                bool collinear =
                    are_collinear(current.start, current.end, next.end, options.tolerance_mm);

                if (collinear) {
                    current.end = next.end;
                    current.extrusion_amount += next.extrusion_amount;
                    continue; // Skip adding next to simplified list
                }
            }
        }

        simplified.push_back(current);
        current = next;
    }

    simplified.push_back(current);

    // The reserve above is a worst-case upper bound; give back the unused tail.
    simplified.shrink_to_fit();

    return simplified;
}

bool GeometryBuilder::are_collinear(const glm::vec3& p1, const glm::vec3& p2, const glm::vec3& p3,
                                    float tolerance) const {
    glm::vec3 v1 = p2 - p1;

    glm::vec3 v2 = p3 - p1;

    // If either vector is nearly zero-length, points are effectively same point
    float len1_sq = glm::length2(v1);
    float len2_sq = glm::length2(v2);

    if (len1_sq < 1e-8f || len2_sq < 1e-8f) {
        return true; // Degenerate case - treat as collinear
    }

    // Cross product gives vector perpendicular to both v1 and v2
    // If v1 and v2 are collinear, cross product magnitude will be zero
    glm::vec3 cross = glm::cross(v1, v2);
    float cross_mag = glm::length(cross);

    // Distance from p3 to line defined by p1-p2 is:
    // distance = |cross(v1, v2)| / |v1|
    float distance = cross_mag / std::sqrt(len1_sq);

    return distance <= tolerance;
}

// Ribbon Geometry Generation

GeometryBuilder::TubeCap
GeometryBuilder::generate_ribbon_vertices(const ToolpathSegment& segment, RibbonGeometry& geometry,
                                          const QuantizationParams& quant,
                                          std::optional<TubeCap> prev_start_cap) {
    const int N = tube_sides_;

    float width;
    if (segment.is_extrusion && segment.width >= 0.1f && segment.width <= 2.0f) {
        width = segment.width;
    } else {
        width = segment.is_extrusion ? extrusion_width_mm_ : travel_width_mm_;
    }
    width = width * kTubeWidthMargin;

    const float half_width = width * 0.5f;
    // A band tube is band_layers_ layer heights tall; every other tube one.
    const int height_layers = band_filter_ ? band_height_layers(segment) : 1;
    const float half_height = layer_height_mm_ * 0.5f * static_cast<float>(height_layers);

    const glm::vec3 dir = glm::normalize(segment.end - segment.start);
    const glm::vec3 up(0.0f, 0.0f, 1.0f);
    glm::vec3 right = glm::cross(dir, up);

    if (glm::length2(right) < 1e-6f) {
        right = glm::vec3(1.0f, 0.0f, 0.0f);
    } else {
        right = glm::normalize(right);
    }

    // OrcaSlicer: up = right.cross(dir), NOT cross(dir, up)!
    const glm::vec3 perp_up = glm::normalize(glm::cross(right, dir));

    uint32_t rgb = compute_segment_color(segment);

    uint8_t color_idx = add_to_color_palette(geometry, rgb);

    // Record tool → palette index mapping for per-tool recoloring (AMS overrides)
    if (segment.tool_index >= 0) {
        auto tool_idx = static_cast<uint8_t>(segment.tool_index);
        geometry.tool_palette_map[tool_idx] = color_idx;
    }

    std::vector<uint8_t> face_colors(static_cast<size_t>(N), color_idx);

    if (debug_face_colors_) {
        constexpr uint32_t kDebugColors[] = {
            debug_colors::TOP,    // Red
            debug_colors::RIGHT,  // Yellow
            debug_colors::BOTTOM, // Blue
            debug_colors::LEFT    // Green
        };

        for (int i = 0; i < N; i++) {
            uint32_t color = kDebugColors[i % 4];
            face_colors[static_cast<size_t>(i)] = add_to_color_palette(geometry, color);
        }

        static bool logged_once = false;
        if (!logged_once) {
            spdlog::debug("[GCode Geometry] DEBUG FACE COLORS ACTIVE: N={} faces, colors cycle "
                          "through Red/Yellow/Blue/Green",
                          N);
            logged_once = true;
        }
    }

    // OrcaSlicer approach: Apply vertical offset to BOTH prev and curr positions
    // This makes the TOP edge sit at the path Z-coordinate. The offset is
    // -lh/2 for a single-layer tube (top edge at path Z, bottom one layer
    // down); a band tube rises a further (n-1)*lh/2 so band k spans layers
    // k..k+n-1 and consecutive bands touch with no gap between them.
    const float centre_offset =
        layer_height_mm_ * 0.5f * (static_cast<float>(height_layers) - 2.0f);
    const glm::vec3 prev_pos = segment.start + centre_offset * perp_up;
    const glm::vec3 curr_pos = segment.end + centre_offset * perp_up;

    std::vector<glm::vec3> vertex_offsets(static_cast<size_t>(N));

    if (N == 4) {
        // Rectangle cross-section: flat top/bottom/sides with full width coverage.
        // Adjacent extrusion lines tile seamlessly (no gaps between solid fill lines).
        // Order: top-right, top-left, bottom-left, bottom-right
        vertex_offsets[0] = +half_width * right + half_height * perp_up;
        vertex_offsets[1] = -half_width * right + half_height * perp_up;
        vertex_offsets[2] = -half_width * right - half_height * perp_up;
        vertex_offsets[3] = +half_width * right - half_height * perp_up;
    } else {
        // Higher N: elliptical cross-section via parametric angle
        const float angle_step = 2.0f * static_cast<float>(M_PI) / N;
        for (int i = 0; i < N; i++) {
            float angle = i * angle_step;
            vertex_offsets[static_cast<size_t>(i)] =
                half_width * std::cos(angle) * right + half_height * std::sin(angle) * perp_up;
        }
    }

    // Smooth per-vertex normals: the gradient of the ellipse through the half
    // axes, which is the surface normal there. A bead is far wider than tall,
    // so the direction out from its centre would tilt the top surface near
    // flat and shade the seams between lines black.
    const float inv_w2 = 1.0f / (half_width * half_width);
    const float inv_h2 = 1.0f / (half_height * half_height);
    std::vector<glm::vec3> vertex_normals(static_cast<size_t>(N));
    for (int i = 0; i < N; i++) {
        const glm::vec3& offset = vertex_offsets[static_cast<size_t>(i)];
        const glm::vec3 gradient =
            glm::dot(offset, right) * inv_w2 * right + glm::dot(offset, perp_up) * inv_h2 * perp_up;
        const float len = glm::length(gradient);
        vertex_normals[static_cast<size_t>(i)] =
            len > 1e-6f ? gradient / len : glm::vec3(0.0f, 0.0f, 1.0f);
    }

    // Octahedral-encode the per-vertex normals once per segment. RibbonVertex stores
    // the GPU-ready encoding directly, so expansion never has to re-encode.
    std::vector<std::array<int8_t, 2>> vertex_normals_enc(static_cast<size_t>(N));
    for (int i = 0; i < N; i++) {
        PackedVertex::encode_normal(vertex_normals[static_cast<size_t>(i)],
                                    vertex_normals_enc[static_cast<size_t>(i)].data());
    }

    // Both caps face backward along the segment (-dir).
    std::array<int8_t, 2> cap_normal_enc{};
    PackedVertex::encode_normal(-dir, cap_normal_enc.data());

    uint32_t idx_start = static_cast<uint32_t>(geometry.vertices.size());
    bool is_first_segment = !prev_start_cap.has_value();

    // Outer walls carry the rim light that outlines a dark part; the flanks of
    // lines inside a surface would alias it into streaks.
    if (!debug_face_colors_ && is_outer_wall(segment.feature_type)) {
        for (auto& fc : face_colors) {
            fc |= RibbonGeometry::kOuterWallStripFlag;
        }
    }

    // Declared out here because the start-cap *strips* below need the same color.
    uint8_t start_cap_color_idx = 0;

    // START CAP VERTICES (first segment only)
    if (is_first_segment) {
        start_cap_color_idx = debug_face_colors_
                                  ? add_to_color_palette(geometry, debug_colors::kStartCap)
                                  : face_colors[0];

        for (int i = 0; i < N; i++) {
            glm::vec3 pos = prev_pos + vertex_offsets[static_cast<size_t>(i)];
            geometry.vertices.push_back({
                quant.quantize_vec3(pos),
                {cap_normal_enc[0], cap_normal_enc[1]} // Axial normal pointing backward
            });
        }
        idx_start += static_cast<uint32_t>(N);
    }

    // PREV SIDE FACE VERTICES
    // Generate 2N prev vertices (2 vertices per face, N faces)
    // Each face connects vertex (i+1)%N to vertex i (going backwards around circle for correct
    // winding). Per-vertex radial normals for smooth shading.
    for (int i = 0; i < N; i++) {
        int next_i = (i + 1) % N;
        glm::vec3 pos_v1 =
            prev_pos + vertex_offsets[static_cast<size_t>(next_i)]; // REVERSED: next_i first
        glm::vec3 pos_v2 = prev_pos + vertex_offsets[static_cast<size_t>(i)]; // then i
        const auto& n_v1 = vertex_normals_enc[static_cast<size_t>(next_i)];
        const auto& n_v2 = vertex_normals_enc[static_cast<size_t>(i)];

        geometry.vertices.push_back({quant.quantize_vec3(pos_v1), {n_v1[0], n_v1[1]}});
        geometry.vertices.push_back({quant.quantize_vec3(pos_v2), {n_v2[0], n_v2[1]}});
    }
    idx_start += static_cast<uint32_t>(2 * N);

    // CURR SIDE FACE VERTICES
    // Generate 2N curr vertices (2 vertices per face, N faces)
    // Each face connects vertex (i+1)%N to vertex i (going backwards around circle for correct
    // winding). Per-vertex radial normals for smooth shading.
    for (int i = 0; i < N; i++) {
        int next_i = (i + 1) % N;
        glm::vec3 pos_v1 =
            curr_pos + vertex_offsets[static_cast<size_t>(next_i)]; // REVERSED: next_i first
        glm::vec3 pos_v2 = curr_pos + vertex_offsets[static_cast<size_t>(i)]; // then i
        const auto& n_v1 = vertex_normals_enc[static_cast<size_t>(next_i)];
        const auto& n_v2 = vertex_normals_enc[static_cast<size_t>(i)];

        geometry.vertices.push_back({quant.quantize_vec3(pos_v1), {n_v1[0], n_v1[1]}});
        geometry.vertices.push_back({quant.quantize_vec3(pos_v2), {n_v2[0], n_v2[1]}});
    }
    idx_start += static_cast<uint32_t>(2 * N);

    // END CAP TRACKING
    // Track end cap edge positions (first vertex of each face in curr ring)
    TubeCap end_cap(static_cast<size_t>(N));
    uint32_t end_cap_base = idx_start - static_cast<uint32_t>(2 * N);
    for (int i = 0; i < N; i++) {
        end_cap[static_cast<size_t>(i)] = end_cap_base + static_cast<uint32_t>(2 * i);
    }

    // Triangle strips for the N-sided tube

    uint32_t base, start_cap_base = 0, prev_faces_base, curr_faces_base;

    if (is_first_segment) {
        // First segment: N (start cap) + 2N (prev) + 2N (curr) = 5N vertices
        base = idx_start - static_cast<uint32_t>(5 * N);
        start_cap_base = base;
        prev_faces_base = base + static_cast<uint32_t>(N);
        curr_faces_base = base + static_cast<uint32_t>(N + 2 * N);
    } else {
        // Subsequent: 2N (prev) + 2N (curr) = 4N vertices
        base = idx_start - static_cast<uint32_t>(4 * N);
        prev_faces_base = base;
        curr_faces_base = base + static_cast<uint32_t>(2 * N);
    }

    // Generate N side face strips (one strip per face)
    // Each face connects vertex i to vertex (i+1)%N
    //
    // Every strips.push_back() below MUST be matched by a strip_color_index.push_back()
    // — the two vectors are parallel and expand_strips() indexes them together.
    for (int i = 0; i < N; i++) {
        geometry.strips.push_back({
            prev_faces_base + static_cast<uint32_t>(2 * i),     // prev ring, vertex i
            prev_faces_base + static_cast<uint32_t>(2 * i + 1), // prev ring, vertex i+1
            curr_faces_base + static_cast<uint32_t>(2 * i),     // curr ring, vertex i
            curr_faces_base + static_cast<uint32_t>(2 * i + 1)  // curr ring, vertex i+1
        });
        geometry.strip_color_index.push_back(face_colors[static_cast<size_t>(i)]);
    }

    // Start cap (first segment only) - Triangle fan encoded as 4-vertex strips
    if (is_first_segment) {
        // For N=4: Creates 2 triangles (N-2)
        // For N=8: Creates 6 triangles (N-2)
        // For N=16: Creates 14 triangles (N-2)
        // Triangle fan: v0 is center, connects to all edges
        for (int i = 1; i < N - 1; i++) {
            geometry.strips.push_back({
                start_cap_base,                                // v0 (fan center)
                start_cap_base + static_cast<uint32_t>(i),     // vi (current edge)
                start_cap_base + static_cast<uint32_t>(i + 1), // vi+1 (next edge)
                start_cap_base + static_cast<uint32_t>(i + 1)  // Duplicate (degenerate triangle)
            });
            geometry.strip_color_index.push_back(start_cap_color_idx);
        }
    }

    // END CAP VERTICES
    // Create N new vertices at the SAME POSITIONS as end_cap vertices but with axial normals
    uint8_t end_cap_color_idx =
        debug_face_colors_ ? add_to_color_palette(geometry, debug_colors::kEndCap) : face_colors[0];

    uint32_t idx_end_cap_start = idx_start;

    for (int i = 0; i < N; i++) {
        uint32_t src_idx = end_cap[static_cast<size_t>(i)];
        if (src_idx >= geometry.vertices.size()) {
            spdlog::error("[GCode Geometry] End cap vertex index {} out of bounds (size={})",
                          src_idx, geometry.vertices.size());
            continue;
        }
        geometry.vertices.push_back(
            {geometry.vertices[src_idx].position, {cap_normal_enc[0], cap_normal_enc[1]}});
    }
    idx_start += static_cast<uint32_t>(N);

    // END CAP STRIPS
    // Triangle fan with REVERSED winding (CW instead of CCW) for opposite-facing cap
    for (int i = 1; i < N - 1; i++) {
        geometry.strips.push_back({
            idx_end_cap_start,                                    // v0 (fan center)
            idx_end_cap_start + static_cast<uint32_t>(N - i),     // vN-i (reverse order)
            idx_end_cap_start + static_cast<uint32_t>(N - i - 1), // vN-i-1
            idx_end_cap_start + static_cast<uint32_t>(N - i - 1)  // Duplicate (degenerate)
        });
        geometry.strip_color_index.push_back(end_cap_color_idx);
    }

    // TRIANGLE COUNT VALIDATION
    // Side faces: 2 triangles per face, N faces
    // Start cap: N-2 triangles (triangle fan)
    // End cap: N-2 triangles (triangle fan)
    int side_triangles = 2 * N;
    int start_cap_triangles = is_first_segment ? (N - 2) : 0;
    int end_cap_triangles = N - 2;
    int triangle_count = side_triangles + start_cap_triangles + end_cap_triangles;

    // Formula validation:
    // First segment: 2N + (N-2) + (N-2) = 4N - 4
    // Subsequent: 2N + (N-2) = 3N - 2
    if (segment.is_extrusion) {
        geometry.extrusion_triangle_count += static_cast<size_t>(triangle_count);
    } else {
        geometry.travel_triangle_count += static_cast<size_t>(triangle_count);
    }

    return end_cap;
}

bool GeometryBuilder::draws_as_ribbon(const ToolpathSegment& segment) const {
    // The first print layer keeps its tubes, like every skin: it is the
    // model's footprint, seen from above.
    return wall_ribbons_ && is_outer_wall(segment.feature_type) &&
           segment.layer_index != band_first_layer_;
}

GeometryBuilder::RibbonEnd GeometryBuilder::generate_wall_ribbon(const ToolpathSegment& segment,
                                                                 RibbonGeometry& geometry,
                                                                 const QuantizationParams& quant,
                                                                 std::optional<RibbonEnd> prev) {
    const glm::vec3 up(0.0f, 0.0f, 1.0f);
    glm::vec3 along = segment.end - segment.start;
    along.z = 0.0f;
    // The side normal is horizontal. Which side of the loop is outside is not
    // decided here: slicers disagree on perimeter winding and reverse it for
    // holes, so the strip is two-sided and the shader turns the normal toward
    // the viewer. One consistent side along a path is all smoothing needs.
    glm::vec3 normal = glm::length2(along) > 1e-12f ? glm::normalize(glm::cross(along, up))
                                                    : (prev ? prev->normal : glm::vec3(1, 0, 0));

    // Same vertical extent as a tube: the top edge sits at the path Z, a band
    // rises n - 1 layers above it, and the bottom is one layer below.
    const int height_layers = band_filter_ ? band_height_layers(segment) : 1;
    const float top_offset = layer_height_mm_ * static_cast<float>(height_layers - 1);
    const float bottom_offset = -layer_height_mm_;
    // The tread is as wide as the bead, as a tube is.
    const float width =
        (segment.width >= 0.1f && segment.width <= 2.0f) ? segment.width : extrusion_width_mm_;
    const glm::vec3 half_tread = normal * (width * 0.5f);

    auto push_vertex = [&](const glm::vec3& pos, const glm::vec3& n) {
        std::array<int8_t, 2> enc{};
        PackedVertex::encode_normal(n, enc.data());
        geometry.vertices.push_back({quant.quantize_vec3(pos), {enc[0], enc[1]}});
        return static_cast<uint32_t>(geometry.vertices.size() - 1);
    };

    // A gentle bend shares the previous segment's end edge and smooths it; a
    // corner sharper than kRibbonSmoothAngleDeg starts a new edge so it stays
    // hard, as the printed corner is.
    const float length = glm::length(along);
    const bool smooth =
        prev && prev->length <= kRibbonSmoothMaxSegmentMm && length <= kRibbonSmoothMaxSegmentMm &&
        glm::dot(prev->normal, normal) >= std::cos(glm::radians(kRibbonSmoothAngleDeg));

    uint32_t start_bottom;
    uint32_t start_top;
    uint32_t start_tread_a;
    uint32_t start_tread_b;
    // The wall strip's normals tilt the way a 4-sided tube's corners do: the
    // top edge's toward up, the bottom edge's toward down, by the gradient of
    // the bead's cross-section (half width against half height, as
    // generate_ribbon_vertices() computes it). Interpolated across the strip
    // that sweeps the normal through each layer as a tube's side does, so the
    // wall carries the same per-layer light and dark bands and the specular
    // breaks into thin highlights instead of one broad sheen. The tread is the
    // tube's top face (see below).
    const float ratio =
        bead_tilt_ratio(width, layer_height_mm_ * static_cast<float>(height_layers));
    auto tilt = [&](const glm::vec3& side, float sign) {
        return glm::normalize(side + up * (sign * ratio));
    };

    if (smooth) {
        const glm::vec3 shared = glm::normalize(prev->normal + normal);
        auto set_normal = [&](uint32_t idx, const glm::vec3& n) {
            std::array<int8_t, 2> enc{};
            PackedVertex::encode_normal(n, enc.data());
            geometry.vertices[idx].normal[0] = enc[0];
            geometry.vertices[idx].normal[1] = enc[1];
        };
        set_normal(prev->bottom, tilt(shared, -1.0f));
        set_normal(prev->top, tilt(shared, 1.0f));
        set_normal(prev->tread_a, tilt(-shared, 1.0f));
        set_normal(prev->tread_b, tilt(shared, 1.0f));
        start_bottom = prev->bottom;
        start_top = prev->top;
        start_tread_a = prev->tread_a;
        start_tread_b = prev->tread_b;
    } else {
        const glm::vec3 top = segment.start + top_offset * up;
        start_bottom = push_vertex(segment.start + bottom_offset * up, tilt(normal, -1.0f));
        start_top = push_vertex(top, tilt(normal, 1.0f));
        start_tread_a = push_vertex(top - half_tread, tilt(-normal, 1.0f));
        start_tread_b = push_vertex(top + half_tread, tilt(normal, 1.0f));
    }
    const glm::vec3 end_top_pos = segment.end + top_offset * up;
    const uint32_t end_bottom = push_vertex(segment.end + bottom_offset * up, tilt(normal, -1.0f));
    const uint32_t end_top = push_vertex(end_top_pos, tilt(normal, 1.0f));
    const uint32_t end_tread_a = push_vertex(end_top_pos - half_tread, tilt(-normal, 1.0f));
    const uint32_t end_tread_b = push_vertex(end_top_pos + half_tread, tilt(normal, 1.0f));

    const uint32_t rgb = compute_segment_color(segment);
    const uint8_t color_idx = add_to_color_palette(geometry, rgb);
    if (segment.tool_index >= 0) {
        geometry.tool_palette_map[static_cast<uint8_t>(segment.tool_index)] = color_idx;
    }
    const uint8_t strip_color =
        color_idx | RibbonGeometry::kOuterWallStripFlag | RibbonGeometry::kTwoSidedStripFlag;

    // The wall, then its tread: a flat top one bead wide along the path's top
    // edge. Without the tread, a wall that steps inward layer by layer (a
    // cone, the shoulder of a vase) shows the inside through the gaps between
    // its strips. At the preview's 45 degree view each layer's tread hides
    // most of the wall strip under it, so the tread is what a one-layer wall
    // looks like: it takes the normals of a 4-sided tube's top corners, one
    // per edge, and is one-sided so they stay apart. The sweep between them
    // is the thin per-layer hatch the tube render shows. Strip order BL, BR,
    // TL, TR (expand_strips).
    geometry.strips.push_back({start_bottom, end_bottom, start_top, end_top});
    geometry.strip_color_index.push_back(strip_color);
    geometry.strips.push_back({start_tread_a, end_tread_a, start_tread_b, end_tread_b});
    geometry.strip_color_index.push_back(color_idx | RibbonGeometry::kOuterWallStripFlag);
    geometry.extrusion_triangle_count += GeometryBudgetManager::kTrisPerSegRibbon;

    return {end_bottom, end_top, end_tread_a, end_tread_b, normal, length};
}

glm::vec3 GeometryBuilder::compute_perpendicular(const glm::vec3& direction, float width) const {
    glm::vec3 up(0.0f, 0.0f, 1.0f);

    glm::vec3 perp = glm::cross(direction, up);

    // If direction is vertical (parallel to up), cross product will be zero
    // Fall back to using X-axis as perpendicular
    if (glm::length2(perp) < 1e-6f) {
        perp = glm::vec3(1.0f, 0.0f, 0.0f);
    } else {
        perp = glm::normalize(perp);
    }

    return perp * width;
}

void GeometryBuilder::set_filament_color(const std::string& hex_color) {
    // Same parser as every other color decision: it owns the '#'/0x prefixes,
    // the accepted digit counts, and the #RRGGBBAA alpha drop. An unusable color
    // keeps the current one rather than painting the model black.
    uint32_t rgb = 0;
    if (!helix::parse_hex_color(hex_color.c_str(), rgb)) {
        spdlog::warn("[GCode Geometry] Unusable filament color '{}' - keeping current", hex_color);
        return;
    }

    set_filament_rgb(rgb);
}

void GeometryBuilder::set_filament_rgb(uint32_t rgb) {
    filament_r_ = (rgb >> 16) & 0xFF;
    filament_g_ = (rgb >> 8) & 0xFF;
    filament_b_ = rgb & 0xFF;

    spdlog::debug("[GCode Geometry] Filament color set to #{:02X}{:02X}{:02X} (R={}, G={}, B={})",
                  filament_r_, filament_g_, filament_b_, filament_r_, filament_g_, filament_b_);
}

uint32_t GeometryBuilder::parse_hex_color(const std::string& hex_color) const {
    auto parsed = helix::parse_hex_color(hex_color);
    return parsed.value_or(0x808080); // Default gray for invalid input
}

uint32_t GeometryBuilder::compute_segment_color(const ToolpathSegment& segment) const {
    // Priority 1: Tool-specific color from palette (multi-color prints)
    if (!tool_color_palette_.empty() && segment.tool_index >= 0 &&
        segment.tool_index < static_cast<int>(tool_color_palette_.size())) {
        const std::string& hex_color = tool_color_palette_[static_cast<size_t>(segment.tool_index)];
        if (!hex_color.empty()) {
            return parse_hex_color(hex_color);
        }
    }

    // Priority 2: Filament color
    return (static_cast<uint32_t>(filament_r_) << 16) | (static_cast<uint32_t>(filament_g_) << 8) |
           static_cast<uint32_t>(filament_b_);
}

} // namespace gcode
} // namespace helix
