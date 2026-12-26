// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "gcode_parser.h"
#include "gcode_pause_scan.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
namespace gcode {

/**
 * @brief Compact layer entry for streaming G-code access
 *
 * Instead of storing all segment data in memory, this stores just the
 * file byte offsets needed to load layers on-demand. Each entry is
 * 40 bytes vs ~80KB for a full layer with segment data.
 *
 * This enables viewing 10MB+ G-code files on memory-constrained devices
 * like AD5M (47MB RAM) by loading only the layers currently being viewed.
 */
struct StreamingLayerEntry {
    /// Bit flags for `flags`.
    enum Flags : uint8_t {
        /// Extrusion mode in effect at this layer's byte offset: set = M82
        /// (absolute E), clear = M83 (relative E). See
        /// GCodeParser::set_initial_extrusion_mode().
        FLAG_ABSOLUTE_EXTRUSION = 1u << 0,
    };

    uint64_t file_offset; ///< Byte offset in file where layer starts
    uint32_t byte_length; ///< Number of bytes in this layer
    float z_height;       ///< Z coordinate of this layer (mm)
    uint16_t line_count;  ///< Number of G-code lines in this layer
    /// Exclude-object in force at this layer's byte offset, as an index for
    /// GCodeLayerIndex::object_name(), or -1 for none. Slicers write the first
    /// object's EXCLUDE_OBJECT_START before the Z move that opens the layer, so
    /// it sits in the previous layer's byte range.
    int16_t start_object{-1};
    /// Head position when this layer's byte range begins. Streaming mode
    /// parses each layer with a fresh GCodeParser, so the parser must be
    /// seeded with this position — otherwise the first move of the layer
    /// is drawn from (0,0) and produces stray lines from origin in the 2D
    /// viewer.
    float start_x;
    float start_y;
    float start_z;
    /// Active ;TYPE: section at the start of this layer's byte range.
    /// Same seeding rationale as start_x/y/z and initial_tool_index — the
    /// prologue ;TYPE: comments live before file_offset, so without this
    /// the per-layer parser tags segments as Unknown and the bbox filter
    /// (auto_fit) can't exclude Custom/WipeTower from the viewport.
    FeatureType start_feature_type{FeatureType::Unknown};
    uint8_t flags; ///< Bitfield of Flags (see above)
    /// Tool active at this layer's byte offset, or -1 when no `Tn` has been seen
    /// yet at that point in the file. Same seeding rationale as start_x/y/z and
    /// start_feature_type: a tool change lives at the END of the previous
    /// layer's byte range, so a per-layer parse never sees it and tags every
    /// segment with the file's first tool instead. On a true tool changer
    /// (Snapmaker U1, which always streams) that painted the whole model in T0's
    /// filament colour.
    int16_t start_tool{-1};
    /// Running E value at this layer's byte offset. Only meaningful when
    /// FLAG_ABSOLUTE_EXTRUSION is set; relative-mode deltas do not depend on it.
    float start_e{0.0f};

    /// Check if this entry is valid (has been populated)
    bool is_valid() const {
        return byte_length > 0;
    }

    /// Extrusion mode at this layer's byte offset (true = absolute / M82).
    bool is_absolute_extrusion() const {
        return (flags & FLAG_ABSOLUTE_EXTRUSION) != 0;
    }
};

// One entry per layer is held for the whole session, so growth here is paid on
// every device: a 5M-line print indexes ~10k layers.
static_assert(sizeof(StreamingLayerEntry) == 40, "StreamingLayerEntry should stay 40 bytes");

/**
 * @brief Statistics collected during index building
 */
struct LayerIndexStats {
    size_t total_layers{0}; ///< Number of layers found
    size_t total_lines{0};  ///< Total G-code lines processed
    size_t total_bytes{0};  ///< Total file size
    /// Model Z extents, accumulated over the same extruding moves as the XY
    /// pair below so the two describe one box. Empty (min > max) if no
    /// extrusion was seen — see has_z_bounds().
    float min_z{std::numeric_limits<float>::max()};
    float max_z{std::numeric_limits<float>::lowest()};
    /// Model XY extents, accumulated over extruding moves during the index scan
    /// and filtered by is_auxiliary_geometry() exactly like the full-file
    /// parser's global_bounding_box. Empty (min > max) if no extrusion was seen.
    ///
    /// Before this existed, GCodeLayerRenderer::auto_fit() estimated XY bounds by
    /// loading three layers (first/middle/last) and unioning their segments — a
    /// guess that framed spiral-vase prints against a 3-point hull (#1127) and
    /// mis-framed any model whose widest cross-section wasn't one of the three.
    /// The scan already visits every line, so this costs nothing extra and lets
    /// auto_fit avoid loading layers altogether.
    float min_x{std::numeric_limits<float>::max()};
    float max_x{std::numeric_limits<float>::lowest()};
    float min_y{std::numeric_limits<float>::max()};
    float max_y{std::numeric_limits<float>::lowest()};
    size_t extrusion_moves{0}; ///< Count of extruding moves (real E delta > 0)
    size_t travel_moves{0};    ///< Count of G0/G1 without extrusion

