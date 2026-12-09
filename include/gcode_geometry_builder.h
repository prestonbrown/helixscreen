// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// G-Code Geometry Builder
// Converts parsed G-code toolpath segments into optimized 3D ribbon geometry
// with coordinate quantization and segment simplification.

#pragma once

#include "gcode_parser.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace helix {
namespace gcode {

/**
 * @brief How far tube geometry can reach past a segment's own coordinates, in mm.
 *
 * A segment is stored as a centre line, but it renders as a tube of `width`. The
 * surface therefore sits half a width off the centre line, and on a diagonal that
 * offset lands in two axes at once, so the worst case along any single axis is
 * half the width times sqrt(2).
 *
 * TWO CALLERS, AND THEY DELIBERATELY DO NOT AGREE. This is the exact geometric
 * reach, and it is what the per-layer culling box wants: too small and geometry
 * pops at the frustum edge, too large and you draw offscreen tubes. The
 * quantization bounds want something bigger - see the call site - because being
 * short there does not cost fidelity, it corrupts vertices.
 */
inline constexpr float tube_half_diagonal(float width) {
    constexpr float kSqrt2 = 1.41421356f;
    return width * 0.5f * kSqrt2;
}

/**
 * @brief Extra slack on the quantization bounds, as a multiple of the geometric reach.
 *
 * Quantization maps world coordinates onto a fixed integer grid sized from these
 * bounds. A vertex outside them does not merely render slightly wrong, it wraps,
 * so the cost of over-expanding (a hair of grid resolution) and of
 * under-expanding (corrupt geometry) are nowhere near symmetric. The historical
 * value was `max_tube_width * 1.5f`, which is a little over twice the exact
 * reach; this keeps that margin rather than tightening a number that has been
 * quietly protecting every build.
 */
inline constexpr float kQuantBoundsSlack = 2.12132f; // 1.5 / (0.5 * sqrt(2))

// ============================================================================
// Quantized Vertex Representation
// ============================================================================

/**
 * @brief 16-bit quantized vertex for memory efficiency
 *
 * Stores 3D coordinates as 16-bit signed integers instead of 32-bit floats.
 * Provides 4.6 micron resolution for 300mm build volume (far exceeds
 * typical printer precision of ~50 microns).
 *
 * Memory savings: 50% reduction (12 bytes → 6 bytes per vertex)
 */
struct QuantizedVertex {
    int16_t x; ///< X coordinate in quantized units
    int16_t y; ///< Y coordinate in quantized units
    int16_t z; ///< Z coordinate in quantized units
};

/// A tube is drawn 10% wider than its bead, so neighbouring lines close up.
constexpr float kTubeWidthMargin = 1.1f;

/// How steeply a 4-sided tube's corner normals lean from its side toward its
/// top: half its drawn width over half its height. A wall ribbon's tilted
/// normals and the lit pass's per-layer band shading use the same ratio, so
/// both shade as the tube would.
constexpr float bead_tilt_ratio(float bead_width_mm, float height_mm) {
    return height_mm > 0.0f ? (bead_width_mm * kTubeWidthMargin) / height_mm : 0.0f;
}

/**
 * @brief Quantization parameters for coordinate conversion
 */
struct QuantizationParams {
    glm::vec3 min_bounds; ///< Minimum XYZ of bounding box
    glm::vec3 max_bounds; ///< Maximum XYZ of bounding box
    float scale_factor;   ///< Units per quantized step

    /**
     * @brief Calculate scale factor from bounding box
     *
     * Determines optimal quantization to fit build volume into
     * 16-bit signed integer range (-32768 to +32767).
     */
    void calculate_scale(const AABB& bbox);

    /**
     * @brief Quantize floating-point coordinate to int16_t
     */
    int16_t quantize(float value, float min_bound) const;

    /**
     * @brief Dequantize int16_t back to floating-point
     */
    float dequantize(int16_t value, float min_bound) const;

    /**
     * @brief Quantize 3D vector
     */
    QuantizedVertex quantize_vec3(const glm::vec3& v) const;

