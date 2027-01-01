// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_GCODE_VIEWER

#include "gcode_layer_renderer.h"

#include "config.h"
#include "frame_contain_fit.h"
#include "gcode_ghost_sampling.h"
#include "gcode_parser.h"
#include "gcode_selection_style.h"
#include "helix_thread.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/src/misc/cache/instance/lv_image_cache.h" // not in the lvgl.h umbrella
#include "lvgl/src/misc/lv_area_private.h"               // lv_area_intersect
#include "memory_monitor.h"
#include "memory_utils.h"
#include "render_theme.h"
#include "system/crash_handler.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <thread>

namespace helix {
namespace gcode {

// Named Color Constants

namespace {

/// Ghost-look tuning. The goal is a faint, translucent, see-through apparition — NOT a
/// dimmer solid copy and NOT a washed-out gray. The transparency cue comes from letting
/// the black canvas show THROUGH the shell: the sparse internal infill is rendered nearly
/// invisible so you see past it, while the solid/visible surfaces (walls, top/bottom skins,
/// solid infill — see is_ghost_solid_surface()) stay a faint washed teal so the exterior
/// reads clearly. Hue is kept (low wash) so it still reads as the object's color.
/// Combined with the reduced blit opacity in blit_ghost_cache(), this gives the ghostly
/// look. Dial these to taste: lower infill/opacity = fainter, higher wash = paler.
constexpr int kGhostInfillBrightPercent = 12; // sparse infill nearly vanishes → see-through
constexpr int kGhostWallBrightPercent = 100;  // solid surfaces = visible washed shell

/// Ghost wash factor: % blend of the base/tool color toward white. Kept low so the ghost
/// keeps its hue (teal stays teal) rather than graying out — just a touch of lift.
constexpr int kGhostWashPercent = 15;
// The ghost is drawn translucent over the background, under the solid build.
constexpr lv_opa_t kGhostOpa = LV_OPA_30;

/// Lerp a single 8-bit channel toward white (255) by pct%.
inline uint8_t wash_to_white(uint8_t c, int pct) {
    return static_cast<uint8_t>(c + (255 - c) * pct / 100);
}

/// Ghost classification: solid/visible surfaces (perimeters, top/bottom skins, solid
/// infill, bridges, skirt/brim/support) render at full washed brightness so the object's
/// exterior reads clearly. Only the SPARSE internal infill is dimmed to near-invisible,
/// so the eye sees THROUGH the shell rather than at black-filled solid surfaces.
inline bool is_ghost_solid_surface(FeatureType t) {
    switch (t) {
    case FeatureType::OuterWall:
    case FeatureType::InnerWall:
    case FeatureType::OverhangWall:
    case FeatureType::SolidInfill:
    case FeatureType::TopSurface:
    case FeatureType::BottomSurface:
    case FeatureType::Bridge:
    case FeatureType::Skirt:
    case FeatureType::Brim:
    case FeatureType::Support:
        return true;
    default: // SparseInfill, GapInfill, Unknown, Custom, WipeTower
        return false;
    }
}

/// Default extrusion width when metadata is unavailable (mm)
constexpr float kDefaultExtrusionWidthMm = 0.4f;

/// Floor on the extrusion pixel width. A stroke draws at its exact fractional
/// width at every scale; the floor keeps a sparse part, a lone wall or a vase,
/// from fading out on a very small preview. There is no ceiling: a zoomed-in
/// line is as wide as the plastic, and the rasterizer walks only on-canvas
/// pixels, so width does not buy cost the screen cannot show.
constexpr float kMinExtrusionPixelWidth = 0.25f;

/// Widest ghost stroke. The ghost draws aliased, one offset line per pixel of
/// width on its background thread with no canvas clip, so its cost grows with
/// width; past this a zoomed-in ghost reads no better.
constexpr int kMaxGhostLineWidthPx = 8;

} // namespace

// Construction

GCodeLayerRenderer::GCodeLayerRenderer() {
    reset_colors();

    load_config();
}

GCodeLayerRenderer::~GCodeLayerRenderer() {
    // Cancel background thread first (must complete before destroying buffers)
    cancel_background_ghost_render();

    destroy_cache();
    destroy_ghost_cache();
}

// Data Source

void GCodeLayerRenderer::set_gcode(const ParsedGCodeFile* gcode) {
    // Cancel ghost thread before changing pointers it reads (race fix for #387)
    cancel_background_ghost_render();
    gcode_ = gcode;
    streaming_controller_ = nullptr;
    bounds_valid_ = false;
    current_layer_ = 0;
    warmup_frames_remaining_ = kWarmupFrames; // Allow panel to render before heavy caching
    refresh_selection_index_map(/*force=*/true);
    invalidate_cache();

    if (gcode_) {
        spdlog::debug("[GCodeLayerRenderer] Set G-code: {} layers, {} total segments",
                      gcode_->layers.size(), gcode_->total_segments);
    }
}

void GCodeLayerRenderer::set_streaming_controller(GCodeStreamingController* controller) {
    // Cancel ghost thread before changing pointers it reads (race fix for #387)
    cancel_background_ghost_render();
    streaming_controller_ = controller;
    gcode_ = nullptr;
    bounds_valid_ = false;
    current_layer_ = 0;
    warmup_frames_remaining_ = kWarmupFrames; // Allow panel to render before heavy caching
    refresh_selection_index_map(/*force=*/true);
    invalidate_cache();

    if (streaming_controller_) {
        spdlog::info(
            "[GCodeLayerRenderer] Set streaming controller: {} layers, cache budget {:.1f}MB",
            streaming_controller_->get_layer_count(),
            static_cast<double>(streaming_controller_->get_cache_budget()) / (1024 * 1024));
    }
}

// Layer Selection

void GCodeLayerRenderer::set_current_layer(int layer) {
    int max_layer = get_layer_count() - 1;
    if (max_layer < 0) {
        current_layer_ = 0;
        return;
    }

    current_layer_ = std::clamp(layer, 0, max_layer);
}

int GCodeLayerRenderer::get_layer_count() const {
    if (streaming_controller_) {
        return static_cast<int>(streaming_controller_->get_layer_count());
    }
    return gcode_ ? static_cast<int>(gcode_->layers.size()) : 0;
}

// Canvas Setup

void GCodeLayerRenderer::set_canvas_size(int width, int height) {
    // Ensure minimum dimensions to prevent division by zero in auto_fit()
    canvas_width_ = std::max(1, width);
    canvas_height_ = std::max(1, height);
    bounds_valid_ = false; // Recalculate fit on next render
}

void GCodeLayerRenderer::set_bottom_occlusion(float occlusion) {
    const float clamped = std::clamp(occlusion, 0.0f, 1.0f);
    if (std::abs(clamped - bottom_occlusion_) < 0.001f) {
        return;
    }
    bottom_occlusion_ = clamped;
    // THUMBNAIL_PARITY derives neither scale nor shift from the occlusion, so
    // a moving occluder must not wipe the caches for a fit that comes out
    // identical. The value is still stored: a later set_framing() back to
    // STANDARD re-fits from it on the next draw.
    if (framing_ == FitFraming::THUMBNAIL_PARITY) {
        return;
    }
    // The occlusion feeds the scale, not just the shift, so the framing has to
    // be recomputed rather than adjusted.
    bounds_valid_ = false;
    invalidate_cache();
}

void GCodeLayerRenderer::set_framing(FitFraming framing) {
    if (framing_ == framing) {
        return;
    }
    framing_ = framing;
    // Scale, shift and placement all change with the mode, so recompute the
    // fit and start the caches over rather than adjusting.
    bounds_valid_ = false;
    invalidate_cache();
}

void GCodeLayerRenderer::set_content_offset_y(float offset_percent) {
    content_offset_y_percent_ = std::clamp(offset_percent, -1.0f, 1.0f);
}

// Colors

void GCodeLayerRenderer::set_extrusion_color(lv_color_t color) {
    if (use_custom_extrusion_color_ && lv_color_eq(color_extrusion_, color)) {
        // Unchanged: keep a healthy ghost build rather than restarting it.
        return;
    }
    color_extrusion_ = color;
    use_custom_extrusion_color_ = true;
    // Both caches hold pixels painted in the old color.
    invalidate_cache();
}

void GCodeLayerRenderer::set_tool_color_palette(const std::vector<std::string>& hex_colors) {
    if (hex_colors.empty() && !tool_palette_.has_tool_colors()) {
        // Nothing to install and nothing to clear - bail before the join below so
        // a file the slicer named no colors for does not kill a healthy
        // background ghost render. Same shape as set_excluded_objects().
        // An EMPTY palette on a renderer that HAS tool colors still goes through:
        // that is the retraction path (a previous file's palette, or AMS
        // overrides applied over it) and it must actually clear.
        return;
    }

    // Join the background ghost-render worker before mutating tool_palette_: the worker
    // copy-reads this member without a lock (background_ghost_render_thread), so reallocating
    // its backing vector here while the worker is mid-copy is a data race. Same discipline as
    // set_gcode()/set_streaming_controller().
    cancel_background_ghost_render();
    tool_palette_.set_from_hex_palette(hex_colors);
    // Both caches hold pixels painted from the previous palette.
    invalidate_cache();
    if (tool_palette_.has_tool_colors()) {
        spdlog::debug("[GCodeLayerRenderer] Set tool color palette: {} colors", hex_colors.size());
    }
}

void GCodeLayerRenderer::set_tool_color_overrides(const std::vector<uint32_t>& ams_colors) {
    if (ams_colors.empty()) {
        return;
    }

    // Join the background ghost-render worker before mutating tool_palette_: the worker
    // copy-reads this member without a lock, so the resize() below must not race its copy.
    cancel_background_ghost_render();

    // Overlay the AMS colors onto the slicer palette WITHOUT truncating it —
    // see GCodeColorPalette::apply_overrides(). A print whose override vector is
    // shorter than the slicer palette keeps the slicer's answer for the tools
    // the overrides don't cover, instead of dropping them to color_extrusion_.
    tool_palette_.apply_overrides(ams_colors);

    // Clear any single-color override since per-tool overrides supersede it
    tool_palette_.has_override = false;

    invalidate_cache();

    // Log the values, not just the count: an override that silently resolves to
    // the unknown-slot placeholder looks identical to a real one at count level,
    // and it is what a preview renders when no filament data is known.
    std::string applied;
    for (size_t i = 0; i < ams_colors.size(); ++i) {
        if (i > 0) {
            applied += ", ";
        }
        applied += fmt::format("#{:06X}", ams_colors[i] & 0xFFFFFFu);
    }
    spdlog::debug("[GCodeLayerRenderer] Applied {} tool color overrides: [{}]", ams_colors.size(),
                  applied);
}

lv_color_t GCodeLayerRenderer::default_extrusion_color() {
    // Info blue reads against the dark preview background.
    return helix::render_theme::color("info");
}

void GCodeLayerRenderer::reset_colors() {
    // Join the background ghost-render worker before clearing tool_palette_ below: the worker
    // copy-reads this member without a lock, so freeing its backing vector here would race.
    cancel_background_ghost_render();

    color_extrusion_ = default_extrusion_color();

    // Travel: subtle secondary color (grey)
    color_travel_ = helix::render_theme::color("text_muted");

    // Support: orange/warning color to distinguish from model
    color_support_ = helix::render_theme::color("warning");

    // Selection cues from ui_xml/gcode_tokens.xml. Resolved here, on the main
    // thread, because every consumer is either a rasterizer inner loop or the
    // ghost worker, and neither may walk LVGL's const registry itself.
    sel_palette_ = selection::palette_from_theme();

    use_custom_extrusion_color_ = false;
    tool_palette_ = GCodeColorPalette{};
}

void GCodeLayerRenderer::set_excluded_objects(const std::unordered_set<std::string>& names) {
    if (names == selection_.excluded()) {
        // No change — bail before the join below, so a repeated no-op set does not
        // kill and restart a healthy background ghost render. Reading the set is safe
        // while the worker runs; only mutating it is not.
        return;
    }
    // Join the background ghost-render worker before mutating selection_: the worker takes a
    // by-value copy of it, and rehashing/freeing the sets here would race that copy. Must stay
    // ahead of set_excluded() — do not reorder.
    cancel_background_ghost_render();
    apply_selection_scope(selection_.set_excluded(names));
}

void GCodeLayerRenderer::set_highlighted_objects(const std::unordered_set<std::string>& names) {
    const InvalidationScope scope = selection_.set_highlighted(names);
    if (scope == InvalidationScope::Nothing) {
        return;
    }
    if (names.empty()) {
        spdlog::debug("[GCodeLayerRenderer] Selection cleared");
    } else {
        for (const auto& name : names) {
            spdlog::debug("[GCodeLayerRenderer] Selection brackets active for '{}'", name);
        }
    }
    apply_selection_scope(scope);
}

void GCodeLayerRenderer::apply_selection_scope(InvalidationScope scope) {
    switch (scope) {
    case InvalidationScope::Nothing:
        return;
    case InvalidationScope::SolidAndGhost:
        invalidate_cache();
        return;
    }
}

void GCodeLayerRenderer::refresh_selection_index_map(bool force) {
    if (gcode_) {
        const size_t count = gcode_->object_name_table.size();
        if (force || count != selection_index_map_size_) {
            selection_.rebuild_index_map(gcode_->object_name_table);
            selection_index_map_size_ = count;
        }
        return;
    }
    if (streaming_controller_) {
        // Poll the size first — object_name_table_snapshot() copies every name.
        if (force || streaming_controller_->object_name_table_size() != selection_index_map_size_) {
            const std::vector<std::string> table =
                streaming_controller_->object_name_table_snapshot();
            selection_index_map_size_ = table.size();
            selection_.rebuild_index_map(table);
        }
        return;
    }
    if (force || selection_index_map_size_ != 0) {
        selection_.rebuild_index_map({});
        selection_index_map_size_ = 0;
    }
}

// Viewport Control

void GCodeLayerRenderer::auto_fit() {
    int layer_count = get_layer_count();
    if (layer_count == 0) {
        scale_ = 1.0f;
        offset_x_ = 0.0f;
        offset_y_ = 0.0f;
        return;
    }

    AABB bb;
    if (streaming_controller_) {
        // The index scan accumulates true XY bounds over every extruding move,
        // filtered the same way the full-file parser filters global_bounding_box,
        // so the fit covers the widest cross-section wherever it is (#1127)
        // without loading a single layer on the auto-fit path.
        const auto& stats = streaming_controller_->get_index_stats();

        if (stats.has_z_bounds()) {
            bb.min.z = stats.min_z;
            bb.max.z = stats.max_z;
        } else {
            // No extruding move in the whole file — leaving the sentinel pair in
            // place would make the box read empty and discard the XY bounds too.
            bb.min.z = 0.0f;
            bb.max.z = 0.0f;
        }

        if (stats.has_xy_bounds()) {
            bb.min.x = stats.min_x;
            bb.max.x = stats.max_x;
            bb.min.y = stats.min_y;
            bb.max.y = stats.max_y;
            spdlog::info("[GCodeLayerRenderer] Streaming: index bounds X[{:.1f},{:.1f}] "
                         "Y[{:.1f},{:.1f}]",
                         bb.min.x, bb.max.x, bb.min.y, bb.max.y);
        } else {
            // No extruding move in the whole file (empty or metadata-only).
            bb.min.x = 0.0f;
            bb.min.y = 0.0f;
            bb.max.x = 200.0f;
            bb.max.y = 200.0f;
            spdlog::debug("[GCodeLayerRenderer] Streaming: index has no XY bounds, "
                          "using default 200x200");
        }
    } else if (gcode_) {
        bb = gcode_->global_bounding_box;
        if (bb.is_empty()) {
            // Nothing passed the extrusion + feature filter. Left as-is the
            // ±inf box yields NaN offsets in compute_auto_fit and every
            // projected point becomes garbage.
            spdlog::debug("[GCodeLayerRenderer] Empty global bbox, using default 200x200");
            bb = AABB::default_plate_bbox();
        }
    } else {
        return;
    }

    ViewMode current_view = get_view_mode();
    auto fit = helix::gcode::compute_auto_fit(bb, current_view, canvas_width_, canvas_height_,
                                              0.05f, bottom_occlusion_, framing_);
    scale_ = fit.scale;
    offset_x_ = fit.offset_x;
    offset_y_ = fit.offset_y;
    offset_z_ = fit.offset_z;
    content_offset_y_percent_ = fit.content_offset_y_percent;

    bounds_min_x_ = bb.min.x;
    bounds_max_x_ = bb.max.x;
    bounds_min_y_ = bb.min.y;
    bounds_max_y_ = bb.max.y;
    bounds_min_z_ = bb.min.z;
    bounds_max_z_ = bb.max.z;

    bounds_valid_ = true;

    spdlog::debug("[GCodeLayerRenderer] auto_fit: canvas={}x{}, mode={}, "
                  "scale={:.2f}, center=({:.1f},{:.1f},{:.1f}), content_h={:.0f}, "
                  "occlusion={:.0f}%, elongated={}, offset={:.1f}%",
                  canvas_width_, canvas_height_, static_cast<int>(current_view), scale_, offset_x_,
                  offset_y_, offset_z_, fit.content_height, bottom_occlusion_ * 100.0f,
                  fit.elongated, fit.content_offset_y_percent * 100.0f);
}

void GCodeLayerRenderer::set_scale(float scale) {
    scale_ = std::max(0.001f, scale);
}

void GCodeLayerRenderer::set_offset(float x, float y) {
    offset_x_ = x;
    offset_y_ = y;
}

// Layer Information

float GCodeLayerRenderer::current_layer_z() const {
    const int count = get_layer_count();
    if (count == 0) {
        return 0.0f;
    }
    const int layer = std::clamp(current_layer_, 0, count - 1);
    if (streaming_controller_) {
        return streaming_controller_->get_layer_z(static_cast<size_t>(layer));
    }
    return gcode_ ? gcode_->layers[static_cast<size_t>(layer)].z_height : 0.0f;
}

GCodeLayerRenderer::LayerInfo GCodeLayerRenderer::get_layer_info() const {
    LayerInfo info{};
    info.layer_number = current_layer_;

    int layer_count = get_layer_count();
    if (layer_count == 0) {
        return info;
    }

    if (current_layer_ < 0 || current_layer_ >= layer_count) {
        return info;
    }

    if (streaming_controller_) {
        info.z_height = streaming_controller_->get_layer_z(static_cast<size_t>(current_layer_));

        // Get segments to compute counts (this will cache the layer)
        // Use shared_ptr to keep data alive during iteration
        auto segments =
            streaming_controller_->get_layer_segments(static_cast<size_t>(current_layer_));
        if (segments) {
            info.segment_count = segments->size();
            info.extrusion_count = 0;
            info.travel_count = 0;
            info.has_supports = false;

            for (const auto& seg : *segments) {
                if (seg.is_extrusion) {
                    ++info.extrusion_count;
                    if (!info.has_supports && is_support_segment(seg)) {
                        info.has_supports = true;
                    }
                } else {
                    ++info.travel_count;
                }
            }
        }
    } else if (gcode_) {
        const Layer& layer = gcode_->layers[current_layer_];
        info.z_height = layer.z_height;
        info.segment_count = layer.segments.size();
        info.extrusion_count = layer.segment_count_extrusion;
        info.travel_count = layer.segment_count_travel;

        info.has_supports = false;
        for (const auto& seg : layer.segments) {
            if (is_support_segment(seg)) {
                info.has_supports = true;
                break;
            }
        }
    }

    return info;
}

bool GCodeLayerRenderer::has_support_detection() const {
    // Support detection relies on object names from EXCLUDE_OBJECT
    // If there are named objects, we can potentially detect supports
    // Note: Streaming mode doesn't have full object metadata, so return false
    if (streaming_controller_) {
        return false; // Object metadata not available in streaming mode
    }
    return gcode_ && !gcode_->objects.empty();
}

// Rendering

void GCodeLayerRenderer::destroy_cache() {
    if (cache_buf_) {
        // Mechanism B (#929): cache_buf_ is referenced by parallel-render-thread
        // draw tasks via dsc.src in blit_cache(); freeing it while a task is in
        // flight UAFs in argb8888_image_blend (cluster:pstat-async-delete,
        // v0.99.54 production telemetry pinned the source pointer to a freed
        // mmap'd cache_buf_). safe_draw_buf_destroy() owns the drain.
        helix::safe_draw_buf_destroy(cache_buf_, "cache_buf");
        // Positions in a buffer that no longer exists.
        forget_ssao_edges();
        note_pixels_changed();
    }
    cached_up_to_layer_ = -1;
    partial_layer_ = {};
    cached_width_ = 0;
    cached_height_ = 0;
}

void GCodeLayerRenderer::invalidate_solid_cache() {
    if (cache_buf_) {
        lv_draw_buf_clear(cache_buf_, nullptr);
        note_pixels_changed();
    }
    // The pixels the undo log describes are gone, so there is nothing to put
    // back. Replaying here would paint the old shading onto a cleared canvas.
    forget_ssao_edges();
    cached_up_to_layer_ = -1;
    partial_layer_ = {};
    ssao_cache_valid_ = false;
    selection_rim_stamped_ = false;
    exclusion_hatch_stamped_ = false;
    reset_crease_grids();
    crease_deferred_layer_ = -1;
    unreadable_layer_ = -1;
    unreadable_retries_ = 0;
}

void GCodeLayerRenderer::reset_crease_grids() {
    for (auto& slot : crease_slots_) {
        slot.layer = -1;
        slot.grid.release();
    }
}

float GCodeLayerRenderer::layer_z(int layer) const {
    if (streaming_controller_) {
        return streaming_controller_->get_layer_z(static_cast<size_t>(layer));
    }
    return gcode_ ? gcode_->layers[static_cast<size_t>(layer)].z_height : 0.0f;
}

bool GCodeLayerRenderer::streamed_read_failed(int layer, const ToolpathList* segments) const {
    return streaming_controller_ && segments && segments->empty() &&
           streaming_controller_->get_layer_line_count(static_cast<size_t>(layer)) > 0;
}

bool GCodeLayerRenderer::prepare_crease_layer(int layer_idx, CreaseCursor& cur, bool allow_load) {
    // Distances come from the layer index, not from segment Z: a spiral-vase
    // layer climbs through its whole height, so segment Z near the end of a
    // revolution sits almost on the next layer.
    const int count = get_layer_count();
    const float z = layer_z(layer_idx);
    for (const int dir : {-1, 1}) {
        crease::NeighborSide& side = dir < 0 ? cur.below : cur.above;
        for (int k = 1; k <= crease::kNeighborDepth; ++k) {
            const int n = layer_idx + dir * k;
            if (n < 0 || n >= count) {
                break;
            }
            const float dz = (layer_z(n) - z) * static_cast<float>(dir);
            if (!crease::plausible_neighbor_dz(dz)) {
                break;
            }
            const crease::WallGrid* grid = nullptr;
            const CreaseFetch fetch = crease_grid(n, layer_idx, allow_load, grid);
            if (fetch == CreaseFetch::NotResident) {
                return false;
            }
            if (fetch == CreaseFetch::LoadFailed) {
                side.unreadable = true;
                break;
            }
            side.add(grid, dz);
        }
    }
    return true;
}

float GCodeLayerRenderer::crease_shade(const ToolpathSegment& seg, int screen_len,
                                       CreaseCursor& cur) {
    if (!cur.spacer.needs_sample(seg)) {
        return cur.factor;
    }
    if (screen_len < crease::kMinSamplePx) {
        if (!cur.spacer.continued()) {
            cur.factor = 1.0f;
        }
        return cur.factor;
    }
    const glm::vec2 mid((seg.start.x + seg.end.x) * 0.5f, (seg.start.y + seg.end.y) * 0.5f);
    cur.factor = crease::crease_brightness(
        crease::profile_bend(cur.below.lookup(mid), cur.above.lookup(mid)));
    return cur.factor;
}

GCodeLayerRenderer::CreaseFetch GCodeLayerRenderer::crease_grid(int layer, int drawing,
                                                                bool allow_load,
                                                                const crease::WallGrid*& out) {
    CreaseSlot* victim = &crease_slots_[0];
    for (auto& slot : crease_slots_) {
        if (slot.layer == layer) {
            out = &slot.grid;
            return CreaseFetch::Ready;
        }
        // Evict whichever slot is furthest from the layer being drawn; an
        // empty slot is furthest of all.
        const int dist =
            slot.layer < 0 ? std::numeric_limits<int>::max() : std::abs(slot.layer - drawing);
        const int victim_dist =
            victim->layer < 0 ? std::numeric_limits<int>::max() : std::abs(victim->layer - drawing);
        if (dist > victim_dist) {
            victim = &slot;
        }
    }

    std::shared_ptr<const ToolpathList> holder;
    const ToolpathList* segments = nullptr;
    if (streaming_controller_) {
        const auto index = static_cast<size_t>(layer);
        holder = allow_load ? streaming_controller_->get_layer_segments(index)
                            : streaming_controller_->try_get_layer_segments(index);
        if (!holder && !allow_load) {
            streaming_controller_->request_layer(index);
            return CreaseFetch::NotResident;
        }
        if (streamed_read_failed(layer, holder.get())) {
            return CreaseFetch::LoadFailed;
        }
        segments = holder.get();
    } else if (gcode_) {
        segments = &gcode_->layers[static_cast<size_t>(layer)].segments;
    }
    if (!segments) {
        return CreaseFetch::LoadFailed;
    }
    victim->grid.build(*segments);
    victim->layer = layer;
    out = &victim->grid;
    return CreaseFetch::Ready;
}

void GCodeLayerRenderer::invalidate_cache() {
    invalidate_solid_cache();

    cancel_background_ghost_render();

    // A finished-but-uncopied build describes pre-invalidate state (old
    // palette, old fit). Left pending, the next render's ready-check would
    // copy it straight into the cleared buffer and mark the stale pixels
    // valid - and a valid cache is never rebuilt. The thread is joined above,
    // so the raw buffer has no concurrent writer.
    ghost_thread_ready_.store(false);
    destroy_ghost_cache();
    ghost_raw_buffer_.reset();
    ghost_raw_width_ = 0;
    ghost_raw_height_ = 0;
    ghost_raw_stride_ = 0;
}

// SSAO Post-Processing

helix::gcode::RenderMemoryReport GCodeLayerRenderer::memory_report() const {
    helix::gcode::RenderMemoryReport r;

    // Real stride, not width*4. lv_draw_buf_create() is called with
    // LV_STRIDE_AUTO, which aligns each row up to LV_DRAW_BUF_STRIDE_ALIGN, so
    // the naive product understates the allocation.
    auto draw_buf_bytes = [](const lv_draw_buf_t* b) -> size_t {
        return b ? static_cast<size_t>(b->header.stride) * b->header.h : 0;
    };

    r.add("solid_cache", draw_buf_bytes(cache_buf_));
    // One buffer either way: ghost_buf_ is a view over ghost_raw_buffer_ once
    // published, so it is counted once, under the name of what it is now.
    const size_t ghost_bytes =
        ghost_raw_buffer_ ? ghost_raw_stride_ * static_cast<size_t>(ghost_raw_height_) : 0;
    r.add("ghost_cache", ghost_buf_ ? ghost_bytes : 0);
    r.add("ghost_raw", ghost_buf_ ? 0 : ghost_bytes);
    // The SSAO pass records only the pixels it darkens, so this line is the
    // measurement of that trade rather than a buffer.
    r.add("ssao_undo", ssao_undo_.capacity() * sizeof(SsaoUndoEntry));
    size_t crease_bytes = 0;
    for (const auto& slot : crease_slots_) {
        crease_bytes += slot.grid.memory_bytes();
    }
    r.add("crease_grids", crease_bytes);
    return r;
}

void GCodeLayerRenderer::log_memory_report(const char* when) const {
    if (!spdlog::should_log(spdlog::level::debug)) {
        return;
    }
    const auto r = memory_report();
    spdlog::debug("[GCodeLayerRenderer] memory after {}: {}", when, r.format());
}

void GCodeLayerRenderer::forget_ssao_edges() {
    ssao_undo_.clear();
    ssao_applied_ = false;
    ssao_dirty_ = kEmptyArea;
}

void GCodeLayerRenderer::restore_ssao_shading() {
    if (!ssao_applied_) {
        return;
    }
    const helix::gcode::RasterTarget t = cache_target();
    if (t.data) {
        const size_t stride_px = t.stride / 4;
        auto* px = reinterpret_cast<uint32_t*>(t.data);
        for (const auto& e : ssao_undo_) {
            px[e.y * stride_px + e.x] = e.original;
        }
        note_pixels_changed();
    }
    ssao_applied_ = false;
    ssao_cache_valid_ = false;
}

void GCodeLayerRenderer::apply_ssao() {
    if (!cache_buf_)
        return;

    // The darkening is a multiply, so it must never run over its own output.
    // Every path that invalidates the shading restores first; this costs one
    // branch then, and catches a path that forgets.
    restore_ssao_shading();

    const uint32_t start_ms = lv_tick_get();

    // Silhouette outline: 1px dark border on alpha boundary.
    //
    // Runs IN PLACE on the render cache. That is safe for one specific reason:
    // the pass reads only the ALPHA of its neighbors and writes only RGB, so a
    // pixel it has already rewritten still answers every later neighbor test
    // identically, so no second buffer is needed.
    constexpr float kOutlineDarken = 0.3f; // Outline brightness (0=black, 1=original)
    // A neighbor under half covered counts as outside. An antialiased stroke's
    // edge is a fringe of partly covered pixels, and darkening only the
    // outermost of those leaves an outline too faint to see.
    constexpr uint32_t kOutsideBelowAlpha = 128;

    const int w = cached_width_;
    const int h = cached_height_;
    const size_t stride_px = cache_buf_->header.stride / 4;
    auto* px = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(cache_buf_->data));