    /// True when the scan accumulated at least one extruding move, i.e. min/max
    /// XY describe real geometry.
    bool has_xy_bounds() const {
        return min_x <= max_x && min_y <= max_y;
    }

    /// True when the scan accumulated at least one extruding move, i.e. min/max
    /// Z describe real geometry.
    bool has_z_bounds() const {
        return min_z <= max_z;
    }
    double build_time_ms{0.0};  ///< Time to build index
    std::string filament_color; ///< First filament color hex from metadata (palette[0]; legacy)
    std::vector<std::string>
        filament_palette; ///< All filament colors from separator-delimited metadata (';' or ',')
    int initial_tool_index{-1}; ///< First T-command seen in the file (-1 = none)
    /// Every distinct tool the file changes to, accumulated in the same single
    /// pass that finds the layer boundaries. The scan already visits every line,
    /// so this costs nothing extra — the same argument the min_x/max_x comment
    /// above makes — and it is the ONLY used-tool set available in streaming
    /// mode, where there is no ParsedGCodeFile to read tools_used_indices from.
    ///
    /// Unlike ParsedGCodeFile::tools_used_indices this does NOT inject {0} for a
    /// single-extruder file that carries only a colour palette; consumers that
    /// want that convention apply it themselves (helix::ui::gcode_viewer_get_tools_used
    /// does), matching scan_tools_used_from_file()'s documented behaviour.
    std::set<int> tools_used;
    /// Scheduled pauses (M600 / PAUSE / M601 / M0) and layer marks with their
    /// position on both progress axes, plus the axis the progress bar fills
    /// on, from the same single pass (see gcode_pause_scan.h). Empty lists for
    /// a pause-free file are the correct "no markers" answer.
    PauseScanPtr pause_scan;
};

/**
 * @brief The identity hash a layer index sidecar records for its file.
 *
 * Lowercase hex sha1 of the file's first 64 KB and its last 64 KB (the whole
 * file when shorter), as helix_gcode_reader.file_hash computes it. Empty when
 * the file cannot be read.
 */
std::string layer_index_file_hash(const std::string& path);

/**
 * @brief Layer index for streaming G-code access
 *
 * Provides random access to layers without loading the entire file.
 * Built with a single-pass scan of the file, recording byte offsets
 * for each layer boundary.
 *
 * Usage:
 * @code
 *   GCodeLayerIndex index;
 *   if (index.build_from_file("model.gcode")) {
 *       // Get layer 50's offset
 *       auto entry = index.get_entry(50);
 *       // Read just that layer's bytes from file
 *       // ... seek to entry.file_offset, read entry.byte_length bytes
 *   }
 * @endcode
 *
 * Memory usage: 40 bytes × layer_count (e.g., 1000 layers = 40KB)
 */
class GCodeLayerIndex {
  public:
    GCodeLayerIndex() = default;
    ~GCodeLayerIndex() = default;

    // Non-copyable but moveable
    GCodeLayerIndex(const GCodeLayerIndex&) = delete;
    GCodeLayerIndex& operator=(const GCodeLayerIndex&) = delete;
    GCodeLayerIndex(GCodeLayerIndex&&) = default;
    GCodeLayerIndex& operator=(GCodeLayerIndex&&) = default;

    /**
     * @brief Build index from a G-code file
     *
     * Single-pass scan that identifies layer boundaries by detecting
     * Z-axis changes or ;LAYER_CHANGE markers. Records byte offset,
     * length, and line count for each layer.
     *
     * @param filepath Path to G-code file
     * @param on_progress Optional callback invoked periodically with the
     *        fraction of the file consumed (0.0-1.0). Called from the scanning
     *        thread at a coarse interval — it exists so a UI can show a real
     *        bar instead of an indeterminate spinner, not to drive animation.
     *        Must be cheap and must NOT touch LVGL. Returning false withdraws
     *        consent: the build unwinds at the next callback and
     *        build_from_file() returns false. This is how close() keeps a
     *        join with an in-flight index from freezing the caller's thread
     *        for the rest of the scan.
     * @return true if successful, false on error or cancellation
     */
    bool build_from_file(const std::string& filepath,
                         const std::function<bool(float)>& on_progress = {});