    /**
     * @brief Dequantize to 3D vector
     */
    glm::vec3 dequantize_vec3(const QuantizedVertex& qv) const;
};

// ============================================================================
// Packed Vertex Layout (for GPU upload)
// ============================================================================

/**
 * @brief Compact interleaved vertex format for GPU upload.
 *
 * Layout (12 bytes per vertex, down from 20 B float-position and an original
 * 36-byte 9-float format):
 *   position : 3 × int16 quantized ( 6 B, offset 0)  GL_SHORT, NOT normalized
 *   normal   : 2 × int8 octahedral ( 2 B, offset 6)  GL_BYTE, normalized
 *   color    : 4 × uint8 RGBA8     ( 4 B, offset 8)  GL_UNSIGNED_BYTE, normalized
 *   (no padding; stride is a multiple of 4, which GL drivers prefer)
 *
 * Positions stay int16 because the source data in RibbonVertex already is;
 * dequantizing to float on the CPU just to upload would be larger and slower
 * (on a 28 MB gcode, 3.4 GB of vertex data instead of 2.0 GB).
 *
 * Centralizes the vertex attribute layout so upload code (geometry builder)
 * and draw code (renderer) stay in sync.
 */
/// Fallback toolpath color (teal) used when a vertex's color_index has no
/// entry in the palette. Not to be confused with GCodeGLESRenderer's
/// kDefaultFilamentColor, which is the same shade as a normalized glm::vec4.
constexpr uint32_t kDefaultToolpathColor = 0x26A69A;

struct PackedVertex {
    /// Quantized position, uploaded as GL_SHORT *unnormalized* and turned back
    /// into millimetres on the GPU. Dequantization is affine
    /// (`mm = q / scale_factor + min_bounds`), so instead of a dedicated
    /// uniform the renderer folds that transform into the u_mvp and
    /// u_model_view matrices it already uploads — the shader is unaware.
    /// See GCodeGLESRenderer::dequant_matrix().
    int16_t position[3];
    int8_t normal[2]; ///< Octahedral-encoded unit normal; decode in vertex shader.
    uint8_t color[4]; ///< RGB8 plus the outer-wall flag in alpha: 255 on an outer wall's strips,
                      ///< 0 elsewhere. The shader rim-lights only where it is set.

    static constexpr size_t stride() {
        return sizeof(PackedVertex);
    }
    static constexpr size_t position_offset() {
        return offsetof(PackedVertex, position);
    }
    static constexpr size_t color_offset() {
        return offsetof(PackedVertex, color);
    }
    static constexpr size_t normal_offset() {
        return offsetof(PackedVertex, normal);
    }

    /**
     * @brief Octahedral-encode a unit-length normal into two signed bytes.
     *
     * Maps a normal on the unit sphere to two values in [-1, 1], then
     * quantizes symmetrically to [-127, 127]. The shader reverses the
     * mapping; max angular error is well under 1° which is far below
     * what Phong shading on chunky gcode tubes can show.
     */
    static void encode_normal(const glm::vec3& n, int8_t out[2]);