    auto darkened = [](uint32_t pixel) {
        const uint8_t r = static_cast<uint8_t>(((pixel >> 16) & 0xFF) * kOutlineDarken);
        const uint8_t g = static_cast<uint8_t>(((pixel >> 8) & 0xFF) * kOutlineDarken);
        const uint8_t b = static_cast<uint8_t>((pixel & 0xFF) * kOutlineDarken);
        return (pixel & 0xFF000000u) | (static_cast<uint32_t>(r) << 16) |
               (static_cast<uint32_t>(g) << 8) | b;
    };

    // Only pixels drawn on since the last pass, and their direct neighbors,
    // can have become or stopped being an edge. A layer covers a fraction of
    // the canvas, so scanning just that part is most of what a layer change
    // saves. The canvas's outermost ring is never an edge.
    const lv_area_t scan = {
        std::max<int32_t>(ssao_dirty_.x1 - 1, 1), std::max<int32_t>(ssao_dirty_.y1 - 1, 1),
        std::min<int32_t>(ssao_dirty_.x2 + 1, w - 2), std::min<int32_t>(ssao_dirty_.y2 + 1, h - 2)};

    // Edges found outside that area still stand: shade them again and drop the
    // rest, which the scan looks at afresh. The color is re-read because the
    // exclusion stripes may have repainted it since.
    size_t kept = 0;
    for (const SsaoUndoEntry& e : ssao_undo_) {
        if (e.x >= scan.x1 && e.x <= scan.x2 && e.y >= scan.y1 && e.y <= scan.y2) {
            continue;
        }
        uint32_t& pixel = px[e.y * stride_px + e.x];
        ssao_undo_[kept++] = SsaoUndoEntry{e.x, e.y, pixel};
        pixel = darkened(pixel);
    }
    ssao_undo_.resize(kept);