    /**
     * @brief Build from the HelixPrint plugin's layer index sidecar, without
     *        reading the file.
     *
     * The plugin's file analysis writes the sidecar
     * (`.helix_index/<path>.layers.jsonl`, format in
     * moonraker-plugin/helix_gcode_reader.py): every layer start with the
     * modal state there, the lines pause markers come from, and the file's
     * model bounds, palette and tools. Each layer starts at its slicer marker
     * line rather than at its first Z move, so its byte range also holds the
     * marker's comment lines; the seeds, Z, bounds, tools, palette and pause
     * scan are the ones build_from_file() finds. The sidecar records byte
     * ranges, not lines: each entry's line_count is 1 and total_lines is 0.
     *
     * @param sidecar     The sidecar's text.
     * @param file_size   The size of the G-code file the layers are read from.
     * @param file_hash   That file's layer_index_file_hash().
     * @param source_path That file, for get_source_path().
     * @return false, leaving the index empty, unless the sidecar is a
     *         complete index of this file (size and hash) with a printing layer.
     */
    bool build_from_sidecar(std::string_view sidecar, uint64_t file_size,
                            std::string_view file_hash, const std::string& source_path);

    /**
     * @brief Get entry for a specific layer
     *
     * @param layer_index Zero-based layer index
     * @return Layer entry, or an entry with byte_length == 0 if out of range.
     *
     * Callers MUST test is_valid() before reading any field. The out-of-range
     * entry is zeroed throughout, and its zeroed start_x/y/z would seed a
     * streaming parse at the origin — the stray-lines-from-(0,0) bug those
     * fields exist to prevent.
     */
    StreamingLayerEntry get_entry(size_t layer_index) const;

    /**
     * @brief Get total number of layers
     * @return Layer count
     */
    size_t get_layer_count() const {
        return entries_.size();
    }

    /**
     * @brief Get file size that was indexed
     * @return File size in bytes
     */
    size_t get_file_size() const {
        return stats_.total_bytes;
    }

    /**
     * @brief Get index building statistics
     * @return Statistics from build process
     */
    const LayerIndexStats& get_stats() const {
        return stats_;
    }

    /**
     * @brief Check if index is populated
     * @return true if index has been built successfully
     */
    bool is_valid() const {
        return !entries_.empty();
    }

    /**
     * @brief Whether the file segments layers with `;LAYER_CHANGE` markers.
     *
     * File-wide property discovered during the scan. Per-layer parses need it
     * because the marker sits at the end of the *previous* layer's byte range
     * and is therefore invisible to them.
     */
    bool uses_layer_markers() const {
        return uses_layer_markers_;
    }

    /// Name for a StreamingLayerEntry::start_object, empty for -1.
    std::string object_name(int16_t index) const {
        return index >= 0 && static_cast<size_t>(index) < object_names_.size()
                   ? object_names_[static_cast<size_t>(index)]
                   : std::string{};
    }

    /**
     * @brief Find layer index closest to Z height
     *
     * @param z Z coordinate to search for
     * @return Layer index (0-based), or -1 if no layers
     */
    int find_layer_at_z(float z) const;

    /**
     * @brief Get Z height for a layer
     *
     * @param layer_index Zero-based layer index
     * @return Z height in mm, or 0.0 if out of range
     */
    float get_layer_z(size_t layer_index) const;

    /**
     * @brief Get memory usage of this index
     * @return Approximate bytes used
     */
    size_t memory_usage_bytes() const {
        return sizeof(*this) + entries_.capacity() * sizeof(StreamingLayerEntry);
    }

    /**
     * @brief Clear the index to free memory
     */
    void clear() {
        entries_.clear();
        entries_.shrink_to_fit();
        object_names_.clear();
        stats_ = LayerIndexStats{};
        source_path_.clear();
        uses_layer_markers_ = false;
    }

    /**
     * @brief Get source file path
     * @return Path used in build_from_file()
     */
    const std::string& get_source_path() const {
        return source_path_;
    }

  private:
    /// Index of @p name in object_names_, added if new; -1 for an empty name.
    int16_t intern_object(const std::string& name);

    std::vector<StreamingLayerEntry> entries_;
    std::vector<std::string> object_names_; ///< Objects in force at some layer's start
    LayerIndexStats stats_;
    std::string source_path_;
    bool uses_layer_markers_{false};
};

} // namespace gcode
} // namespace helix