    /**
     * @brief Pack a 0xRRGGBB integer color into RGBA8 bytes (alpha=255).
     */
    static void encode_color(uint32_t rgb, uint8_t out[4]);
};

// ============================================================================
// Ribbon Geometry
// ============================================================================

/**
 * @brief Single ribbon segment (flat quad, 4 vertices, 2 triangles)
 *
 * Represents one extruded line segment as a flat rectangular ribbon
 * oriented horizontally (parallel to build plate). Each ribbon has:
 * - 4 vertices (bottom-left, bottom-right, top-left, top-right)
 * - 2 triangles sharing the diagonal edge
 * - Horizontal normal (0, 0, 1) for lighting
 *
 * 8 bytes per vertex: quantized position plus an octahedral-encoded normal.
 *
 * The normal is stored in the same encoding the GPU consumes (see
 * PackedVertex::normal), so expansion is a 2-byte copy rather than a palette
 * lookup + encode. Color is NOT stored per-vertex — it is constant across every
 * vertex of a strip, so it lives in RibbonGeometry::strip_color_index. Keeping it
 * here would pad the struct back to 10 bytes for no benefit.
 */
struct RibbonVertex {
    QuantizedVertex position; ///< Quantized 3D position (6 bytes)
    int8_t normal[2];         ///< Octahedral-encoded unit normal (2 bytes)
};

/**
 * @brief Triangle indices (uses vertex sharing between adjacent ribbons)
 * Uses uint32_t to support large models (>65k vertices)
 */
using TriangleIndices = std::array<uint32_t, 3>;

/**
 * @brief Triangle strip (4 indices for rectangular face: 2 triangles)
 * Order: [bottom-left, bottom-right, top-left, top-right]
 * Renders as: Triangle 1 (BL-BR-TL), Triangle 2 (BR-TL-TR) with strip winding
 */
using TriangleStrip = std::array<uint32_t, 4>;

// ============================================================================
// Palette Cache Types
// ============================================================================

/// Type alias for color palette cache (O(1) lookup)
using ColorCache = std::unordered_map<uint32_t, uint8_t>;

/**
 * @brief One contiguous stretch of a layer's GPU vertices belonging to one object.
 *
 * The mesh itself carries no object identity: VBOs are grouped per LAYER, and
 * PackedVertex is 12 bytes with no room for an id. Adding one would grow every
 * vertex of every layer, on machines with 114MB of RAM, to serve a transient
 * single selection. Runs are the indirection instead — a side table that says
 * "vertices [offset, offset+count) of layer L are object N".
 *
 * Cheap because slicers emit EXCLUDE_OBJECT_START/END blocks: an object's
 * segments within one layer are already near-contiguous, so it is typically 1 to
 * 3 runs per object per layer rather than one per segment.
 *
 * @note @ref vertex_offset is relative to THAT LAYER's VBO, because each layer
 *       has its own. It is not an index into RibbonGeometry::vertices.
 */
struct ObjectRun {
    uint32_t vertex_offset; ///< First vertex within the layer's VBO
    uint16_t vertex_count;  ///< Always a multiple of 6 (a strip expands to 6 vertices)
    int16_t object_index;   ///< Interned; matches ToolpathSegment::object_name_index
};
static_assert(sizeof(ObjectRun) == 8, "ObjectRun must stay 8 bytes — one per object per layer");

/// Non-owning view of one layer's runs. Valid until the geometry is rebuilt or moved.
struct ObjectRunSpan {
    const ObjectRun* first = nullptr;
    size_t count = 0;

    const ObjectRun* begin() const {
        return first;
    }
    const ObjectRun* end() const {
        return first + count;
    }
    bool empty() const {
        return count == 0;
    }
};

/// Hard ceiling on the run table. Past this the indirection stops being cheap
/// relative to the geometry it indexes, so run collection is abandoned entirely
/// and the renderer falls back to what it did before runs existed (brackets
/// only, no shell). 65536 runs is 512KB.
inline constexpr size_t kMaxObjectRuns = 65536;

/// Largest vertex_count that fits uint16 while staying strip-aligned
/// (6 vertices per strip). A longer stretch is split across several runs.
inline constexpr uint32_t kMaxRunVertices = 65532;

/**
 * @brief Complete ribbon geometry for rendering
 */
struct RibbonGeometry {
    std::vector<RibbonVertex> vertices;   ///< Vertex buffer (indexed)
    std::vector<TriangleIndices> indices; ///< Index buffer (triangles) - DEPRECATED, use strips
    std::vector<TriangleStrip> strips;    ///< Index buffer (triangle strips) - OPTIMIZED

    /// Color palette index per strip (parallel to `strips`, MUST stay the same size).
    /// A strip is exactly one tube face (or one cap fan quad), and every vertex of a
    /// face carries the same color in both normal and debug_face_colors modes — so a
    /// per-strip index is exact and keeps RibbonVertex at 8 bytes.
    std::vector<uint8_t> strip_color_index;

    // Palette-based compression (colors stored once, indexed per strip)
    std::vector<uint32_t> color_palette; ///< Unique colors in RGB format (max kStripColorMask + 1)

    /// Maps tool_index → color_palette index. Allows recoloring VBOs by tool
    /// (e.g., AMS slot colors) without rebuilding geometry.
    std::unordered_map<uint8_t, uint8_t> tool_palette_map;