    for (int y = scan.y1; y <= scan.y2; y++) {
        uint32_t* const row = px + static_cast<size_t>(y) * stride_px;
        const uint32_t* const above = row - stride_px;
        const uint32_t* const below = row + stride_px;
        for (int x = scan.x1; x <= scan.x2; x++) {
            const uint32_t pixel = row[x];
            const uint32_t alpha = pixel >> 24;
            // Empty, or the selected object. The latter's edge is the white rim
            // stroke_selection_rim() already wrote; darkening it here would
            // turn the rim grey, and darkening the rest of its boundary would
            // put a dark line just inside the white one.
            if (alpha == 0 || alpha == helix::gcode::kSelectedAlpha) {
                continue;
            }
            // On the silhouette: at least one outside neighbor, 4-connected.
            const bool on_edge =
                (above[x] >> 24) < kOutsideBelowAlpha || (below[x] >> 24) < kOutsideBelowAlpha ||
                (row[x - 1] >> 24) < kOutsideBelowAlpha || (row[x + 1] >> 24) < kOutsideBelowAlpha;
            if (on_edge) {
                ssao_undo_.push_back(
                    SsaoUndoEntry{static_cast<uint16_t>(x), static_cast<uint16_t>(y), pixel});
                row[x] = darkened(pixel);
            }
        }
    }

    spdlog::debug("[GCodeLayerRenderer] SSAO (outline) applied in {}ms ({}x{}), "
                  "scanned {}x{}, edge_px={}, undo_log={}KB",
                  lv_tick_elaps(start_ms), w, h, std::max<int32_t>(0, scan.x2 - scan.x1 + 1),
                  std::max<int32_t>(0, scan.y2 - scan.y1 + 1), ssao_undo_.size(),
                  (ssao_undo_.size() * sizeof(SsaoUndoEntry) + 1023) / 1024);