    // Layer tracking for two-pass ghost layer rendering
    std::vector<uint16_t> strip_layer_index; ///< Layer index per strip (parallel to strips vector)
    /// Layer strip ranges: [layer_idx] -> (first_strip_idx, strip_count)
    std::vector<std::pair<size_t, size_t>> layer_strip_ranges;
    uint16_t max_layer_index{0}; ///< Maximum layer index in geometry

    // Per-layer bounding boxes for frustum culling (indexed by layer)
    std::vector<AABB> layer_bboxes; ///< AABB per layer for frustum culling

    /// Per-object vertex runs, flat and grouped by layer. Empty when the file has
    /// no exclude-object metadata, or when the kMaxObjectRuns guard tripped.
    std::vector<ObjectRun> object_runs;

    /// [layer_idx] -> (first index into object_runs, run count). Empty whenever
    /// object_runs is empty, so a file without exclude-object metadata allocates
    /// nothing at all for either table.
    std::vector<std::pair<uint32_t, uint32_t>> layer_object_run_ranges;

    // Palette lookup cache (O(1) lookup instead of O(N) linear search)
    std::unique_ptr<ColorCache> color_cache; ///< Cache for color palette lookups

    size_t extrusion_triangle_count; ///< Triangles for extrusion moves
    size_t travel_triangle_count;    ///< Triangles for travel moves
    QuantizationParams quantization; ///< Quantization params for dequantization
    float layer_height_mm{0.2f};     ///< Layer height for Z-offset calculations during LOD
    /// How far the lit pass tilts a band-tall wall's normal up toward the
    /// crown of each printed layer it stands for, as the top of a one-layer
    /// tube's side does (its bead's half width over half its layer height). A
    /// band n layers tall is one shape, tube or ribbon, so without this it
    /// shades as one fat bead with one broad highlight; with it, as n stacked
    /// layers with a thin highlight each. 0 when the build has no multi-layer
    /// bands (each layer is its own geometry).
    float band_layer_tilt{0.0f};
    /// Z of the first printed layer's top: where the per-layer band shading
    /// starts counting layers.
    float layer_phase_origin_z{0.0f};

    /// The weak-GPU moving mesh: the same file rebanded to every n-th layer,
    /// exterior features only, each band n layers tall. Null when the main
    /// build alone fits the moving budget, or when the mesh build was
    /// cancelled or failed (the renderer falls back to layer striding).
    std::unique_ptr<RibbonGeometry> moving_mesh;

    /**
     * @brief The object runs recorded for one layer.
     *
     * Returns an empty span for every layer when run collection did not happen,
     * which is what keeps the GLES shell pass a no-op on files with no
     * exclude-object metadata.
     */
    ObjectRunSpan layer_object_runs(size_t layer_index) const {
        if (layer_index >= layer_object_run_ranges.size()) {
            return {};
        }
        const auto& [first, count] = layer_object_run_ranges[layer_index];
        if (count == 0 || static_cast<size_t>(first) + count > object_runs.size()) {
            return {};
        }
        return ObjectRunSpan{object_runs.data() + first, count};
    }

    /**
     * @brief Resolve a strip's RGB color through strip_color_index + color_palette.
     *
     * Falls back to kDefaultToolpathColor when the strip has no recorded index or
     * the index is stale relative to the palette.
     */
    /// Top bit of a strip_color_index entry: the strip belongs to an outer
    /// wall. The palette stops at kStripColorMask + 1 entries so neither flag
    /// ever collides with an index.
    static constexpr uint8_t kOuterWallStripFlag = 0x80;
    /// The strip is a flat wall ribbon with no back face of its own, so it is
    /// shaded from whichever side the viewer sees.
    static constexpr uint8_t kTwoSidedStripFlag = 0x40;
    static constexpr uint8_t kStripColorMask = 0x3F;

    [[nodiscard]] bool strip_is_outer_wall(size_t strip_idx) const {
        return strip_idx < strip_color_index.size() &&
               (strip_color_index[strip_idx] & kOuterWallStripFlag) != 0;
    }
    [[nodiscard]] bool strip_is_two_sided(size_t strip_idx) const {
        return strip_idx < strip_color_index.size() &&
               (strip_color_index[strip_idx] & kTwoSidedStripFlag) != 0;
    }