    if (!ssao_undo_.empty()) {
        note_pixels_changed();
    }
    ssao_dirty_ = kEmptyArea;
    ssao_applied_ = true;
    ssao_cache_valid_ = true;
}

void GCodeLayerRenderer::ensure_cache(int width, int height) {
    if (cache_buf_ && (cached_width_ != width || cached_height_ != height)) {
        destroy_cache();
    }

    if (!cache_buf_) {
        // Create the draw buffer (no canvas widget - avoids clip area contamination
        // from overlays/toasts on lv_layer_top())
        // Must stay ARGB8888 — helix::gcode::blend() writes 4-byte BGRA pixels directly
        cache_buf_ = lv_draw_buf_create(width, height, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
        if (!cache_buf_) {
            spdlog::error("[GCodeLayerRenderer] Failed to create cache buffer {}x{}", width,
                          height);
            return;
        }

        lv_draw_buf_clear(cache_buf_, nullptr);

        cached_width_ = width;
        cached_height_ = height;
        cached_up_to_layer_ = -1;
        note_pixels_changed();

        spdlog::debug("[GCodeLayerRenderer] Created cache buffer: {}x{}", width, height);
        helix::MemoryMonitor::log_now("gcode_cache_buffer_created");
        log_memory_report("solid cache created");
    }
}

int GCodeLayerRenderer::render_layers_to_cache(int from_layer, int to_layer) {
    if (!cache_buf_)
        return from_layer - 1;

    // Only the layer after the cached ones can be part-drawn; resuming any
    // other would skip segments that were never drawn.
    if (partial_layer_.layer != from_layer) {
        partial_layer_ = {};
    }

    if (from_layer == 0 && partial_layer_.layer != 0) {
        cache_build_start_ms_ = lv_tick_get();
        cache_build_reported_ = false;
    }

    // Undo the shading BEFORE new geometry lands on top of it. Segments drawn
    // over a darkened pixel would bake that darkening in permanently, and the
    // log would then restore a colour the new geometry had already replaced.
    restore_ssao_shading();

    if (!gcode_ && !streaming_controller_)
        return from_layer - 1;

    // Capture transform params for coordinate conversion
    // This ensures consistent rendering with widget offset set to 0 for cache
    TransformParams transform = capture_transform_params();
    transform.canvas_width = cached_width_;
    transform.canvas_height = cached_height_;

    int layer_count = get_layer_count();
    size_t segments_rendered = 0;
    int last_rendered = from_layer - 1;
    bool stopped_mid_layer = false;
    const auto batch_deadline = batch_clock_() + std::chrono::milliseconds(kSolidBatchBudgetMs);

    // Breadcrumb the streaming render range. A SIGBUS has been seen here when
    // the gcode object-name lookup table held a corrupted node (bundle
    // YZQ47HQ6, AD5X, disk-full) — load_layer() runs under this call. This
    // crumb pins the gcode-streaming subsystem and the target layer in the
    // ring even if the stack is too corrupt for the crash-handler stack scan
    // to resolve. Main-thread only (draw path) and once per render pass (not
    // per frame), so it honors the single-producer breadcrumb contract without
    // flooding the ring.
    crash_handler::breadcrumb::note("gcode", "render_cache", static_cast<long>(to_layer));

    const float line_width = get_extrusion_pixel_width();
    // Endpoint bounds of what this batch draws; the stroke's own reach is added
    // once at the end.
    glm::vec2 drawn_min(std::numeric_limits<float>::max());
    glm::vec2 drawn_max(std::numeric_limits<float>::lowest());

    const bool crease_on = crease_shading_.load(std::memory_order_relaxed) &&
                           depth_shading_.load(std::memory_order_relaxed) &&
                           ssao_enabled_.load(std::memory_order_relaxed) &&
                           get_view_mode() == ViewMode::FRONT;
    const float crease_spacing = crease::sample_spacing_mm(scale_);

    for (int layer_idx = from_layer; layer_idx <= to_layer; ++layer_idx) {
        // The first layer always starts (the deadline is ahead of it); after
        // that, yield the remainder to the next frame once the budget is spent.
        // The segment loop below applies the same box inside a layer.
        if (layer_idx > from_layer && batch_clock_() >= batch_deadline) {
            spdlog::debug("[GCodeLayerRenderer] Batch budget hit after layer {}", last_rendered);
            break;
        }

        if (layer_idx < 0 || layer_idx >= layer_count) {
            // Out-of-range slot — treat as rendered so the caller advances.
            // (Bounds-clamped target_layer normally prevents this.)
            partial_layer_ = {};
            last_rendered = layer_idx;
            continue;
        }

        // Get segments from appropriate source
        // For streaming mode, hold shared_ptr to keep data alive during iteration
        std::shared_ptr<const ToolpathList> segments_holder;
        const ToolpathList* segments = nullptr;

        if (streaming_controller_) {
            segments_holder =
                streaming_controller_->get_layer_segments(static_cast<size_t>(layer_idx));
            segments = segments_holder.get();
        } else if (gcode_) {
            segments = &gcode_->layers[layer_idx].segments;
        }

        if (segments && streaming_controller_) {
            // The load above may have interned new object names, and this cache is
            // written once per layer — a segment classified before the map catches up
            // would keep the wrong color for the life of the cache.
            refresh_selection_index_map();
        }

        if (!segments) {
            // Streaming load failed for this layer. Stop here so the caller
            // does not advance cached_up_to_layer_ past it — next frame
            // retries this layer; the load may succeed once prefetch catches
            // up. Silently skipping would leave a permanent gap.
            spdlog::debug("[GCodeLayerRenderer] Streaming load missed layer {}, "
                          "stopping at {} for retry",
                          layer_idx, last_rendered);
            break;
        }

        if (streamed_read_failed(layer_idx, segments)) {
            if (unreadable_layer_ != layer_idx) {
                unreadable_layer_ = layer_idx;
                unreadable_retries_ = 0;
            }
            if (unreadable_retries_ < kMaxUnreadableRetries) {
                // Drop the cached empty result and stop here, exactly as for a
                // null load: the next frame reads the layer again.
                ++unreadable_retries_;
                streaming_controller_->evict_layer(static_cast<size_t>(layer_idx));
                spdlog::debug(
                    "[GCodeLayerRenderer] Read of layer {} failed, retry {}/{} next frame",
                    layer_idx, unreadable_retries_, kMaxUnreadableRetries);
                break;
            }
            if (partial_layer_.layer == layer_idx) {
                // The segments already drawn stay; the rest of the layer is lost.
                spdlog::warn("[GCodeLayerRenderer] Layer {} unreadable after {} retries, "
                             "skipping it with {} segments already drawn",
                             layer_idx, kMaxUnreadableRetries, partial_layer_.next_segment);
            } else {
                spdlog::warn("[GCodeLayerRenderer] Layer {} unreadable after {} retries, "
                             "skipping it",
                             layer_idx, kMaxUnreadableRetries);
            }
            partial_layer_ = {};
            last_rendered = layer_idx;
            continue;
        }

        // A layer waits a frame rather than loading a neighbor synchronously,
        // which the batch budget could not cut short; on its retry it loads.
        CreaseCursor crease_cursor(crease_spacing);
        if (crease_on && std::any_of(segments->begin(), segments->end(), crease::is_crease_wall)) {
            const bool allow_load = !streaming_controller_ || crease_deferred_layer_ == layer_idx;
            if (!prepare_crease_layer(layer_idx, crease_cursor, allow_load)) {
                crease_deferred_layer_ = layer_idx;
                break;
            }
        }

        const bool resuming = partial_layer_.layer == layer_idx;
        const size_t first_segment = resuming ? partial_layer_.next_segment : 0;
        if (resuming) {
            // Fresh neighbor pointers from prepare_crease_layer(), the walk
            // state from where the last batch stopped.
            crease_cursor.spacer = partial_layer_.crease_spacer;
            crease_cursor.factor = partial_layer_.crease_factor;
        }

        // Where the previous stroke ended, in the model and on screen: a path's
        // next segment starts there, so its start needs no projection. NaN
        // equals no start.
        glm::vec3 last_end(std::numeric_limits<float>::quiet_NaN());
        glm::vec2 last_end_px(0.0f);

        for (size_t seg_idx = first_segment; seg_idx < segments->size(); ++seg_idx) {
            // A dense layer can cost more than the whole budget, so the box
            // also applies inside a layer. At least kSegmentsPerClockCheck
            // segments draw before the first check, so every batch advances.
            if (seg_idx > first_segment &&
                (seg_idx - first_segment) % kSegmentsPerClockCheck == 0 &&
                batch_clock_() >= batch_deadline) {
                partial_layer_.layer = layer_idx;
                partial_layer_.next_segment = seg_idx;
                partial_layer_.crease_spacer = crease_cursor.spacer;
                partial_layer_.crease_factor = crease_cursor.factor;
                stopped_mid_layer = true;
                break;
            }
            const ToolpathSegment seg = (*segments)[seg_idx];
            if (!should_render_segment(seg))
                continue;

            // Skip non-extrusion moves for solid rendering (travels are subtle)
            if (!seg.is_extrusion)
                continue;

            const glm::vec2 f1 = seg.start == last_end
                                     ? last_end_px
                                     : helix::gcode::project_continuous(transform, seg.start.x,
                                                                        seg.start.y, seg.start.z);
            const glm::vec2 f2 =
                helix::gcode::project_continuous(transform, seg.end.x, seg.end.y, seg.end.z);
            last_end = seg.end;
            last_end_px = f2;
            if (f1 == f2)
                continue;
            // Whole-pixel positions, as the shading below has always measured them.
            const glm::ivec2 p1(static_cast<int>(f1.x), static_cast<int>(f1.y));
            const glm::ivec2 p2(static_cast<int>(f2.x), static_cast<int>(f2.y));

            // Selection and exclusion, classified on the interned index — no
            // per-segment string allocation on this hot path. A selected object
            // draws in its own color at its own width, exactly like an
            // unselected one, and carries kSelectedAlpha in the alpha byte. The
            // rim scan after the cache completes turns that tag into the white
            // silhouette; nothing here paints white.
            const SelectionFlags sel = selection_.classify(seg.object_name_index);
            const auto style = selection::resolve(sel.excluded, sel.highlighted, seg.is_extrusion);

            // A tagged segment must not be antialiased: blend_coverage writes
            // coverage into alpha, which would strip the tag from precisely the
            // edge pixels the rim and the hatch are derived from.
            const bool aa = antialias_enabled_.load(std::memory_order_relaxed) && !style.tagged;
            // An aliased stroke truncates its endpoints, so a sub-pixel segment
            // would land as a whole-pixel dot; an antialiased one covers only
            // the area it spans.
            if (!aa && p1 == p2)
                continue;

            // Per-segment tool color (or fallback to single extrusion color)
            lv_color_t seg_color = color_extrusion_;
            if (tool_palette_.has_tool_colors()) {
                seg_color = tool_palette_.resolve(seg.tool_index, color_extrusion_);
            }
            uint8_t r = seg_color.red, g = seg_color.green, b = seg_color.blue;

            if (depth_shading_.load(std::memory_order_relaxed) &&
                get_view_mode() == ViewMode::FRONT) {
                float avg_z = (seg.start.z + seg.end.z) * 0.5f;
                float avg_y = (seg.start.y + seg.end.y) * 0.5f;
                float brightness = compute_depth_brightness(avg_z, bounds_min_z_, bounds_max_z_,
                                                            avg_y, bounds_min_y_, bounds_max_y_);

                // Normal-based shading: segment direction gives us a surface normal
                // in screen space. Light from upper-left (-0.707, -0.707).
                // Perpendicular to segment = surface normal of the "tube".
                if (ssao_enabled_.load(std::memory_order_relaxed)) {
                    float dx = static_cast<float>(p2.x - p1.x);
                    float dy = static_cast<float>(p2.y - p1.y);
                    float len = std::sqrt(dx * dx + dy * dy);
                    if (len > 0.5f) {
                        // Normal perpendicular to segment (rotated 90° CCW)
                        float nx = -dy / len;
                        float ny = dx / len;
                        // Dot product with light direction (-0.707, -0.707)
                        constexpr float kLightX = -0.707f;
                        constexpr float kLightY = -0.707f;
                        float ndotl = nx * kLightX + ny * kLightY;
                        // Map [-1, 1] → brightness modifier
                        constexpr float kNormalStrength = 0.12f;
                        float normal_mod = 1.0f + ndotl * kNormalStrength;
                        brightness *= normal_mod;
                        if (brightness > 1.0f)
                            brightness = 1.0f;
                        if (brightness < 0.15f)
                            brightness = 0.15f;
                    }
                }

                if (crease_on && crease::is_crease_wall(seg)) {
                    const int screen_len = std::max(std::abs(p2.x - p1.x), std::abs(p2.y - p1.y));
                    brightness *= crease_shade(seg, screen_len, crease_cursor);
                }

                // Outer walls catch a rim light where they turn edge-on, which
                // outlines a dark part against the backdrop while its faces
                // stay dark.
                const float rim =
                    is_outer_wall(seg.feature_type)
                        ? outer_wall_rim(seg.end.x - seg.start.x, seg.end.y - seg.start.y)
                        : 0.0f;
                apply_shading(r, g, b, brightness, rim);
            }

            uint32_t rgb = (r << 16) | (g << 8) | b;
            if (style.grey) {
                rgb = selection::excluded_grey(rgb);
            }
            const uint32_t color = (static_cast<uint32_t>(style.opa) << 24) | rgb;
            helix::gcode::thick_line(cache_target(), f1.x, f1.y, f2.x, f2.y, color, line_width,
                                     aa ? helix::gcode::Aa::On : helix::gcode::Aa::Off);
            drawn_min = glm::min(drawn_min, glm::min(f1, f2));
            drawn_max = glm::max(drawn_max, glm::max(f1, f2));
            ++segments_rendered;
        }

        if (stopped_mid_layer) {
            spdlog::debug("[GCodeLayerRenderer] Batch budget hit in layer {} at segment {}/{}",
                          layer_idx, partial_layer_.next_segment, segments->size());
            break;
        }
        partial_layer_ = {};
        last_rendered = layer_idx;
    }

    spdlog::trace("[GCodeLayerRenderer] Rendered layers {}-{}: {} segments to cache (direct), "
                  "buf={}x{} stride={}",
                  from_layer, to_layer, segments_rendered, cached_width_, cached_height_,
                  cache_buf_ ? cache_buf_->header.stride : 0);

    if (last_rendered >= from_layer || segments_rendered > 0) {
        note_pixels_changed();
    }
    if (segments_rendered > 0) {
        // Half a stroke at any angle, plus the pixel an endpoint falls in and
        // an aliased stroke's rounding.
        const float reach = line_width + 2.0f;
        const float w = static_cast<float>(cached_width_);
        const float h = static_cast<float>(cached_height_);
        for (lv_area_t* area : {&ssao_dirty_, &drawn_area_}) {
            area->x1 =
                std::min(area->x1, static_cast<int32_t>(std::clamp(drawn_min.x - reach, 0.0f, w)));
            area->y1 =
                std::min(area->y1, static_cast<int32_t>(std::clamp(drawn_min.y - reach, 0.0f, h)));
            area->x2 =
                std::max(area->x2, static_cast<int32_t>(std::clamp(drawn_max.x + reach, -1.0f, w)));
            area->y2 =
                std::max(area->y2, static_cast<int32_t>(std::clamp(drawn_max.y + reach, -1.0f, h)));
        }
    }
    // Cache content changed, so the shading is stale. apply_ssao() restores
    // before it re-scans, so simply marking it invalid is enough here.
    ssao_cache_valid_ = false;
    // New pixels carry the excluded tag unstriped.
    exclusion_hatch_stamped_ = false;

    return last_rendered;
}

void GCodeLayerRenderer::blit_cache(lv_layer_t* target) {
    if (!cache_buf_)
        return;

    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = cache_buf_;

    lv_area_t coords = {widget_offset_x_, widget_offset_y_, widget_offset_x_ + cached_width_ - 1,
                        widget_offset_y_ + cached_height_ - 1};

    lv_draw_image(target, &dsc, &coords);
}

// Ghost Cache (faded preview of all layers)

void GCodeLayerRenderer::destroy_ghost_cache() {
    if (ghost_buf_) {
        note_pixels_changed();
    }
    // ghost_buf_ feeds dsc.src in blit_ghost_cache() — same parallel-render
    // UAF pattern as cache_buf_ (#929). Its pixels are ghost_raw_buffer_, which
    // the next build draws into, so no draw unit may still be reading them.
    helix::safe_draw_buf_release(ghost_buf_, "ghost_buf");
    ghost_cached_width_ = 0;
    ghost_cached_height_ = 0;
    ghost_cache_valid_ = false;
}

void GCodeLayerRenderer::ensure_ghost_cache(int width, int height) {
    if (ghost_buf_ && (ghost_cached_width_ != width || ghost_cached_height_ != height)) {
        destroy_ghost_cache();
    }
}

void GCodeLayerRenderer::blit_ghost_cache(lv_layer_t* target) {
    if (!ghost_buf_)
        return;

    lv_draw_image_dsc_t dsc;
    lv_draw_image_dsc_init(&dsc);
    dsc.src = ghost_buf_;
    dsc.opa = kGhostOpa;

    lv_area_t coords = {widget_offset_x_, widget_offset_y_,
                        widget_offset_x_ + ghost_cached_width_ - 1,
                        widget_offset_y_ + ghost_cached_height_ - 1};

    lv_draw_image(target, &dsc, &coords);
}

bool GCodeLayerRenderer::advance_cache() {
    const uint32_t start_time = lv_tick_get();
    bool built = false;
    const bool changed = advance_cache_step(built);
    // Called on its own, the advance is the whole frame's cost.
    if (built) {
        last_frame_render_ms_ = lv_tick_get() - start_time;
        adapt_layers_per_frame();
    }
    return changed;
}

std::optional<lv_area_t> GCodeLayerRenderer::advance_to_layer(int layer) {
    const bool finished = cache_buf_ && warmup_frames_remaining_ == 0 && bounds_valid_ &&
                          cached_width_ == canvas_width_ && cached_height_ == canvas_height_ &&
                          cached_up_to_layer_ == current_layer_ && !needs_more_frames() &&
                          !selection_.any_highlighted() && !selection_.any_excluded();
    const int from = current_layer_;
    set_current_layer(layer);
    if (!finished || current_layer_ < from) {
        return std::nullopt;
    }
    drawn_area_ = kEmptyArea;
    advance_cache();
    if (needs_more_frames()) {
        return std::nullopt;
    }
    if (drawn_area_.x2 < drawn_area_.x1) {
        return drawn_area_;
    }
    // The outline shading also touches the pixels beside what was drawn.
    return lv_area_t{drawn_area_.x1 - 1, drawn_area_.y1 - 1, drawn_area_.x2 + 1,
                     drawn_area_.y2 + 1};
}

bool GCodeLayerRenderer::advance_cache_step(bool& built) {
    built = false;
    int layer_count = get_layer_count();
    if (layer_count == 0) {
        spdlog::debug("[GCodeLayerRenderer] advance_cache(): no gcode data");
        return false;
    }

    if (current_layer_ < 0 || current_layer_ >= layer_count) {
        spdlog::debug("[GCodeLayerRenderer] advance_cache(): layer out of range ({} / {})",
                      current_layer_, layer_count);
        return false;
    }

    const uint32_t version_before = frame_version_;

    // Selection classification runs off an index map snapshotted from the data
    // source's name table; refresh it before anything classifies, and before the
    // background ghost worker is handed its copy below.
    refresh_selection_index_map();

    if (!bounds_valid_) {
        auto_fit();
    }

    int target_layer = std::min(current_layer_, layer_count - 1);

    ensure_cache(canvas_width_, canvas_height_);
    if (ghost_mode_enabled_.load(std::memory_order_relaxed)) {
        ensure_ghost_cache(canvas_width_, canvas_height_);
    }

    // GHOST CACHE: Background thread rendering (non-blocking)
    // Uses unified background thread for both streaming and non-streaming modes.
    // The background thread renders all layers to a raw buffer, which is
    // published to LVGL on the main thread when ready.
    bool ghost_enabled = ghost_mode_enabled_.load(std::memory_order_relaxed);
    if (ghost_enabled && !ghost_cache_valid_) {
        if (ghost_thread_ready_.load()) {
            publish_ghost_build();
        } else if (!ghost_thread_running_.load()) {
            start_background_ghost_render();
        }
        // else: background thread is running, wait for it
    }

    // WARM-UP FRAMES: Skip heavy rendering to let panel layout complete
    if (warmup_frames_remaining_ > 0) {
        warmup_frames_remaining_--;
        last_frame_render_ms_ = 1; // Minimal time so adaptation doesn't spike
        return frame_version_ != version_before;
    }

    // SOLID CACHE: Progressive rendering up to current print layer
    if (cache_buf_) {
        if (target_layer > cached_up_to_layer_) {
            // The rim is stamped into the cache as pixels, so appending onto a
            // cache that already carries one leaves white behind wherever the
            // old boundary was — the print grows upward and the stale rim
            // becomes interior. Start over instead. Only reachable while an
            // object is selected, which is a transient interaction.
            if (selection_rim_stamped_) {
                invalidate_solid_cache();
            }

            // Progressive rendering: only render up to layers_per_frame_ at a time
            // This prevents UI freezing during initial load or big jumps
            int from_layer = cached_up_to_layer_ + 1;
            int to_layer = std::min(from_layer + layers_per_frame_ - 1, target_layer);

            // Advance cache only as far as the renderer actually rendered.
            // In streaming mode a transient load miss returns < to_layer so
            // the next frame retries the missing layer.
            cached_up_to_layer_ = render_layers_to_cache(from_layer, to_layer);

            // If we haven't caught up yet, caller should check needs_more_frames()
            // and advance again
            if (cached_up_to_layer_ < target_layer) {
                spdlog::trace(
                    "[GCodeLayerRenderer] Progressive: rendered to layer {}/{}, more needed",
                    cached_up_to_layer_, target_layer);
            }
        } else if (target_layer < cached_up_to_layer_ ||
                   (target_layer == cached_up_to_layer_ && partial_layer_.layer >= 0)) {
            // A part-drawn layer above the target counts as cache past it.
            // Going backwards - need to re-render from scratch (progressively).
            // Same reset as the forward branch above, and it has to be the
            // same one: the rim and the SSAO shading are baked into these
            // pixels, so clearing them without dropping both flags leaves the
            // next pass treating a blank buffer as already decorated.
            invalidate_solid_cache();

            int to_layer = std::min(layers_per_frame_ - 1, target_layer);
            cached_up_to_layer_ = render_layers_to_cache(0, to_layer);
            // Caller checks needs_more_frames() for continuation
        }
        // else: same layer, nothing to add

        if (!cache_build_reported_ && cached_up_to_layer_ >= target_layer &&
            cache_build_start_ms_ != 0) {
            cache_build_reported_ = true;
            spdlog::debug("[GCodeLayerRenderer] Cache build complete: {} layers in {}ms "
                          "({} segments, aa={}, layers_per_frame={})",
                          cached_up_to_layer_ + 1, lv_tick_elaps(cache_build_start_ms_),
                          last_segment_count_,
                          antialias_enabled_.load(std::memory_order_relaxed) ? "on" : "off",
                          layers_per_frame_);
        }

        // Unlike the rim, the hatch is safe to re-stamp onto a grown cache: it
        // keys on the pixel's position, not on the shape's boundary.
        if (selection_.any_excluded() && !exclusion_hatch_stamped_ &&
            cached_up_to_layer_ >= target_layer) {
            helix::gcode::stroke_exclusion_hatch(cache_target(), selection::kHatchPeriodPx,
                                                 selection::kHatchStripePx, sel_palette_.excluded,
                                                 helix::gcode::ChannelOrder::Bgra,
                                                 helix::gcode::RowOrder::TopDown);
            exclusion_hatch_stamped_ = true;
            ssao_cache_valid_ = false;
            note_pixels_changed();
        }

        // SELECTION RIM: derive the white silhouette from the alpha tag.
        //
        // Only on a complete cache — a rim over a half-built stack would
        // trace the top of whatever has been drawn so far. Runs once per
        // build, and only while something is selected.
        if (selection_.any_highlighted() && !selection_rim_stamped_ &&
            cached_up_to_layer_ >= target_layer) {
            const int rim = selection::outline_width_px(cached_width_);
            helix::gcode::stroke_selection_rim(cache_target(), rim, rim, sel_palette_.outline,
                                               helix::gcode::ChannelOrder::Bgra);
            selection_rim_stamped_ = true;
            ssao_cache_valid_ = false;
            note_pixels_changed();
        }

        // Apply SSAO post-processing when enabled and cache is fully built.
        // There is a single buffer, so the only difference between a shaded
        // and an unshaded frame is whether the shading has been applied to it.
        const bool ssao_on = ssao_enabled_.load(std::memory_order_relaxed);
        const bool cache_complete = (cached_up_to_layer_ >= target_layer);
        if (ssao_on && cache_complete && !ssao_cache_valid_) {
            apply_ssao();
        }
        // The wall indexes only serve the build. A new layer arriving later
        // rebuilds the two it reads, which is cheaper than holding them.
        if (cache_complete && std::any_of(crease_slots_.begin(), crease_slots_.end(),
                                          [](const CreaseSlot& c) { return c.layer >= 0; })) {
            reset_crease_grids();
        }
    }

    built = true;

    const bool changed = frame_version_ != version_before;
    if (changed) {
        // An image source with changed pixels must not be served from a decoded copy.
        if (cache_buf_) {
            lv_image_cache_drop(cache_buf_);
        }
        if (ghost_buf_) {
            lv_image_cache_drop(ghost_buf_);
        }
    }
    return changed;
}

void GCodeLayerRenderer::render(lv_layer_t* layer, const lv_area_t* widget_area) {
    if (widget_area) {
        widget_offset_x_ = widget_area->x1;
        widget_offset_y_ = widget_area->y1;
    }

    const uint32_t start_time = lv_tick_get();
    const bool warming_up = warmup_frames_remaining_ > 0;
    bool built = false;
    advance_cache_step(built);

    const int layer_count = get_layer_count();
    if (layer_count == 0 || current_layer_ < 0 || current_layer_ >= layer_count) {
        return;
    }

    // BLIT: Ghost first (underneath), then solid on top. A warm-up frame shows
    // only the ghost: the solid cache has not started.
    const bool ghost_enabled = ghost_mode_enabled_.load(std::memory_order_relaxed);
    if (ghost_enabled && ghost_buf_) {
        blit_ghost_cache(layer);
    }
    if (warming_up) {
        return;
    }
    blit_cache(layer);

    render_selection_brackets(layer);

    last_render_time_ms_ = lv_tick_get() - start_time;
    // The batch size adapts to the whole frame, blits included: on a board
    // with software blits they are most of it.
    if (built) {
        last_frame_render_ms_ = last_render_time_ms_;
        adapt_layers_per_frame();
    }
    if (current_layer_ != last_rendered_layer_ || last_render_time_ms_ > 50) {
        spdlog::trace("[GCodeLayerRenderer] Layer {}: {}ms (cached_up_to={}, lpf={})",
                      current_layer_, last_render_time_ms_, cached_up_to_layer_, layers_per_frame_);
        last_rendered_layer_ = current_layer_;
    }
}

lv_area_t GCodeLayerRenderer::model_frame_area() const {
    const int32_t src_w = cache_buf_ ? cached_width_ : ghost_cached_width_;
    const int32_t src_h = cache_buf_ ? cached_height_ : ghost_cached_height_;
    const lv_area_t whole = {0, 0, std::max<int32_t>(0, src_w - 1),
                             std::max<int32_t>(0, src_h - 1)};
    if (!bounds_valid_ || src_w <= 0 || src_h <= 0) {
        return whole;
    }
    if (model_area_valid_ && model_area_version_ == frame_version_) {
        return model_area_;
    }
    // The corners of the box auto_fit() framed, through the projection the
    // cache was drawn with.
    const AABB box{glm::vec3(bounds_min_x_, bounds_min_y_, bounds_min_z_),
                   glm::vec3(bounds_max_x_, bounds_max_y_, bounds_max_z_)};
    const TransformParams transform = capture_transform_params();
    lv_area_t area = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    for (const glm::vec3& corner : box.corners()) {
        const glm::ivec2 p = world_to_screen_raw(transform, corner.x, corner.y, corner.z);
        area.x1 = std::min(area.x1, p.x);
        area.y1 = std::min(area.y1, p.y);
        area.x2 = std::max(area.x2, p.x);
        area.y2 = std::max(area.y2, p.y);
    }
    if (!lv_area_intersect(&area, &area, &whole)) {
        area = whole;
    }
    model_area_ = area;
    model_area_version_ = frame_version_;
    model_area_valid_ = true;
    return area;
}

bool GCodeLayerRenderer::draw_frame_scaled(lv_layer_t* layer, const lv_area_t& dest) const {
    const bool solid_ready = cache_buf_ && cached_up_to_layer_ >= 0;
    const bool ghost_ready = ghost_buf_ && ghost_mode_enabled_.load(std::memory_order_relaxed) &&
                             (!cache_buf_ || (ghost_cached_width_ == cached_width_ &&
                                              ghost_cached_height_ == cached_height_));
    if (!layer || (!solid_ready && !ghost_ready)) {
        return false;
    }
    const int32_t src_w = solid_ready ? cached_width_ : ghost_cached_width_;
    const int32_t src_h = solid_ready ? cached_height_ : ghost_cached_height_;
    const ContainPlacement place = contain_fit_crop(model_frame_area(), src_w, src_h, dest);
    if (!place.valid) {
        return false;
    }
    const int32_t scale = place.scale;
    const lv_area_t& coords = place.coords;

    lv_area_t clip;
    if (!lv_area_intersect(&clip, &layer->_clip_area, &dest)) {
        return true;
    }
    const lv_area_t saved_clip = layer->_clip_area;
    layer->_clip_area = clip;
    auto blit = [&](const lv_draw_buf_t* buf, lv_opa_t opa) {
        lv_draw_image_dsc_t dsc;
        lv_draw_image_dsc_init(&dsc);
        dsc.src = buf;
        dsc.opa = opa;
        dsc.scale_x = scale;
        dsc.scale_y = scale;
        dsc.pivot.x = 0;
        dsc.pivot.y = 0;
        lv_draw_image(layer, &dsc, &coords);
    };
    if (ghost_ready) {
        blit(ghost_buf_, kGhostOpa);
    }
    if (solid_ready) {
        blit(cache_buf_, LV_OPA_COVER);
    }
    layer->_clip_area = saved_clip;
    return true;
}

bool GCodeLayerRenderer::needs_more_frames() const {
    int layer_count = get_layer_count();
    if (layer_count == 0) {
        return false;
    }

    int target_layer = std::min(current_layer_, layer_count - 1);

    // A part-drawn layer above the target has to be cleared away.
    if (cached_up_to_layer_ < target_layer || partial_layer_.layer > target_layer) {
        return true;
    }

    // Ghost rendering in background?
    // Keep triggering frames while ghost is building so we can show progress
    if (ghost_mode_enabled_.load(std::memory_order_relaxed) && !ghost_cache_valid_) {
        if (ghost_thread_running_.load() || ghost_thread_ready_.load()) {
            return true;
        }
    }

    return false;
}

bool GCodeLayerRenderer::should_render_segment(const ToolpathSegment& seg) const {
    const bool supports = show_supports_.load(std::memory_order_relaxed);
    const bool extrusions = show_extrusions_.load(std::memory_order_relaxed);
    // The support answer is only read for extrusions, and only matters when the
    // two toggles differ. It costs a name lookup, so ask no sooner.
    const bool support = seg.is_extrusion && supports != extrusions && is_support_segment(seg);
    return segment_drawable(seg, support, supports, extrusions,
                            show_travels_.load(std::memory_order_relaxed));
}

// Transformation - Single Source of Truth

GCodeLayerRenderer::TransformParams GCodeLayerRenderer::capture_transform_params() const {
    return TransformParams{
        .view_mode = get_view_mode(),
        .scale = scale_,
        .offset_x = offset_x_,
        .offset_y = offset_y_,
        .offset_z = offset_z_,
        .canvas_width = canvas_width_,
        .canvas_height = canvas_height_,
        .content_offset_y_percent = content_offset_y_percent_,
    };
}

glm::ivec2 GCodeLayerRenderer::world_to_screen(float x, float y, float z) const {
    TransformParams params = capture_transform_params();
    glm::ivec2 raw = world_to_screen_raw(params, x, y, z);

    // Add widget's screen offset (drawing is in screen coordinates)
    return {raw.x + widget_offset_x_, raw.y + widget_offset_y_};
}

std::string GCodeLayerRenderer::resolve_object_name(int16_t index) const {
    if (index < 0)
        return {};
    if (gcode_) {
        return gcode_->get_object_name(index);
    }
    if (streaming_controller_) {
        return streaming_controller_->get_object_name(index);
    }
    return {};
}

bool GCodeLayerRenderer::is_support_segment(const ToolpathSegment& seg) const {
    if (const std::optional<bool> support = selection_.is_support(seg.object_name_index)) {
        return *support;
    }
    return name_looks_like_support(resolve_object_name(seg.object_name_index));
}

std::optional<std::string> GCodeLayerRenderer::pick_object_at(int screen_x, int screen_y) const {
    if (!gcode_ && !streaming_controller_)
        return std::nullopt;

    int layer_count = get_layer_count();
    if (current_layer_ < 0 || current_layer_ >= layer_count)
        return std::nullopt;

    // Capture transform params (no widget offset for cache coords)
    TransformParams transform = capture_transform_params();
    const glm::vec2 click_pos(static_cast<float>(screen_x), static_cast<float>(screen_y));

    // Stage 1: candidate objects by projected bounding box.
    //
    // render() draws every layer up to current_layer_, so the hit test has to
    // cover the same volume. Testing current_layer_ alone made a full preview
    // unpickable: current_layer_ is then the TOP layer, whose segments are a
    // sliver in one corner, so tap-to-select and long-press-to-exclude both
    // did nothing. Each GCodeObject carries a 3D bounding box accumulated over
    // its whole toolpath, so projecting its 8 corners yields the object's
    // screen footprint for one pass over the object list - no per-pixel
    // buffer, no heap container, and no layer loads. The box covers the whole
    // toolpath, though, and render() stops at current_layer_, so it is clamped
    // to the drawn Z range first: what is not visible must not be pickable.
    //
    // Streaming mode has no object list (set_streaming_controller() clears
    // gcode_), so it falls through to the segment walk with no filter.
    constexpr size_t kMaxCandidates = 32;
    const std::string* candidate_names[kMaxCandidates];
    size_t candidate_count = 0;
    bool candidate_overflow = false;
    const bool objects_known = gcode_ && !gcode_->objects.empty() &&
                               static_cast<size_t>(current_layer_) < gcode_->layers.size();

    if (objects_known) {
        // Only layers 0..current_layer_ are on screen, so an object's pickable
        // volume ends at the top of the current layer no matter how tall its
        // bounding box is. Slack of a tenth of a micron absorbs float noise in
        // the Z the parser stored for a layer versus the Z it stored on that
        // layer's segments - orders of magnitude below the thinnest layer
        // height anyone slices, so it can never admit an undrawn layer.
        constexpr float kZVisibleEpsilonMm = 1e-4f;
        const float visible_top_z =
            gcode_->layers[static_cast<size_t>(current_layer_)].z_height + kZVisibleEpsilonMm;
        const bool supports_hidden = !show_supports_.load(std::memory_order_relaxed);

        for (const auto& [name, obj] : gcode_->objects) {
            const AABB& box = obj.bounding_box;
            // Defined but never extruded (EXCLUDE_OBJECT_DEFINE with no
            // following move): the corners are +/-inf and projecting them
            // yields garbage ints, which would swallow every tap.
            if (box.is_empty())
                continue;

            // Has not started printing: render() has drawn nothing of it, and
            // selecting geometry you cannot see is not a selection - you cannot
            // decide to exclude an object that is not on screen.
            if (box.min.z > visible_top_z)
                continue;

            // Supports hidden, and this object is one. Stage 2 already filters
            // segments through should_render_segment(), but the single-candidate
            // fast path never reaches stage 2, so the check has to live here.
            if (supports_hidden && name_looks_like_support(name))
                continue;

            // Clamp to the drawn Z range before projecting. In FRONT view a
            // higher Z maps higher on screen, so projecting the full box would
            // stretch a partly-printed object's footprint above its drawn top
            // and swallow clicks on empty space.
            const AABB visible{box.min,
                               glm::vec3(box.max.x, box.max.y, std::min(box.max.z, visible_top_z))};

            float min_sx = std::numeric_limits<float>::max();
            float min_sy = std::numeric_limits<float>::max();
            float max_sx = std::numeric_limits<float>::lowest();
            float max_sy = std::numeric_limits<float>::lowest();

            for (const glm::vec3& corner : visible.corners()) {
                glm::ivec2 p = world_to_screen_raw(transform, corner.x, corner.y, corner.z);
                min_sx = std::min(min_sx, static_cast<float>(p.x));
                min_sy = std::min(min_sy, static_cast<float>(p.y));
                max_sx = std::max(max_sx, static_cast<float>(p.x));
                max_sy = std::max(max_sy, static_cast<float>(p.y));
            }

            // Inflated by the same slop the segment test uses, so a tap on the
            // edge of a thin object still lands.
            if (click_pos.x < min_sx - selection::kPickThresholdPx ||
                click_pos.x > max_sx + selection::kPickThresholdPx ||
                click_pos.y < min_sy - selection::kPickThresholdPx ||
                click_pos.y > max_sy + selection::kPickThresholdPx)
                continue;

            if (candidate_count < kMaxCandidates) {
                candidate_names[candidate_count++] = &name;
            } else {
                candidate_overflow = true;
            }
        }

        if (!candidate_overflow) {
            // Outside every footprint: nothing to pick, and no reason to touch
            // a single layer's segments.
            if (candidate_count == 0)
                return std::nullopt;
            // The common case - objects are laid out separated on the plate.
            // O(objects), no segment scan at all.
            if (candidate_count == 1)
                return *candidate_names[0];
        }
    }

    // Overlapping footprints only. On overflow (a degenerate plate with >32
    // objects under one tap) fall back to an unfiltered walk rather than
    // dropping objects on the floor.
    int16_t candidate_indices[kMaxCandidates];
    size_t candidate_index_count = 0;
    const bool restrict_to_candidates = objects_known && !candidate_overflow && candidate_count > 1;

    if (restrict_to_candidates) {
        // Map each candidate to its interned index so the segment loop below
        // compares int16s instead of strings. The name table holds one entry
        // per object, so this is a handful of compares done once per tap.
        for (size_t c = 0; c < candidate_count; ++c) {
            for (size_t i = 0; i < gcode_->object_name_table.size(); ++i) {
                if (gcode_->object_name_table[i] == *candidate_names[c]) {
                    candidate_indices[candidate_index_count++] = static_cast<int16_t>(i);
                    break;
                }
            }
        }
        // Every candidate is unreferenced by any segment, so no segment can
        // ever match one.
        if (candidate_index_count == 0)
            return std::nullopt;
    }

    // Stage 2: disambiguate by segment distance. Walk layers from
    // current_layer_ downward and stop at the first layer that produces any
    // hit, so a tap over a stack picks whatever is actually on top of it.
    for (int layer_idx = current_layer_; layer_idx >= 0; --layer_idx) {
        std::shared_ptr<const ToolpathList> segments_holder;
        const ToolpathList* segments = nullptr;

        if (streaming_controller_) {
            // Cache-only: a hit-test must never seek and parse. We are picking
            // against layers already on screen, which render() has faulted in,
            // so this is a hit in practice; a miss costs one unrecognised tap,
            // whereas loading here froze the UI for seconds on a 2-core board
            // (C2CP6ZAW).
            segments_holder =
                streaming_controller_->try_get_layer_segments(static_cast<size_t>(layer_idx));
            segments = segments_holder.get();
        } else if (gcode_) {
            segments = &gcode_->layers[static_cast<size_t>(layer_idx)].segments;
        }

        // Uncached layer in streaming mode - keep going down.
        if (!segments)
            continue;

        float closest_distance = std::numeric_limits<float>::max();
        int16_t picked_index = -1;

        for (const auto& seg : *segments) {
            if (seg.object_name_index < 0)
                continue;

            if (restrict_to_candidates) {
                bool is_candidate = false;
                for (size_t c = 0; c < candidate_index_count; ++c) {
                    if (candidate_indices[c] == seg.object_name_index) {
                        is_candidate = true;
                        break;
                    }
                }
                if (!is_candidate)
                    continue;
            }

            if (!should_render_segment(seg))
                continue;

            glm::ivec2 p1 = world_to_screen_raw(transform, seg.start.x, seg.start.y, seg.start.z);
            glm::ivec2 p2 = world_to_screen_raw(transform, seg.end.x, seg.end.y, seg.end.z);

            const float dist = point_segment_distance(
                click_pos, glm::vec2(static_cast<float>(p1.x), static_cast<float>(p1.y)),
                glm::vec2(static_cast<float>(p2.x), static_cast<float>(p2.y)));

            if (dist < selection::kPickThresholdPx && dist < closest_distance) {
                closest_distance = dist;
                picked_index = seg.object_name_index;
            }
        }

        // Resolve the winner only - resolve_object_name() returns by value, so
        // calling it per segment would allocate across the whole scan.
        if (picked_index >= 0) {
            std::string name = resolve_object_name(picked_index);
            if (!name.empty())
                return name;
        }
    }

    return std::nullopt;
}

lv_color_t GCodeLayerRenderer::get_segment_color(const ToolpathSegment& seg) const {
    // Highlight is deliberately absent: a selected object keeps its filament
    // color and is marked by the white rim instead. An excluded object keeps its
    // shading but drains to grey; its stripes are a cache pass, not a color.
    lv_color_t base = color_extrusion_;
    if (!seg.is_extrusion) {
        base = color_travel_;
    } else if (is_support_segment(seg)) {
        base = color_support_;
    } else if (tool_palette_.has_tool_colors()) {
        // Per-tool color from palette (multi-color prints or AMS overrides)
        base = tool_palette_.resolve(seg.tool_index, color_extrusion_);
    }
    if (selection_.classify(seg.object_name_index).excluded) {
        return lv_color_hex(selection::excluded_grey(lv_color_to_u32(base) & 0xFFFFFF));
    }
    return base;
}

void GCodeLayerRenderer::render_selection_brackets(lv_layer_t* layer) {
    if (!selection_.any_highlighted() || !gcode_) {
        return;
    }

    for (const auto& object_name : selection_.highlighted()) {
        auto it = gcode_->objects.find(object_name);
        if (it == gcode_->objects.end()) {
            continue;
        }

        const AABB& bbox = it->second.bounding_box;

        // Corner bracket length, shared with the 3D renderers. Zero means the box
        // is empty or too small to bracket legibly.
        const float bracket_len = selection::bracket_arm_length(bbox);
        if (bracket_len == 0.0f) {
            continue;
        }

        lv_draw_line_dsc_t dsc;
        lv_draw_line_dsc_init(&dsc);
        dsc.color = lv_color_hex(sel_palette_.bracket);
        dsc.width = 2;
        dsc.opa = LV_OPA_COVER;

        bbox.for_each_bracket_arm(bracket_len, [&](const glm::vec3& origin, const glm::vec3& tip) {
            glm::ivec2 a = world_to_screen(origin.x, origin.y, origin.z);
            glm::ivec2 b = world_to_screen(tip.x, tip.y, tip.z);
            dsc.p1.x = static_cast<lv_value_precise_t>(a.x);
            dsc.p1.y = static_cast<lv_value_precise_t>(a.y);
            dsc.p2.x = static_cast<lv_value_precise_t>(b.x);
            dsc.p2.y = static_cast<lv_value_precise_t>(b.y);
            lv_draw_line(layer, &dsc);
        });
    }
}

// Background Thread Ghost Rendering
// LVGL drawing APIs are not thread-safe. To avoid blocking the UI during
// ghost cache generation, we render to a raw pixel buffer in a background
// thread using software Bresenham line drawing, then copy to the LVGL
// draw buffer on the main thread when complete.

GCodeLayerRenderer::GhostSnapshot GCodeLayerRenderer::capture_ghost_snapshot() const {
    // Main thread only. Every read below is of a member the main thread owns and
    // may change at any moment; doing them here means the worker gets one
    // internally consistent set rather than whatever happened to be current when
    // it got scheduled.
    GhostSnapshot snap;
    snap.transform = capture_transform_params();
    // The ghost buffer can differ from the display canvas, so the transform is
    // retargeted to it. ghost_raw_* are set just above the call site, and are
    // only ever changed after the worker has been joined.
    snap.transform.canvas_width = ghost_raw_width_;
    snap.transform.canvas_height = ghost_raw_height_;

    snap.selection = selection_;
    snap.tool_palette = tool_palette_;
    snap.palette = sel_palette_;
    snap.color_extrusion = color_extrusion_;
    snap.use_custom_extrusion = use_custom_extrusion_color_;

    snap.show_travels = show_travels_.load(std::memory_order_relaxed);
    snap.show_extrusions = show_extrusions_.load(std::memory_order_relaxed);
    snap.show_supports = show_supports_.load(std::memory_order_relaxed);

    snap.line_width = std::min(helix::gcode::whole_pixel_width(get_extrusion_pixel_width()),
                               kMaxGhostLineWidthPx);
    snap.layer_count = get_layer_count();
    if (streaming_controller_) {
        snap.samples_per_z_row =
            ghost_samples_per_z_row(streaming_controller_->index_throughput_mb_per_cpu_s());
    }
    if (bounds_valid_ && snap.transform.view_mode == ViewMode::FRONT) {
        snap.model_z_rows = front_view_z_rows(bounds_max_z_ - bounds_min_z_, snap.transform.scale);
    }

    snap.gcode = gcode_;
    snap.streaming = streaming_controller_;
    return snap;
}

void GCodeLayerRenderer::start_background_ghost_render() {
    cancel_background_ghost_render();

    int layer_count = get_layer_count();
    if (layer_count == 0) {
        return;
    }

    // The snapshot below projects with the current fit. pump_offscreen_build()
    // reaches here straight after set_canvas_size() dropped it, without the
    // render() that would otherwise re-fit first.
    if (!bounds_valid_) {
        auto_fit();
    }

    // The buffer the worker draws into is the one a published ghost shows.
    destroy_ghost_cache();

    int width = canvas_width_;
    int height = canvas_height_;
    size_t stride = static_cast<size_t>(width) * 4; // ARGB8888 = 4 bytes per pixel
    size_t buffer_size = stride * static_cast<size_t>(height);

    if (ghost_raw_width_ != width || ghost_raw_height_ != height || !ghost_raw_buffer_) {
        // Free first: holding the old buffer through the allocation would
        // briefly cost two.
        ghost_raw_buffer_.reset();
        ghost_raw_buffer_.reset(new (std::nothrow) uint8_t[std::max<size_t>(buffer_size, 4)]);
        if (!ghost_raw_buffer_) {
            spdlog::error("[GCodeLayerRenderer] Failed to allocate ghost buffer {}x{}", width,
                          height);
            ghost_raw_width_ = 0;
            ghost_raw_height_ = 0;
            ghost_raw_stride_ = 0;
            return;
        }
        ghost_raw_width_ = width;
        ghost_raw_height_ = height;
        ghost_raw_stride_ = stride;
        helix::MemoryMonitor::log_now("gcode_ghost_buffer_created");
        log_memory_report("ghost buffer created");
    }

    std::memset(ghost_raw_buffer_.get(), 0, buffer_size);

    ghost_thread_cancel_.store(false);
    ghost_thread_ready_.store(false);
    ghost_layers_done_.store(0);
    ghost_layers_total_.store(0);

    // Claim the running flag BEFORE the worker can exist, never after. The
    // worker clears this same flag when it finishes, and std::thread's
    // constructor is free to run the whole body while this thread is still
    // descheduled — so a store(true) placed after the constructor can land
    // after the worker's store(false) and strand the flag set forever.
    // Nothing recovers from that: render() gates the respawn on the flag
    // being clear, so the ghost never rebuilds, the viewer's "Building
    // preview: N%" label never clears, and frame_complete never fires.
    // Ordering it before the constructor makes the store happen-before the
    // worker by the thread's own guarantee, so the worker's clear always wins.
    ghost_thread_running_.store(true);

    try {
        // Snapshot on THIS thread, then hand it over. std::thread copies the
        // argument on the spawning side, so everything the worker reads was
        // sampled while the main thread still owned it.
        ghost_thread_ = helix::make_background_thread(
            &GCodeLayerRenderer::background_ghost_render_thread, this, capture_ghost_snapshot());
    } catch (const std::system_error& e) {
        // No worker exists to clear the claim above, so unwind it here.
        ghost_thread_running_.store(false);
        spdlog::error("[GCodeLayerRenderer] Failed to start ghost render thread: {}", e.what());
        return;
    }

    spdlog::debug("[GCodeLayerRenderer] Started background ghost render thread ({}x{})", width,
                  height);
}

bool GCodeLayerRenderer::build_ghost_blocking() {
    start_background_ghost_render();
    if (!ghost_thread_.joinable()) {
        return false;
    }
    ghost_thread_.join();
    return ghost_thread_ready_.load();
}

std::vector<uint8_t> GCodeLayerRenderer::copy_ghost_pixels(int& width, int& height) const {
    width = 0;
    height = 0;
    if (!ghost_thread_ready_.load() || !ghost_raw_buffer_) {
        return {};
    }
    width = ghost_raw_width_;
    height = ghost_raw_height_;
    const size_t bytes = ghost_raw_stride_ * static_cast<size_t>(ghost_raw_height_);
    return std::vector<uint8_t>(ghost_raw_buffer_.get(), ghost_raw_buffer_.get() + bytes);
}

std::vector<uint8_t> GCodeLayerRenderer::copy_solid_pixels(int& width, int& height) const {
    width = 0;
    height = 0;
    const helix::gcode::RasterTarget src = cache_target();
    if (!src.data) {
        return {};
    }
    width = src.w;
    height = src.h;
    const size_t row_bytes = static_cast<size_t>(src.w) * 4;
    std::vector<uint8_t> out(row_bytes * static_cast<size_t>(src.h));
    for (int y = 0; y < src.h; ++y) {
        std::memcpy(out.data() + row_bytes * static_cast<size_t>(y),
                    src.data + src.stride * static_cast<size_t>(y), row_bytes);
    }
    return out;
}

void GCodeLayerRenderer::cancel_background_ghost_render() {
    // Signal cancellation and join if the thread is joinable.
    // This handles the case where the thread completed naturally but wasn't
    // joined yet - we MUST join before assigning a new thread or std::terminate() is called.
    ghost_thread_cancel_.store(true);
    if (ghost_thread_.joinable()) {
        ghost_thread_.join();
    }
    ghost_thread_running_.store(false);
    ghost_thread_cancel_.store(false); // Reset for next run
}

// Ghost Build Progress

float GCodeLayerRenderer::get_ghost_build_progress() const {
    if (ghost_thread_ready_.load() || !ghost_thread_running_.load()) {
        return 1.0f;
    }
    const int total = ghost_layers_total_.load();
    if (total <= 0) {
        return 0.0f;
    }
    return std::clamp(static_cast<float>(ghost_layers_done_.load()) / static_cast<float>(total),
                      0.0f, 1.0f);
}

bool GCodeLayerRenderer::is_ghost_build_complete() const {
    return ghost_thread_ready_.load() || ghost_cache_valid_;
}

bool GCodeLayerRenderer::has_ghost_output() const {
    return ghost_cache_valid_;
}

bool GCodeLayerRenderer::is_ghost_build_running() const {
    return ghost_thread_running_.load();
}

bool GCodeLayerRenderer::has_first_output() const {
    return reveal_ready_2d(has_ghost_output(), needs_more_frames(), is_ghost_build_running());
}

bool GCodeLayerRenderer::pump_offscreen_build(int width, int height) {
    if (width <= 0 || height <= 0) {
        return false;
    }

    // set_canvas_size() drops bounds_valid_, forcing a re-fit on the next
    // render. This runs on a repeating tick, so only call it when the size has
    // actually moved; otherwise every tick would invalidate a fit that is
    // already correct.
    if (width != canvas_width_ || height != canvas_height_) {
        set_canvas_size(width, height);
    }

    if (!ghost_mode_enabled_.load(std::memory_order_relaxed)) {
        return has_first_output();
    }

    ensure_ghost_cache(width, height);

    // Same ordering render() uses: take a finished result before considering a
    // respawn, so a completed build is never thrown away and restarted.
    if (!ghost_cache_valid_) {
        if (ghost_thread_ready_.load()) {
            publish_ghost_build();
        } else if (!ghost_thread_running_.load()) {
            start_background_ghost_render();
        }
    }

    return has_first_output();
}

void GCodeLayerRenderer::background_ghost_render_thread(GhostSnapshot snap) {
    // Works with both full-file mode (snap.gcode) and streaming mode (snap.streaming).
    if (!ghost_raw_buffer_ || (!snap.gcode && !snap.streaming)) {
        ghost_thread_running_.store(false);
        return;
    }

    // Use std::chrono for timing - lv_tick_get() is not thread-safe
    auto start_time = std::chrono::steady_clock::now();
    size_t segments_rendered = 0;
    const int total_layers = snap.layer_count;

    // THREAD SAFETY
    //
    // Everything non-atomic this function needs was captured by
    // capture_ghost_snapshot() on the MAIN thread before the thread was spawned.
    // Read it from `snap`, never from a member.
    //
    // The members that remain legal to touch below are all safe by construction:
    //   - ghost_thread_cancel_ / ghost_thread_ready_ / ghost_thread_running_ and
    //     the ghost_layers_done_ / ghost_layers_total_ progress counters, which
    //     are atomics
    //   - ghost_raw_buffer_ and its dimensions, which are only reallocated by
    //     start_background_ghost_render() after it has joined this thread
    // Anything else is a data race: the main thread is free to write the
    // colors, palette and transform while this runs.
    const TransformParams& transform = snap.transform;
    const bool local_show_travels = snap.show_travels;
    const bool local_show_extrusions = snap.show_extrusions;
    const bool local_show_supports = snap.show_supports;
    const lv_color_t local_color_extrusion = snap.color_extrusion;
    const GCodeColorPalette& local_tool_palette = snap.tool_palette;
    const int local_line_width = snap.line_width;
    const selection::Palette local_palette = snap.palette;

    // Not const: in streaming mode the loop below grows the merged name table as
    // it loads layers, and the index map has to follow or a newly interned
    // excluded object would stop being dimmed.
    SelectionState& local_selection = snap.selection;
    size_t local_name_table_size = 0;

    auto* local_streaming = snap.streaming;
    auto* local_gcode = snap.gcode;

    // Local object name resolver using the snapshot (not member fields)
    auto local_resolve_name = [local_gcode, local_streaming](int16_t index) -> std::string {
        if (index < 0)
            return {};
        if (local_gcode)
            return local_gcode->get_object_name(index);
        if (local_streaming)
            return local_streaming->get_object_name(index);
        return {};
    };

    // The snapshot's index map answers for every object it has seen; one
    // interned by a layer this walk loaded is resolved by name.
    auto is_support_object = [&](int16_t index) -> bool {
        if (const std::optional<bool> support = local_selection.is_support(index)) {
            return *support;
        }
        return name_looks_like_support(local_resolve_name(index));
    };

    // The draw rule lives in segment_drawable(); this wrapper only feeds it the
    // thread-safe snapshot values the worker captured at spawn. Support is
    // resolved for extrusions only: travels never read it.
    auto local_should_render = [&](const ToolpathSegment& seg) -> bool {
        const bool support = seg.is_extrusion && is_support_object(seg.object_name_index);
        return segment_drawable(seg, support, local_show_supports, local_show_extrusions,
                                local_show_travels);
    };

    // Compute ghost colors once from the captured base color. First wash the base
    // toward white (pale/faded preview, distinct from the saturated printed layers),
    // then apply per-feature brightness. ARGB8888: A in high byte, RGB lower. Full
    // alpha here — the translucency is applied at blit time. Infill is dimmed;
    // walls keep full washed brightness (silhouette).
    const uint8_t wash_r = wash_to_white(local_color_extrusion.red, kGhostWashPercent);
    const uint8_t wash_g = wash_to_white(local_color_extrusion.green, kGhostWashPercent);
    const uint8_t wash_b = wash_to_white(local_color_extrusion.blue, kGhostWashPercent);

    uint8_t ghost_r = wash_r * kGhostInfillBrightPercent / 100;
    uint8_t ghost_g = wash_g * kGhostInfillBrightPercent / 100;
    uint8_t ghost_b = wash_b * kGhostInfillBrightPercent / 100;
    uint8_t ghost_a = 255; // Full alpha; blit_ghost_cache() applies the translucency
    uint32_t ghost_color = (ghost_a << 24) | (ghost_r << 16) | (ghost_g << 8) | ghost_b;

    uint8_t wall_r = wash_r * kGhostWallBrightPercent / 100;
    uint8_t wall_g = wash_g * kGhostWallBrightPercent / 100;
    uint8_t wall_b = wash_b * kGhostWallBrightPercent / 100;
    uint32_t ghost_wall_color = (255u << 24) | (wall_r << 16) | (wall_g << 8) | wall_b;

    // Render the ghost to the raw buffer.
    //
    // How many layers this visits depends on where they come from. Full load
    // dereferences a layer that is already parsed and resident, so it walks all
    // of them. Streaming seeks and parses each one off disk, so walking all of
    // them would re-parse the entire file behind the UI - which is what pinned a
    // core for minutes on a 133MB file once large files moved onto streaming.
    // There the pass is bounded to an even sample that still spans the model.
    // See gcode_ghost_sampling.h.
    // The budget is the rows the model's own Z extent spans on this canvas,
    // capped by the ghost buffer's height: between two samples a row apart,
    // every layer is painted over by the next.
    const GhostSamplePlan ghost_plan = plan_ghost_sampling_budget(
        total_layers, local_streaming != nullptr,
        ghost_model_budget(transform.canvas_height, snap.model_z_rows, snap.samples_per_z_row));
    if (local_streaming && ghost_plan.step > 1) {
        spdlog::debug("[GCodeLayerRenderer] Ghost sampling {} of {} layers (every {})",
                      ghost_plan.count, total_layers, ghost_plan.step);
    }
    ghost_layers_total_.store(ghost_plan.count);

    for (int sample = 0; sample < ghost_plan.count; ++sample) {
        const int layer_idx = sample * ghost_plan.step;
        if (ghost_thread_cancel_.load()) {
            spdlog::debug("[GCodeLayerRenderer] Ghost render cancelled at layer {}/{}", layer_idx,
                          total_layers);
            ghost_thread_running_.store(false);
            return;
        }

        // Get segments from appropriate source
        // CRITICAL: For streaming mode, hold shared_ptr to keep data alive during iteration.
        // This prevents use-after-free if cache evicts the layer while we're iterating.
        std::shared_ptr<const ToolpathList> segments_holder;
        const ToolpathList* segments = nullptr;

        if (local_streaming) {
            // Streaming mode: get segments from controller (returns shared_ptr).
            // Deliberately the non-prefetching load: this walk strides past its
            // neighbors, so warming them is a batch of seek-and-parses the
            // prefetch worker performs for nothing - and on a two-core board
            // that worker is running on the core the UI thread needs.
            segments_holder =
                local_streaming->load_layer_segments_no_prefetch(static_cast<size_t>(layer_idx));
            segments = segments_holder.get();
        } else if (local_gcode) {
            segments = &local_gcode->layers[layer_idx].segments;
        }

        if (!segments)
            continue;

        // Loading the layer above may have interned new object names. Poll the size
        // (cheap) and re-snapshot only when it grew.
        if (local_streaming) {
            if (local_streaming->object_name_table_size() != local_name_table_size) {
                const std::vector<std::string> table =
                    local_streaming->object_name_table_snapshot();
                local_name_table_size = table.size();
                local_selection.rebuild_index_map(table);
            }
        }

        for (const auto& seg : *segments) {
            if (!local_should_render(seg))
                continue;

            // Use unified world_to_screen_raw - includes content offset!
            glm::ivec2 p1 = world_to_screen_raw(transform, seg.start.x, seg.start.y, seg.start.z);
            glm::ivec2 p2 = world_to_screen_raw(transform, seg.end.x, seg.end.y, seg.end.z);

            if (p1.x == p2.x && p1.y == p2.y)
                continue;

            // Solid/visible surfaces stay at full washed brightness; only sparse infill
            // is dimmed to near-invisible so the shell reads as see-through.
            const bool is_solid = is_ghost_solid_surface(seg.feature_type);
            const int bright_pct = is_solid ? kGhostWallBrightPercent : kGhostInfillBrightPercent;

            // Per-segment ghost color (tool palette or single color)
            uint32_t seg_color = is_solid ? ghost_wall_color : ghost_color;
            if (local_tool_palette.has_tool_colors()) {
                lv_color_t tc = local_tool_palette.resolve(seg.tool_index, local_color_extrusion);
                uint8_t tr = wash_to_white(tc.red, kGhostWashPercent) * bright_pct / 100;
                uint8_t tg = wash_to_white(tc.green, kGhostWashPercent) * bright_pct / 100;
                uint8_t tb = wash_to_white(tc.blue, kGhostWashPercent) * bright_pct / 100;
                seg_color = (255u << 24) | (tr << 16) | (tg << 8) | tb;
            }
            // Same tags the solid cache applies, for the same reason: the rim and
            // the hatch are derived from them once the buffer is complete. The
            // ghost is what is visible for most of a print, so a cue that skipped
            // it would be a cue you cannot see.
            const SelectionFlags ghost_sel = local_selection.classify(seg.object_name_index);
            const auto ghost_style =
                selection::resolve(ghost_sel.excluded, ghost_sel.highlighted, seg.is_extrusion);
            if (ghost_style.grey) {
                seg_color = selection::excluded_grey(seg_color & 0xFFFFFF);
            }
            seg_color = (static_cast<uint32_t>(ghost_style.opa) << 24) | (seg_color & 0xFFFFFF);

            helix::gcode::thick_line(ghost_target(), p1.x, p1.y, p2.x, p2.y, seg_color,
                                     local_line_width, helix::gcode::Aa::Off);
            ++segments_rendered;
        }

        // A streamed layer costs a seek and a parse. Hand the core back between
        // them: this thread is competing with the UI thread for one of two, and
        // an uninterrupted pass leaves touch unserviced for its whole duration.
        // Full load walks resident memory and needs no such yield.
        if (local_streaming) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kGhostStreamYieldMs));
        }
        ghost_layers_done_.store(sample + 1);
    }

    // The ghost buffer is rendered whole on every pass, so the rim can be stamped
    // straight into it with no staleness to manage — unlike the solid cache,
    // which grows a layer at a time.
    if (local_selection.any_excluded()) {
        helix::gcode::stroke_exclusion_hatch(ghost_target(), selection::kHatchPeriodPx,
                                             selection::kHatchStripePx, local_palette.excluded,
                                             helix::gcode::ChannelOrder::Bgra,
                                             helix::gcode::RowOrder::TopDown);
    }
    if (local_selection.any_highlighted()) {
        helix::gcode::stroke_selection_rim(ghost_target(),
                                           selection::outline_width_px(ghost_raw_width_),
                                           selection::outline_width_px(ghost_raw_width_),
                                           local_palette.outline, helix::gcode::ChannelOrder::Bgra);
    }

    ghost_thread_ready_.store(true);
    ghost_thread_running_.store(false);

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start_time)
                       .count();
    spdlog::debug(
        "[GCodeLayerRenderer] Background ghost render complete: {} of {} layers, {} segments "
        "in {}ms",
        ghost_plan.count, total_layers, segments_rendered, elapsed);
}

void GCodeLayerRenderer::publish_ghost_build() {
    if (!ghost_thread_ready_.load() || !ghost_raw_buffer_) {
        return;
    }
    ghost_thread_ready_.store(false); // Consumed

    // A build for a canvas that has since been resized is discarded; the next
    // frame starts one at the new size.
    if (ghost_raw_width_ != canvas_width_ || ghost_raw_height_ != canvas_height_) {
        spdlog::debug("[GCodeLayerRenderer] Ghost built at {}x{}, canvas is now {}x{}: rebuilding",
                      ghost_raw_width_, ghost_raw_height_, canvas_width_, canvas_height_);
        // Nothing else restarts it: the frame gate asks for frames only while a
        // build is running or ready.
        start_background_ghost_render();
        return;
    }

    // The worker is finished with the buffer: ghost_thread_ready_ is set after
    // its last write, and start_background_ghost_render() joins and releases
    // this view before the next build writes it.
    const size_t bytes = ghost_raw_stride_ * static_cast<size_t>(ghost_raw_height_);
    if (lv_draw_buf_init(&ghost_view_, static_cast<uint32_t>(ghost_raw_width_),
                         static_cast<uint32_t>(ghost_raw_height_), LV_COLOR_FORMAT_ARGB8888,
                         static_cast<uint32_t>(ghost_raw_stride_), ghost_raw_buffer_.get(),
                         static_cast<uint32_t>(bytes)) != LV_RESULT_OK) {
        spdlog::error("[GCodeLayerRenderer] Could not wrap the ghost buffer ({}x{})",
                      ghost_raw_width_, ghost_raw_height_);
        return;
    }
    // MODIFIABLE, as a created buffer has: the pixels change on every rebuild.
    // Not ALLOCATED: that marks a buffer lv_draw_buf_destroy() may free, and
    // this header is a member over memory ghost_raw_buffer_ owns.
    ghost_view_.header.flags = LV_IMAGE_FLAGS_MODIFIABLE;
    ghost_buf_ = &ghost_view_;
    ghost_cached_width_ = ghost_raw_width_;
    ghost_cached_height_ = ghost_raw_height_;
    ghost_cache_valid_ = true;
    note_pixels_changed();

    spdlog::debug("[GCodeLayerRenderer] Published ghost ({}x{})", ghost_cached_width_,
                  ghost_cached_height_);
    log_memory_report("ghost published");
}