    uint32_t strip_color(size_t strip_idx) const {
        if (strip_idx >= strip_color_index.size()) {
            return kDefaultToolpathColor;
        }
        uint8_t ci = strip_color_index[strip_idx] & kStripColorMask;
        if (ci >= color_palette.size()) {
            return kDefaultToolpathColor;
        }
        return color_palette[ci];
    }

    /**
     * @brief Calculate total memory usage in bytes
     */
    size_t memory_usage() const {
        size_t total =
            vertices.size() * sizeof(RibbonVertex) + indices.size() * sizeof(TriangleIndices) +
            strips.size() * sizeof(TriangleStrip) + strip_color_index.size() * sizeof(uint8_t) +
            color_palette.size() * sizeof(uint32_t) + strip_layer_index.size() * sizeof(uint16_t) +
            layer_strip_ranges.size() * sizeof(std::pair<size_t, size_t>) +
            layer_bboxes.size() * sizeof(AABB) + object_runs.size() * sizeof(ObjectRun) +
            layer_object_run_ranges.size() * sizeof(std::pair<uint32_t, uint32_t>);
        if (moving_mesh) {
            total += moving_mesh->memory_usage();
        }
        return total;
    }

    /// What this geometry holds once drawn: memory_usage() plus the VBOs the
    /// renderer expands its strips into (expand_strips: six PackedVertex each).
    /// The moving mesh is not included; ask it separately.
    size_t drawn_memory_usage() const {
        size_t own = memory_usage() - (moving_mesh ? moving_mesh->memory_usage() : 0);
        return own + strips.size() * 6 * PackedVertex::stride();
    }

    /**
     * @brief Expand a run of triangle strips into packed GPU vertices.
     *
     * Each strip becomes 6 vertices (two triangles), so @p out must have room
     * for `strip_count * 6` PackedVertex entries.
     *
     * The one strip→vertex expansion: the renderer's upload calls it per layer
     * into a reused buffer, so the expanded mesh exists only as VBOs.
     *
     * Normals come straight from the vertex (already octahedral-encoded); color
     * comes from strip_color_index[first_strip + s], one lookup per strip.
     */
    void expand_strips(size_t first_strip, size_t strip_count, PackedVertex* out) const;

    /**
     * @brief Clear all geometry data
     */
    void clear();

    /**
     * @brief Validate geometry integrity (vertex data, layer ranges, palette indices)
     *
     * Spot-checks vertex positions for NaN/Inf, verifies layer strip ranges are
     * within bounds, and checks color palette indices. Logs warnings for any
     * issues found.
     */
    void validate() const;

    /**
     * @brief Destructor - clean up cache pointers
     */
    ~RibbonGeometry();

    // Copy/move operations need special handling for cache pointers
    RibbonGeometry();
    RibbonGeometry(const RibbonGeometry&) = delete;
    RibbonGeometry& operator=(const RibbonGeometry&) = delete;
    RibbonGeometry(RibbonGeometry&& other) noexcept;
    RibbonGeometry& operator=(RibbonGeometry&& other) noexcept;
};

// ============================================================================
// Simplification Options
// ============================================================================

/**
 * @brief Segment simplification configuration
 */
struct SimplificationOptions {
    bool enable_merging = true; ///< Enable collinear segment merging
    float tolerance_mm = 0.01f; ///< Merge tolerance (mm) - only merge truly collinear segments
    float min_segment_length_mm = 0.01f; ///< Minimum segment length to keep (filter micro-segments)
    float max_direction_change_deg = 15.0f; ///< Max angle (degrees) between segments to allow merge