helix::gcode::RasterTarget GCodeLayerRenderer::cache_target() const {
    if (!cache_buf_) {
        return {};
    }
    return {static_cast<uint8_t*>(cache_buf_->data), static_cast<size_t>(cache_buf_->header.stride),
            cached_width_, cached_height_};
}

helix::gcode::RasterTarget GCodeLayerRenderer::ghost_target() const {
    return {ghost_raw_buffer_.get(), ghost_raw_stride_, ghost_raw_width_, ghost_raw_height_};
}

float GCodeLayerRenderer::get_extrusion_pixel_width() const {
    float width_mm = kDefaultExtrusionWidthMm;

    if (gcode_) {
        // Full-file mode: prefer extrusion_width_mm, then nozzle_diameter_mm
        if (gcode_->extrusion_width_mm > 0.0f) {
            width_mm = gcode_->extrusion_width_mm;
        } else if (gcode_->nozzle_diameter_mm > 0.0f) {
            width_mm = gcode_->nozzle_diameter_mm;
        }
    }
    // Streaming mode: no metadata available, use default 0.4mm

    const float pixel_width = width_mm * scale_;
    const float clamped = std::max(pixel_width, kMinExtrusionPixelWidth);
    spdlog::trace("[GCodeLayerRenderer] extrusion width: {}mm * scale {} = {}px (clamped {})",
                  width_mm, scale_, pixel_width, clamped);
    return clamped;
}