    /**
     * @brief Validate and clamp tolerance to safe range
     *
     * Max tolerance of 5.0mm allows very aggressive simplification for LOD
     * during interaction. For final quality rendering, use 0.01mm or less.
     */
    void validate() {
        tolerance_mm = std::max(0.001f, std::min(5.0f, tolerance_mm));
        min_segment_length_mm = std::max(0.0001f, min_segment_length_mm);
        max_direction_change_deg = std::max(1.0f, std::min(90.0f, max_direction_change_deg));
    }
};

// ============================================================================
// Geometry Builder
// ============================================================================

/**
 * @brief Index of the first layer holding a printed (non-auxiliary) extrusion
 *
 * Start-gcode purge lines can occupy a layer of their own below the model, so the moving
 * mesh counts its band stride from here, not from layer 0. 0 when nothing is printed.
 */
size_t first_print_layer(const ParsedGCodeFile& gcode);

/**
 * @brief Converts G-code toolpath segments into optimized 3D ribbon geometry
 *
 * Pipeline:
 * 1. Analyze bounding box and compute quantization parameters
 * 2. Simplify segments (merge collinear lines within tolerance)
 * 3. Generate ribbon geometry (quads from line segments)
 * 4. Assign colors (Z-height gradient or custom)
 * 5. Compute surface normals (horizontal for flat ribbons)
 * 6. Index vertices (share vertices between adjacent segments)
 */
class GeometryBuilder {
  public:
    // Default filament color (OrcaSlicer teal) - used when G-code doesn't specify color
    static constexpr const char* kDefaultFilamentColor = "#26A69A";

    GeometryBuilder();

    /**
     * @brief Build ribbon geometry from parsed G-code
     *
     * @param gcode Parsed G-code file with toolpath segments
     * @param options Simplification configuration
     * @param should_cancel Optional predicate polled between work chunks.
     *        Returning true stops the build and returns empty geometry: the
     *        viewer's build thread is joined on the UI thread when a preview
     *        is torn down mid-build, so the pass must be stoppable rather
     *        than costing a full build's wall clock.
     * @return Optimized ribbon geometry ready for 3D rendering
     */
    RibbonGeometry build(const ParsedGCodeFile& gcode, const SimplificationOptions& options,
                         const std::function<bool()>& should_cancel = {});

    /**
     * @brief Get statistics about last build operation
     */
    struct BuildStats {
        size_t input_segments;      ///< Original segment count
        size_t output_segments;     ///< Simplified segment count
        size_t vertices_generated;  ///< Total vertices
        size_t triangles_generated; ///< Total triangles
        size_t memory_bytes;        ///< Total memory used
        float simplification_ratio; ///< Segments removed (0.0 - 1.0)

        void log() const; ///< Log statistics via spdlog
    };

    const BuildStats& last_stats() const {
        return stats_;
    }

    /**
     * @brief Set ribbon width for extrusion moves (default: 0.42mm)
     */
    void set_extrusion_width(float width_mm) {
        extrusion_width_mm_ = width_mm;
    }

    /**
     * @brief Set ribbon width for travel moves (default: 0.1mm)
     */
    void set_travel_width(float width_mm) {
        travel_width_mm_ = width_mm;
    }

    /**
     * @brief Set the color of every segment the tool palette does not cover
     * @param hex_color Color in hex format (e.g., "#26A69A" or "26A69A")
     */
    void set_filament_color(const std::string& hex_color);

    /// Same as set_filament_color(), from a 0xRRGGBB value.
    void set_filament_rgb(uint32_t rgb);

    /**
     * @brief Set layer height for tube geometry (default: 0.2mm)
     * @param height_mm Layer height in millimeters
     *
     * Controls the vertical dimension of extruded tubes. Should match the actual
     * layer height from the G-code for accurate proportions.
     */
    void set_layer_height(float height_mm) {
        layer_height_mm_ = height_mm;
    }

    /**
     * @brief Band the build for the moving mesh
     * @param n Band depth in layers
     * @param surfaces_every_layer Keep skins on every layer, not only on band layers
     * @param exterior_only Filter to exterior features even at n == 1
     *
     * n > 1, or exterior_only, keeps, counting layers from first_print_layer():
     * - on every n-th layer, band shells (is_band_shell_feature), drawn n layer heights tall
     *   so consecutive bands touch with no gaps;
     * - the whole first print layer, so the model always has its bottom;
     * - horizontal skins (is_surface_feature) on band layers, or on every layer when
     *   surfaces_every_layer is set, so tops and bottoms do not read as holes.
     * Everything that is not a band shell is drawn one layer tall.
     */
    void set_band_layers(int n, bool surfaces_every_layer = true, bool exterior_only = false) {
        band_layers_ = n < 1 ? 1 : n;
        band_surfaces_every_layer_ = surfaces_every_layer;
        band_filter_ = exterior_only || band_layers_ > 1;
    }

    /**
     * @brief Draw outer walls as flat wall ribbons instead of tubes
     *
     * Each outer-wall path becomes a vertical strip, one layer tall or band-tall
     * when banded, with a flat tread one bead wide on its top edge:
     * kTrisPerSegRibbon triangles a segment where a 4-sided tube
     * takes about kTrisPerSegN4. A wall seen at fit zoom is a surface, not a
     * bead, so the strip reads the same while the GPU draws a fraction of it.
     * Every other feature stays a tube.
     */
    void set_wall_ribbons(bool enable) {
        wall_ribbons_ = enable;
    }

    /**
     * @brief Enable/disable per-face debug coloring
     * @param enable true to assign distinct colors to each face for debugging
     *
     * When enabled, renders each face of the tube in a different bright color:
     * - Top face: Red (#FF0000)
     * - Bottom face: Blue (#0000FF)
     * - Left face: Green (#00FF00)
     * - Right face: Yellow (#FFFF00)
     * - Start end cap: Magenta (#FF00FF)
     * - End end cap: Cyan (#00FFFF)
     *
     * This overrides normal color computation and is useful for debugging
     * face orientation, winding order, and geometry issues.
     */
    void set_debug_face_colors(bool enable) {
        debug_face_colors_ = enable;
    }

    /// Set tube_sides override from budget manager (0 = use config default)
    void set_budget_tube_sides(int sides) {
        budget_tube_sides_ = sides;
    }

    /// Set memory ceiling for progressive budget checking (0 = unlimited)
    void set_budget_limit(size_t bytes) {
        budget_limit_bytes_ = bytes;
    }

    /// Whether the last build was aborted due to budget exceeded
    bool was_budget_exceeded() const {
        return budget_exceeded_;
    }

    /**
     * @brief Set tool color palette for multi-color prints
     * @param palette Vector of hex color strings (e.g., ["#ED1C24", "#00C1AE"])
     *
     * When set, colors will be assigned based on segment tool_index instead of
     * Z-height gradient. Empty palette disables multi-color mode.
     */
    void set_tool_color_palette(const std::vector<std::string>& palette) {
        tool_color_palette_ = palette;
    }

  private:
    // Palette management
    uint8_t add_to_color_palette(RibbonGeometry& geometry, uint32_t color_rgb);

    // Simplification pipeline
    std::vector<ToolpathSegment> simplify_segments(const std::vector<ToolpathSegment>& segments,
                                                   const SimplificationOptions& options,
                                                   const std::function<bool()>& should_cancel);

    bool are_collinear(const glm::vec3& p1, const glm::vec3& p2, const glm::vec3& p3,
                       float tolerance) const;

    // Tube cross-section vertex indices (4 vertices: one per face)
    // OrcaSlicer approach - Order: [up, right, down, left]
    using TubeCap = std::vector<uint32_t>; // Size determined at runtime (4, 8, or 16)

    // Geometry generation with vertex sharing (OrcaSlicer approach)
    // prev_start_cap: Optional 4 vertex indices from previous segment's end cap (for reuse)
    // Returns: 4 vertex indices of this segment's end cap (for next segment to reuse)
    TubeCap generate_ribbon_vertices(const ToolpathSegment& segment, RibbonGeometry& geometry,
                                     const QuantizationParams& quant,
                                     std::optional<TubeCap> prev_start_cap = std::nullopt);

    /// The end edge of the last wall ribbon: its bottom and top vertices and the
    /// side normal they carry, for the next connected segment to continue from.
    struct RibbonEnd {
        uint32_t bottom = 0;
        uint32_t top = 0;
        uint32_t tread_a = 0; ///< tread edge on the -normal side
        uint32_t tread_b = 0; ///< tread edge on the +normal side
        glm::vec3 normal{0.0f};
        float length = 0.0f; ///< XY length of the segment that ended here
    };