// Configuration

void GCodeLayerRenderer::load_config() {
    auto* config = Config::get_instance();

    // Load layers_per_frame: 0 = adaptive, 1-100 = fixed
    config_layers_per_frame_ = config->get<int>("/gcode_viewer/layers_per_frame", 0);
    config_layers_per_frame_ = std::clamp(config_layers_per_frame_, 0, kMaxLayersPerFrame);

    if (config_layers_per_frame_ > 0) {
        layers_per_frame_ =
            std::clamp(config_layers_per_frame_, kMinLayersPerFrame, kMaxLayersPerFrame);
        spdlog::info("[GCodeLayerRenderer] Using fixed layers_per_frame: {}", layers_per_frame_);
    } else {
        // Adaptive mode - start with default, adjust based on render time
        layers_per_frame_ = kDefaultLayersPerFrame;
        spdlog::debug("[GCodeLayerRenderer] Using adaptive layers_per_frame (starting at {})",
                      layers_per_frame_);
    }

    // Load adaptive target (only used when config_layers_per_frame_ == 0)
    adaptive_target_ms_ =
        config->get<int>("/gcode_viewer/adaptive_layer_target_ms", kDefaultAdaptiveTargetMs);
    adaptive_target_ms_ = std::clamp(adaptive_target_ms_, 1, 100); // Sensible bounds

    spdlog::debug("[GCodeLayerRenderer] Adaptive target: {}ms", adaptive_target_ms_);

    auto mem_info = ::helix::get_system_memory_info();
    is_constrained_device_ = mem_info.is_constrained_device();

    if (is_constrained_device_) {
        max_layers_per_frame_ = kConstrainedMaxLpf;
        if (config_layers_per_frame_ == 0) { // Adaptive mode
            layers_per_frame_ = kConstrainedStartLpf;
        }
        spdlog::info(
            "[GCodeLayerRenderer] Constrained device detected: lpf capped at {}, starting at {}",
            max_layers_per_frame_, layers_per_frame_);
    }
}

int next_adaptive_layers_per_frame(int lpf, uint32_t frame_ms, int target_ms, float growth_cap,
                                   int max_lpf) {
    constexpr int kMinLpf = 1;
    if (frame_ms == 0 || target_ms <= 0) {
        return std::clamp(lpf, kMinLpf, std::max(kMinLpf, max_lpf));
    }
    const auto target = static_cast<uint32_t>(target_ms);
    int next = lpf;
    if (frame_ms < target) {
        float ratio =
            std::min(static_cast<float>(target_ms) / static_cast<float>(frame_ms), growth_cap);
        int scaled = static_cast<int>(static_cast<float>(lpf) * ratio);
        // Averaging smooths the climb; the +1 floor keeps it moving at small values,
        // where both the scaling and the average round back to lpf.
        next = std::max(lpf + 1, (lpf + scaled) / 2);
    } else if (frame_ms > target * 2) {
        float ratio = static_cast<float>(target_ms) / static_cast<float>(frame_ms);
        next = static_cast<int>(static_cast<float>(lpf) * ratio);
    } else if (frame_ms > target) {
        next = lpf * 3 / 4;
    }
    return std::clamp(next, kMinLpf, std::max(kMinLpf, max_lpf));
}

void GCodeLayerRenderer::adapt_layers_per_frame() {
    if (config_layers_per_frame_ != 0) {
        return;
    }

    if (last_frame_render_ms_ == 0) {
        return;
    }

    int old_lpf = layers_per_frame_;
    layers_per_frame_ = next_adaptive_layers_per_frame(
        layers_per_frame_, last_frame_render_ms_, adaptive_target_ms_,
        is_constrained_device_ ? kConstrainedGrowthCap : kGrowthCap, max_layers_per_frame_);

    if (layers_per_frame_ != old_lpf) {
        spdlog::trace("[GCodeLayerRenderer] Adaptive lpf: {} -> {} (render={}ms, target={}ms)",
                      old_lpf, layers_per_frame_, last_frame_render_ms_, adaptive_target_ms_);
    }
}

} // namespace gcode
} // namespace helix

#endif // HELIX_HAS_GCODE_VIEWER