    /// A bend between two wall segments gentler than this is smoothed (shared
    /// edge, averaged normal); a sharper one stays a hard corner. Arcs a slicer
    /// writes as short chords turn a few degrees a segment; a square corner, or
    /// a low-poly facet edge, is meant to be seen.
    static constexpr float kRibbonSmoothAngleDeg = 30.0f;
    /// Only chords this short on both sides of a bend are smoothed. An averaged
    /// normal is interpolated along the whole segment, so on a long flat wall
    /// that ends in a slight bend it shades the entire face as if it curved: a
    /// dark or light streak across the wall at that layer.
    static constexpr float kRibbonSmoothMaxSegmentMm = 3.0f;

    /// Is this segment drawn as a wall ribbon (an outer wall above the first
    /// layer, with ribbons on)?
    bool draws_as_ribbon(const ToolpathSegment& segment) const;

    /// Emit one outer-wall segment as a wall ribbon: a vertical strip plus a
    /// flat tread one bead wide on its top edge. A segment that continues
    /// `prev` at a bend under kRibbonSmoothAngleDeg, between chords no longer than
    /// kRibbonSmoothMaxSegmentMm, shares its end edge, whose
    /// normal becomes the average of both sides so a curved wall shades
    /// smoothly.
    RibbonEnd generate_wall_ribbon(const ToolpathSegment& segment, RibbonGeometry& geometry,
                                   const QuantizationParams& quant, std::optional<RibbonEnd> prev);

    glm::vec3 compute_perpendicular(const glm::vec3& direction, float width) const;

    /**
     * @brief Parse hex color string to RGB integer
     * @param hex_color Hex color string (e.g., "#ED1C24" or "ED1C24")
     * @return RGB color as 32-bit integer (0xRRGGBB), or 0x808080 (gray) if invalid
     */
    uint32_t parse_hex_color(const std::string& hex_color) const;

    /**
     * @brief Compute color for a segment with multi-color support
     * @param segment Toolpath segment with tool_index
     * @return RGB color as 32-bit integer (0xRRGGBB): the tool's palette color
     *         when it has one, else the filament color
     */
    uint32_t compute_segment_color(const ToolpathSegment& segment) const;

    // Configuration
    float extrusion_width_mm_ = 0.42f;              ///< Default for 0.4mm nozzle
    float travel_width_mm_ = 0.1f;                  ///< Thin for travels
    float layer_height_mm_ = 0.2f;                  ///< Layer height for tube vertical dimension
    uint8_t filament_r_ = 0x26;                     ///< Filament color red component
    uint8_t filament_g_ = 0xA6;                     ///< Filament color green component
    uint8_t filament_b_ = 0x9A;                     ///< Filament color blue component
    const ParsedGCodeFile* current_gcode_{nullptr}; ///< Set during build() for name resolution
    bool debug_face_colors_ = false;                ///< Enable per-face debug coloring
    std::vector<std::string> tool_color_palette_;   ///< Hex colors per tool (multi-color prints)
    int tube_sides_ = 16;                           ///< Tube cross-section sides (valid: 4, 8, 16)
    int band_layers_ = 1;                           ///< Moving-mesh band depth
    bool band_filter_ = false;                      ///< Keep only band features (bands are on)
    bool band_surfaces_every_layer_ = true;         ///< Skins survive the band stride
    bool wall_ribbons_ = false;                     ///< Outer walls as flat strips
    size_t band_first_layer_ = 0;                   ///< first_print_layer() of the file being built
    size_t band_last_layer_ = 0;                    ///< Last layer the file prints on (bands)

    /// Kept by the moving mesh, and how tall: 0 = dropped, 1 = one layer, n = a band.
    int band_height_layers(const ToolpathSegment& seg) const;

    int budget_tube_sides_ = 0;     ///< Override tube_sides from budget (0 = use config)
    size_t budget_limit_bytes_ = 0; ///< Memory ceiling (0 = unlimited)
    bool budget_exceeded_ = false;  ///< Set to true if build aborted due to budget

    // Build statistics
    BuildStats stats_;
    QuantizationParams quant_params_;
};

} // namespace gcode
} // namespace helix
