// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Topology renderers for the filament_path_canvas widget. Three layouts:
//
//   LINEAR/HUB (render_linear_hub) — the classic AMS detail view: entry lanes
//   → prep sensors → merge (fan into HUB, or butt into the LINEAR selector) →
//   hub/selector box → output sensor → buffer → bypass merge → toolhead
//   sensor → nozzle.
//
//   PARALLEL (render_parallel) — tool changers: every slot is an independent
//   column (entry → sensor → own toolhead + badge).
//
//   MIXED (render_mixed) — HTLF-style: some lanes run direct to their own
//   nozzle, others fan into a shared hub feeding one nozzle.
//
// All three paint one route plan (ui_filament_path_plan.cpp) with the layered
// painter, then draw their boxes and glyphs over it. Each derives a per-draw
// "frame" (layout Ys, resolved colors, per-slot states) once. LINEAR/HUB stores the active route's
// filled prefix in FilamentPathData::path_cache, and the hub/buffer/bypass boxes record their hit
// rects — see ui_filament_path_internal.h ("render → record").
//
// The DRAW_POST animation overlays (flow chevrons, heat glow, moving tip) live at
// the bottom of this file; they replay the recorded path each frame without
// re-running the heavyweight render.

#include "ui_filament_path_internal.h"
#include "ui_filament_path_plan.h"

#include "baked_art.h"
#include "helix/ui/text_metrics.h"
#include "helix_psram_attr.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

namespace helix::ui::fpath {

// Shared per-draw derivations

BaseGeometry compute_base_geometry(lv_obj_t* obj, const FilamentPathData* data) {
    BaseGeometry g;
    lv_area_t obj_coords;
    lv_obj_get_coords(obj, &obj_coords);
    g.x_off = obj_coords.x1;
    g.y_off = obj_coords.y1;
    g.width = lv_area_get_width(&obj_coords);
    g.height = lv_area_get_height(&obj_coords);
    g.slot_count = data->slot_count;
    // A row of lanes wider than its container scrolls sideways in it: the path is laid out as
    // wide as the row, past the canvas by what the row has out of view on each side, and the
    // canvas shows the part under the lanes in view.
    const RowOverflow over = data->slot_grid ? lane_row_overflow(data->slot_grid) : RowOverflow{};
    g.x_off -= over.before;
    g.width += over.before + over.after;

    int count = LV_MIN(g.slot_count, FilamentPathData::kMaxSlots);
    for (int i = 0; i < count; i++) {
        g.slot_x[i] = g.x_off + get_slot_x(data, i, g.x_off);
    }
    if (over.before + over.after > 0) {
        for (int i = 1; i < count; i++) {
            const int32_t gap = LV_ABS(g.slot_x[i] - g.slot_x[i - 1]);
            g.scroll_pitch = g.scroll_pitch > 0 ? LV_MIN(g.scroll_pitch, gap) : gap;
        }
    }
    if (data->slot_grid && data->lane_entry_offset != INT32_MIN) {
        lv_area_t grid;
        lv_obj_get_coords(data->slot_grid, &grid);
        g.lane_entry_y = grid.y1 + data->lane_entry_offset;
    }

    // Center X: prefer midpoint of slot bounds so hub/selector/nozzle stay
    // aligned with the spool grid even when the grid is narrower than the
    // canvas (e.g. environment indicator present).
    if (g.slot_count >= 2) {
        g.center_x = (g.slot_x[0] + g.slot_x[g.slot_count - 1]) / 2;
    } else if (g.slot_count == 1) {
        g.center_x = g.slot_x[0];
    } else {
        g.center_x = g.x_off + g.width / 2;
    }
    return g;
}

SlotRenderStates compute_slot_render_states(const FilamentPathData* data) {
    SlotRenderStates states{};
    int count = LV_MIN(data->slot_count, FilamentPathData::kMaxSlots);
    for (int i = 0; i < count; i++) {
        SlotRenderState& s = states[i];

        // Per-slot installed filament (default).
        if (data->slot_filament_states[i].segment != PathSegment::NONE) {
            s.has_filament = true;
            s.color = lv_color_hex(data->slot_filament_states[i].color);
            s.segment = data->slot_filament_states[i].segment;
        }

        // Active slot overrides with current load/unload state when present.
        // SPOOL reports no strand in the path, so it cannot show filament the
        // slot's own report says is not there: an empty active lane stays empty.
        s.is_mounted = (i == data->active_slot);
        const auto active_seg = static_cast<PathSegment>(data->filament_segment);
        const bool strand_in_path = active_seg > PathSegment::SPOOL;
        if (s.is_mounted && active_seg != PathSegment::NONE && (strand_in_path || s.has_filament)) {
            s.has_filament = true;
            s.color = lv_color_hex(data->filament_color);
            s.segment = static_cast<PathSegment>(data->filament_segment);
        }

        s.has_error = data->slot_has_error[i];
#if HELIX_HAS_PATH_SENSORS
        if (i == data->sensor_marks.slot) {
            s.sensors_disabled = data->sensor_marks.disabled;
            s.sensor_conflict = data->sensor_marks.conflict;
            s.sensor_homing = data->sensor_marks.homing;
        }
#endif
        s.at_sensor = s.has_filament && (s.segment >= PathSegment::TOOLHEAD);
        s.at_nozzle = s.has_filament && (s.segment >= PathSegment::NOZZLE);
    }
    return states;
}

// Check if a segment should be drawn as "active" (filament present at or past it)
bool is_segment_active(PathSegment segment, PathSegment filament_segment) {
    return static_cast<int>(segment) <= static_cast<int>(filament_segment) &&
           filament_segment != PathSegment::NONE;
}

PathPlan& plan_scratch() {
    static HELIX_PSRAM_BSS PathPlan plan;
    return plan;
}

// The lane the unit moves on its own: its route as far as it stays painted, kept for the
// animation pass. Every topology plans one route per lane, in lane order.
void cache_lane_motion(FilamentPathData& data, const PathPlan& plan,
                       const SlotRenderStates& states) {
    const int ms = data.anim.lane_motion_slot;
    const bool moving = ms >= 0 && ms < plan.route_count && ms < data.slot_count &&
                        ms < FilamentPathData::kMaxSlots;
    data.path_cache.motion_path = {};
    if (moving) {
        const Route& r = plan.routes[ms];
        for (int i = 0; i < r.path.count && r.style[i].painted; ++i)
            data.path_cache.motion_path.segs[data.path_cache.motion_path.count++] = r.path.segs[i];
    }
    data.path_cache.motion_color = moving ? states[ms].color : lv_color_t{};
    for (int i = 0; i < pg::FilamentPath::kMaxSegs; ++i)
        data.path_cache.motion_shown[i] = moving && i < data.path_cache.motion_path.count;
}

// Streams the lane the unit moves along its cached run, unless @p operation_streams_it.
void draw_lane_motion(lv_obj_t* obj, lv_layer_t* layer, const FilamentPathData& data,
                      bool operation_streams_it) {
    if (data.anim.lane_motion_slot < 0 || data.path_cache.motion_path.count == 0 ||
        operation_streams_it)
        return;
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    pg::FilamentPath run = data.path_cache.motion_path;
    pg::translate_path(run, static_cast<float>(coords.x1 - data.path_cache.origin.x),
                       static_cast<float>(coords.y1 - data.path_cache.origin.y));
    draw_flow(layer, data, run, data.path_cache.motion_color, data.anim.lane_motion_back,
              data.path_cache.motion_shown, nullptr, 0);
}

// Hub box tint priority: error at hub > loaded-filament tint > plain theme
// colors. A buffer fault is the buffer box's to show: it sits downstream.
BoxColors resolve_hub_tint(const FilamentPathData& data, const LinearHubFrame& f,
                           bool has_filament) {
    if (f.has_error && f.error_seg == PathSegment::HUB) {
        // Error at hub — red tint with pulsing error color
        return {ph_blend(f.hub_bg, f.error_color, 0.40f), f.error_color};
    }
    if (!has_filament)
        return {f.hub_bg, f.hub_border};
    // Healthy — subtle filament color tint (use first loaded slot's color)
    lv_color_t tint_color = f.active_color;
    if (data.active_slot < 0) {
        // No active slot — find first slot loaded to hub for tint
        for (int i = 0; i < data.slot_count; i++) {
            if (f.states[i].segment >= PathSegment::HUB) {
                tint_color = f.states[i].color;
                break;
            }
        }
    }
    return {ph_blend(f.hub_bg, tint_color, 0.33f), f.hub_border};
}

namespace {

void warn_if_dropped(const PathPlan& plan) {
    if (plan.dropped <= 0)
        return;
    // Every repaint would repeat it; one line per 10 s is enough to notice.
    static uint32_t last_warn_ms = 0;
    static bool warned = false;
    if (!warned || lv_tick_elaps(last_warn_ms) >= 10000) {
        warned = true;
        last_warn_ms = lv_tick_get();
        spdlog::warn("[FilamentPath] Route plan over budget: {} segment(s)/band(s) dropped",
                     plan.dropped);
    }
}

// PARALLEL topology (tool changers)
// Tool changers have independent toolheads: each slot is a complete tool with
// its own extruder, entry → sensor → own toolhead + badge.

// The two paint passes over the planned tubes: every toolhead glyph, then
// every tool badge, so a neighbouring glyph never covers a badge.
enum class ToolPass : uint8_t { Glyph, Badge };

// One tool's toolhead glyph or badge, drawn over its planned tube.
void draw_parallel_tool(const RenderCtx& ctx, const SlotRenderStates& states, int i,
                        const ParallelRows& rows, ToolPass pass) {
    const FilamentPathData* data = ctx.data;
    int32_t slot_x = parallel_head_x(*data, ctx.geo, rows, i);
    const SlotRenderState& s = states[i];
    const int32_t toolhead_y = rows.toolhead_y;
    const int32_t tool_scale = rows.tool_scale;

    if (pass == ToolPass::Badge) {
        char tool_label[16];
        int tool = (data->mapped_tool[i] >= 0) ? data->mapped_tool[i] : i;
        format_tool_badge_label(data, i, tool, tool_label, sizeof(tool_label));
        draw_tool_badge(ctx, slot_x + path_toolhead_inlet(toolhead_y, tool_scale).dx, toolhead_y,
                        tool_scale, tool_label);
        return;
    }

    // Nozzle color only when filament actually reaches the nozzle
    std::optional<lv_color_t> noz_color;
    if (s.at_nozzle)
        noz_color = s.color;

    // Docked toolheads rendered at reduced opacity to visually distinguish from active
    lv_opa_t toolhead_opa = s.is_mounted ? LV_OPA_COVER : LV_OPA_40;

    // Flow particles for the active slot are painted separately in
    // draw_animation_parallel (DRAW_POST) so per-frame ticks don't bust the
    // overlay canvas cache.
    draw_toolhead(ctx.layer, slot_x + path_toolhead_inlet(toolhead_y, tool_scale).dx, toolhead_y,
                  noz_color, tool_scale, toolhead_opa, data->head_extruder[i]);
}

// A fed lane's upstream caption, centered on the row its prep sensor band would take (a lane
// with an upstream has no prep sensor of its own, so the row is free), on a backing of the
// canvas's own color so its tube does not strike through the text.
void draw_upstream_captions(const RenderCtx& ctx, const ParallelRows& rows) {
    const FilamentPathData* data = ctx.data;
    const lv_font_t* font = data->theme.label_font;
    if (!font)
        return;
    const int32_t font_h = lv_font_get_line_height(font);
    constexpr int32_t kBackingPad = 2;
    for (int i = 0; i < LV_MIN(data->slot_count, FilamentPathData::kMaxSlots); i++) {
        const char* caption = data->slot_upstream_caption[i];
        if (!caption[0])
            continue;
        const int32_t half_col = (ctx.geo.slot_count > 1)
                                     ? (ctx.geo.slot_x[1] - ctx.geo.slot_x[0]) / 2
                                     : ctx.geo.width / 2;
        const int32_t top = rows.prep_y - font_h / 2;
        const int32_t half_text =
            std::min(half_col, (helix::ui::text_width(caption, font) + 1) / 2 + kBackingPad);
        lv_draw_rect_dsc_t backing;
        lv_draw_rect_dsc_init(&backing);
        backing.bg_color = data->theme.color_bg;
        backing.bg_opa = LV_OPA_COVER;
        backing.radius = kBackingPad;
        const lv_area_t back = {ctx.geo.slot_x[i] - half_text, top, ctx.geo.slot_x[i] + half_text,
                                top + font_h - 1};
        lv_draw_rect(ctx.layer, &backing, &back);
        lv_draw_label_dsc_t dsc;
        lv_draw_label_dsc_init(&dsc);
        dsc.color = data->theme.color_muted;
        dsc.font = font;
        dsc.align = LV_TEXT_ALIGN_CENTER;
        dsc.text = caption;
        const lv_area_t area = {ctx.geo.slot_x[i] - half_col, top, ctx.geo.slot_x[i] + half_col,
                                top + font_h};
        lv_draw_label(ctx.layer, &dsc, &area);
    }
}

void render_parallel(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data) {
    RenderCtx ctx{layer, data, compute_base_geometry(obj, data)};
    PathPlan& plan = plan_scratch();
    plan_parallel(*data, ctx.geo, plan);
    warn_if_dropped(plan);

    const ParallelRows rows = parallel_rows(*data, ctx.geo);
    const SlotRenderStates states = compute_slot_render_states(data);
    const int tools = LV_MIN(data->slot_count, FilamentPathData::kMaxSlots);
    // Heads first: each tube is painted over its head, down to the inlet.
    for (int i = 0; i < tools; i++)
        draw_parallel_tool(ctx, states, i, rows, ToolPass::Glyph);
    paint_tubes(layer, plan, tube_palette(*data));
    for (int i = 0; i < tools; i++)
        draw_parallel_tool(ctx, states, i, rows, ToolPass::Badge);
    paint_sensor_marks(layer, plan, *data);
    draw_upstream_captions(ctx, rows);
    data->path_cache.origin = {ctx.geo.x_off, ctx.geo.y_off};
    cache_lane_motion(*data, plan, states);
}

// MIXED topology (HTLF: direct + hub lanes)
// Some lanes go directly to their own nozzle (like PARALLEL), while others
// converge through a hub box to a shared nozzle. Visual layout:
//   [spool0] [spool1] [spool2] [spool3]
//      |        |        |        |       entry lines
//      =        =        =        =       sensor bands
//      |        |         \      /        direct vs angled paths
//      |        |        [HUB]            hub box (hub lanes converge)
//      |        |          |              hub output line
//     (T0)    (T2)       (T1)             nozzles + tool labels

// The shared hub toolhead and its tool badge.
void draw_mixed_shared_toolhead(const RenderCtx& ctx, const MixedFrame& f, ToolPass pass) {
    const FilamentPathData* data = ctx.data;
    const ThemeCache& theme = data->theme;

    // Check if any hub lane has filament at nozzle
    bool any_hub_at_nozzle = false;
    lv_color_t hub_nozzle_color = theme.color_idle;
    int hub_tool = (f.first_hub_lane >= 0 && data->mapped_tool[f.first_hub_lane] >= 0)
                       ? data->mapped_tool[f.first_hub_lane]
                       : (f.first_hub_lane >= 0 ? f.first_hub_lane : 0);
    // Lane whose extruder identity names this shared toolhead. Every hub-routed
    // lane feeds the same extruder, so any of them answers; the loaded one is
    // preferred only because the legacy T-label follows it.
    int hub_badge_lane = f.first_hub_lane;

    for (int j = 0; j < data->slot_count; j++) {
        if (!data->slot_is_hub_routed[j])
            continue;
        const SlotRenderState& sj = f.states[j];
        if (sj.segment >= PathSegment::NOZZLE) {
            any_hub_at_nozzle = true;
            hub_nozzle_color = sj.color;
            hub_tool = (data->mapped_tool[j] >= 0) ? data->mapped_tool[j] : j;
            hub_badge_lane = j;
            break;
        }
    }

    if (pass == ToolPass::Badge) {
        char tool_label[16];
        format_tool_badge_label(data, hub_badge_lane, hub_tool, tool_label, sizeof(tool_label));
        draw_tool_badge(ctx, f.shared_head_x + path_toolhead_inlet(f.toolhead_y, f.tool_scale).dx,
                        f.toolhead_y, f.tool_scale, tool_label);
        return;
    }

    // Shared hub nozzle — always "mounted" visually (it's a shared output)
    std::optional<lv_color_t> noz_color;
    if (any_hub_at_nozzle)
        noz_color = hub_nozzle_color;
    draw_toolhead(ctx.layer, f.shared_head_x + path_toolhead_inlet(f.toolhead_y, f.tool_scale).dx,
                  f.toolhead_y, noz_color, f.tool_scale, LV_OPA_COVER);
}

// A direct lane's own nozzle and badge.
void draw_mixed_direct_toolhead(const RenderCtx& ctx, const MixedFrame& f, int i, ToolPass pass) {
    const FilamentPathData* data = ctx.data;
    const SlotRenderState& s = f.states[i];
    int32_t slot_x = f.head_x[i];

    if (pass == ToolPass::Badge) {
        char tool_label[16];
        int tool = (data->mapped_tool[i] >= 0) ? data->mapped_tool[i] : i;
        format_tool_badge_label(data, i, tool, tool_label, sizeof(tool_label));
        draw_tool_badge(ctx, slot_x + path_toolhead_inlet(f.toolhead_y, f.tool_scale).dx,
                        f.toolhead_y, f.tool_scale, tool_label);
        return;
    }

    std::optional<lv_color_t> noz_color;
    if (s.at_nozzle)
        noz_color = s.color;
    lv_opa_t toolhead_opa = s.is_mounted ? LV_OPA_COVER : LV_OPA_40;
    draw_toolhead(ctx.layer, slot_x + path_toolhead_inlet(f.toolhead_y, f.tool_scale).dx,
                  f.toolhead_y, noz_color, f.tool_scale, toolhead_opa, data->head_extruder[i]);
}

namespace {

// One baked layer of a rail's head-on art, scaled to @p w x @p h. nullptr when it cannot load.
lv_draw_buf_t* rail_layer(const FilamentPathData& data, const char* layer, int32_t w, int32_t h) {
    const std::string path = std::string("assets/images/units/") + data.rail_unit + "/face/" +
                             std::to_string(data.rail_art->lanes) + "/" + layer + ".png";
    return helix::ui::baked_art_cached(
        path + "#" + std::to_string(w) + "x" + std::to_string(h), [&] {
            return helix::ui::baked_art_buffer(helix::ui::baked_art_decode(path, "RailArt"), w, h);
        });
}

// Art laid out at @p r whose layers do not load gives the layout back to the plain drawing:
// marks the art failed and says so, so the caller lays out again. Art with a carriage also needs
// that layer.
bool drop_unloadable_art(FilamentPathData& data, const RailArtRect& r) {
    if (r.w <= 0 || (rail_layer(data, "body", r.w, r.h) &&
                     (!data.rail_carriage || rail_layer(data, "carriage", r.w, r.h))))
        return false;
    data.rail_art_failed = true;
    return true;
}

// A pass-through unit's art, drawn over the lanes that run behind its face.
void draw_through_art(const RenderCtx& ctx, const RailArtRect& r) {
    if (lv_draw_buf_t* body = rail_layer(*ctx.data, "body", r.w, r.h))
        helix::ui::baked_art_draw(ctx.layer, body, r.x, r.y);
}

} // namespace

void render_mixed(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data) {
    RenderCtx ctx{layer, data, compute_base_geometry(obj, data)};
    MixedFrame f = compute_mixed_frame(*data, ctx.geo);
    if (drop_unloadable_art(*data, f.through))
        f = compute_mixed_frame(*data, ctx.geo);
    PathPlan& plan = plan_scratch();
    plan_mixed(f, *data, ctx.geo, plan);
    warn_if_dropped(plan);
    const TubePalette pal = tube_palette(*data);
    // Heads first: each tube is painted over its head, down to the inlet.
    const auto draw_tools = [&](ToolPass pass) {
        if (f.hub_count > 0)
            draw_mixed_shared_toolhead(ctx, f, pass);
        for (int i = 0; i < LV_MIN(data->slot_count, FilamentPathData::kMaxSlots); i++) {
            if (!data->slot_is_hub_routed[i])
                draw_mixed_direct_toolhead(ctx, f, i, pass);
        }
    };
    draw_tools(ToolPass::Glyph);
    paint_tubes(layer, plan, pal);
    // Over the lanes, which run behind its face between inlet and outlet.
    if (f.through.w > 0)
        draw_through_art(ctx, f.through);

    if (f.hub_count > 0) {
        draw_hub_box(ctx, f.hub_cx, f.hub_cy, f.hub_w, f.hub_h, data->theme.color_hub_bg,
                     data->theme.color_hub_border, lv_tr("HUB"));
    }
    paint_box_bands(layer, plan, pal);
    draw_tools(ToolPass::Badge);
    paint_sensor_marks(layer, plan, *data);
    data->path_cache.origin = {ctx.geo.x_off, ctx.geo.y_off};
    cache_lane_motion(*data, plan, f.states);
}

// LINEAR / HUB topology

// Debug override: HELIX_FLOW_SEGMENT=PREP|LANE|HUB|OUTPUT|TOOLHEAD|NOZZLE
//                 HELIX_FLOW_DIR=LOAD|UNLOAD
// Forces filament to the specified segment with flow animation for isolated
// testing, and keeps a 30ms repaint timer alive while active.
void apply_debug_flow_override(lv_obj_t* obj, FilamentPathData* data) {
    static const char* dbg_seg_env = getenv("HELIX_FLOW_SEGMENT");
    if (!dbg_seg_env)
        return;

    // Force active slot 0 if none set (local override only for drawing)
    if (data->active_slot < 0)
        data->active_slot = 0;

    // Map name to PathSegment value
    static const struct {
        const char* name;
        int val;
    } seg_map[] = {
        {"PREP", (int)PathSegment::PREP},         {"LANE", (int)PathSegment::LANE},
        {"HUB", (int)PathSegment::HUB},           {"OUTPUT", (int)PathSegment::OUTPUT},
        {"TOOLHEAD", (int)PathSegment::TOOLHEAD}, {"NOZZLE", (int)PathSegment::NOZZLE},
    };
    for (auto& m : seg_map) {
        if (strcasecmp(dbg_seg_env, m.name) == 0) {
            data->filament_segment = m.val;
            break;
        }
    }

    // Use a persistent lv_timer to keep triggering redraws
    static lv_timer_t* dbg_timer = nullptr;
    if (!dbg_timer) {
        dbg_timer = lv_timer_create(
            [](lv_timer_t* t) {
                auto* o = static_cast<lv_obj_t*>(lv_timer_get_user_data(t));
                lv_obj_invalidate(o);
            },
            30, obj);
    }
}

// Whether filament has reached the hub (drives the box tint).
bool hub_has_filament(const FilamentPathData* data, const LinearHubFrame& f) {
    if (data->active_slot >= 0 && is_segment_active(PathSegment::HUB, f.fil_seg))
        return true;
    if (data->topology == static_cast<int>(PathTopology::LINEAR))
        return false;
    for (int i = 0; i < data->slot_count; i++) {
        if (f.states[i].segment >= PathSegment::HUB)
            return true;
    }
    return false;
}

void fill_rect(lv_layer_t* layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t rgb,
               int32_t radius = 0) {
    lv_draw_fill_dsc_t dsc;
    lv_draw_fill_dsc_init(&dsc);
    dsc.color = lv_color_hex(rgb);
    dsc.radius = radius;
    lv_area_t area = {x1, y1, x2, y2};
    lv_draw_fill(layer, &dsc, &area);
}

// The selector rail as seen from the front. The carriage is the per-frame overlay's, so a
// slide never repaints this layer. False when the art cannot load.
bool draw_selector_rail(const RenderCtx& ctx, const LinearHubFrame& f) {
    FilamentPathData* data = ctx.data;
    lv_draw_buf_t* body = rail_layer(*data, "body", f.rail.w, f.rail.h);
    if (!body)
        return false;
    helix::ui::baked_art_draw(ctx.layer, body, f.rail.x, f.rail.y);
    data->rail_drawn = true;
    if (f.buffer_in_hub) {
        // The buffer's meter rides on the selector, in a hub-colored plate over the art's
        // lower right corner.
        const int32_t h = LV_MAX(10, LV_MIN(f.hub_h, f.rail.h / 2));
        const int32_t w = hub_buffer_glyph_width(h);
        const int32_t inset = LV_MAX(2, h / 6);
        lv_area_t plate = {f.rail.x + f.rail.w - inset - w, f.rail.y + f.rail.h - inset - h,
                           f.rail.x + f.rail.w - inset, f.rail.y + f.rail.h - inset};
        lv_draw_fill_dsc_t fill;
        lv_draw_fill_dsc_init(&fill);
        fill.color = data->theme.color_hub_bg;
        fill.opa = LV_OPA_COVER;
        fill.radius = data->theme.border_radius;
        lv_draw_fill(ctx.layer, &fill, &plate);
        draw_hub_buffer_glyph(ctx, plate);
        data->hits.buffer = plate;
        data->hits.buffer_valid = true;
    }
    data->rail_left = f.rail.x - ctx.geo.x_off;
    data->rail_top = f.rail.y - ctx.geo.y_off;
    data->rail_w = f.rail.w;
    data->rail_h = f.rail.h;
    if (data->hub_callback) {
        data->hits.hub = {f.rail.x, f.rail.y, f.rail.x + f.rail.w, f.rail.y + f.rail.h};
        data->hits.hub_valid = true;
    }
    return true;
}

void draw_rail_carriage(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data) {
    if (!data->rail_art || !data->rail_drawn || !data->rail_carriage)
        return;
    lv_draw_buf_t* carriage = rail_layer(*data, "carriage", data->rail_w, data->rail_h);
    if (!carriage)
        return;
    const BaseGeometry g = compute_base_geometry(obj, data);
    const RailArtRect r{g.x_off + data->rail_left, g.y_off + data->rail_top, data->rail_w,
                        data->rail_h};
    int32_t exits[FilamentPathData::kMaxSlots] = {};
    const int n = LV_MIN(data->slot_count, FilamentPathData::kMaxSlots);
    for (int i = 0; i < n; ++i)
        exits[i] = rail_outlet_x(*data->rail_art, r, i);
    // output_x_current was recorded at the last paint's origin.
    const int32_t current = data->anim.output_x_current + g.x_off - data->path_cache.origin.x;
    const int32_t at =
        rail_carriage_x(exits, n, data->active_slot, current, data->anim.output_x_active);
    helix::ui::baked_art_draw(layer, carriage, r.x + at - exits[0], r.y);
}

// A fixed selector block: one port on each lane's own line, the active lane's lit.
int32_t draw_fixed_selector(const RenderCtx& ctx, int32_t cy, int32_t w, int32_t h,
                            const BoxColors& tint) {
    const FilamentPathData* data = ctx.data;
    const BaseGeometry& g = ctx.geo;
    const int32_t x0 = data->slot_count > 0 ? g.slot_x[0] : 0;
    const int32_t x1 = data->slot_count > 0 ? g.slot_x[data->slot_count - 1] : 0;
    const int32_t mid = (x0 + x1) / 2;
    const int32_t y0 = cy - h / 2, y1 = cy + h / 2;
    lv_layer_t* layer = ctx.layer;
    fill_rect(layer, mid - w / 2, y0, mid + w / 2, y1, lv_color_to_u32(tint.bg) & 0xFFFFFF, 5);
    lv_draw_border_dsc_t border;
    lv_draw_border_dsc_init(&border);
    border.color = tint.border;
    border.width = 1;
    border.radius = 5;
    lv_area_t outline = {mid - w / 2, y0, mid + w / 2, y1};
    lv_draw_border(layer, &border, &outline);
    const int32_t r = LV_MAX(4, h * 3 / 10);
    for (int i = 0; i < LV_MIN(data->slot_count, FilamentPathData::kMaxSlots); ++i) {
        const bool lit = i == data->active_slot;
        const int32_t x = g.slot_x[i];
        const lv_color_t ring = lit ? data->theme.color_selected : tint.border;
        fill_rect(layer, x - r, cy - r, x + r, cy + r, lv_color_to_u32(ring) & 0xFFFFFF, r);
        fill_rect(layer, x - r + 1, cy - r + 1, x + r - 1, cy + r - 1,
                  lv_color_to_u32(lv_color_darken(tint.bg, LV_OPA_50)) & 0xFFFFFF, r);
        const int32_t dot = r * 2 / 5;
        fill_rect(layer, x - dot, cy - dot, x + dot, cy + dot,
                  lv_color_to_u32(lit ? ring : tint.border) & 0xFFFFFF, dot);
    }
    return w;
}

// Hub/selector box: state-tinted fill, label, optional gear affordance and
// the recorded hub hit rect.
void draw_hub_section(const RenderCtx& ctx, const LinearHubFrame& f) {
    FilamentPathData* data = ctx.data;
    data->rail_drawn = false;
    if (f.rail.w > 0 && draw_selector_rail(ctx, f))
        return;
    const BaseGeometry& g = ctx.geo;

    // Hub box - tint based on an error at the hub, or filament color
    const BoxColors hub_tint = resolve_hub_tint(*data, f, hub_has_filament(data, f));
    const lv_color_t hub_bg_tinted = hub_tint.bg;
    const lv_color_t hub_border_final = hub_tint.border;

    lv_opa_t hub_opa = (data->topology == 0) ? LV_OPA_60 : LV_OPA_COVER;

    // On-toolhead mode draws the passthrough selector first, in its classic
    // spot under the lanes, full slot width like LINEAR's selector; a unit whose drawing shows
    // its own selector has none drawn again (its tap target is the hub on the head below).
    if (data->hub_on_toolhead && !data->art_sensors) {
        int32_t sel_w = data->theme.hub_width;
        if (data->slot_count > 1) {
            int32_t first_slot_x = g.slot_x[0];
            int32_t last_slot_x = g.slot_x[data->slot_count - 1];
            int32_t slot_pad = LV_MAX(data->slot_width, f.sensor_r * 4);
            sel_w = (last_slot_x - first_slot_x) + slot_pad;
        }
        if (data->fixed_selector) {
            sel_w = draw_fixed_selector(ctx, f.selector_y, sel_w, f.hub_h, hub_tint);
        } else {
            sel_w = draw_hub_box(ctx, f.center_x, f.selector_y, sel_w, f.hub_h, hub_bg_tinted,
                                 hub_border_final, lv_tr("SELECTOR"), LV_OPA_60,
                                 /*interactive=*/data->hub_callback != nullptr);
        }
        // The unit's own box is the management target; the hub on the head is
        // not a separate control.
        data->hits.hub = {f.center_x - sel_w / 2, f.selector_y - f.hub_h / 2,
                          f.center_x + sel_w / 2, f.selector_y + f.hub_h / 2};
        data->hits.hub_valid = true;
    }

    // One lane on the page gathers nothing: no hub box, only the buffer's meter where the hub
    // carries one, a small box on the tube (a tap on it opens the buffer's detail).
    if (hub_is_bare(*data)) {
        const int32_t mw = hub_buffer_glyph_width(f.hub_h);
        const lv_area_t meter = {f.center_x - mw / 2, f.hub_y - f.hub_h / 2, f.center_x + mw / 2,
                                 f.hub_y + f.hub_h / 2};
        if (f.buffer_in_hub) {
            draw_hub_buffer_glyph(ctx, meter);
            data->hits.buffer = meter;
            data->hits.buffer_valid = true;
        }
        data->hits.hub_anchor =
            f.buffer_in_hub ? meter : lv_area_t{f.center_x, f.hub_y, f.center_x, f.hub_y};
        data->hits.hub_anchor_valid = true;
        return;
    }

    // Under a view scale the gear stands outside the box's right edge, so the box keeps to the
    // lanes it gathers; a buffer riding in the hub shows its state in a slot at the box's right
    // end, and a tap there opens the buffer's detail. A selector bar whose bypass spool stands
    // at its level ends short of it, its gear inside its right end where outside it would reach
    // the spool.
    const lv_area_t box = hub_box_area(*data, g, f);
    HubBoxExtras extras = hub_section_extras(*data, g, f);
    draw_hub_box(ctx, (box.x1 + box.x2) / 2, f.hub_y, box.x2 - box.x1, f.hub_h, hub_bg_tinted,
                 hub_border_final, hub_section_label(*data), hub_opa,
                 /*interactive=*/hub_section_interactive(*data), &extras);
    if (f.buffer_in_hub && lv_area_get_width(&extras.slot) > 0) {
        // On the box's face, sheared with it; a tap anywhere over it opens the buffer.
        const lv_area_t& slot = extras.slot;
        lv_area_t hit = slot;
        if (extras.face && extras.face->reach() > 0) {
            const pg::HubFace& face = *extras.face;
            const ThemeCache& t = data->theme;
            uint64_t key = shear_key(kShearKeySeed, (uint64_t)data->buffer_fault_state);
            float pos = buffer_tension_position(*data);
            uint32_t pos_bits = 0;
            std::memcpy(&pos_bits, &pos, sizeof(pos_bits));
            key = shear_key(key, pos_bits);
            for (const lv_color_t c : {t.color_bg, t.color_hub_border, t.color_text, t.color_error,
                                       t.color_accent, t.color_warning, t.color_success})
                key = shear_key(key, lv_color_to_u32(c));
            data->hub_meter_shear.draw(ctx.layer, key, slot, (int32_t)face.cx, face.slope,
                                       [&](lv_layer_t* l, const lv_area_t& a) {
                                           RenderCtx at = ctx;
                                           at.layer = l;
                                           draw_hub_buffer_glyph(at, a);
                                       });
            const int32_t a = face.drop((float)slot.x1);
            const int32_t b = face.drop((float)slot.x2);
            hit.y1 += LV_MIN(a, b);
            hit.y2 += LV_MAX(a, b);
        } else {
            draw_hub_buffer_glyph(ctx, slot);
        }
        data->hits.buffer = hit;
        data->hits.buffer_valid = true;
    }

    // Single source of truth for the selector/hub hit-test: record the exact
    // box we just drew (absolute display coords), gear included. On-toolhead
    // mode recorded the SELECTOR box above; the head hub is a control only where no selector
    // is drawn (a unit drawing its own).
    if (!data->hub_on_toolhead || data->art_sensors) {
        data->hits.hub = {extras.box.x1, extras.box.y1, LV_MAX(extras.box.x2, extras.gear_right),
                          extras.box.y2};
        data->hits.hub_valid = true;
        data->hits.hub_anchor = data->hits.hub;
        data->hits.hub_anchor_valid = true;
    }
}

// A tap on the hub's outlet band opens the buffer detail when the band stands in for a buffer
// the trunk has no room for.
void record_outlet_buffer_hit(FilamentPathData* data, const LinearHubFrame& f) {
    const int32_t w = LV_MAX(36, data->theme.hub_width * 4 / 5);
    const int32_t h = LV_MAX(16, f.hub_h);
    data->hits.buffer = {f.output_x - w / 2, f.output_y - h / 2, f.output_x + w / 2,
                         f.output_y + h / 2};
    data->hits.buffer_valid = true;
}

// The buffer's tension control where the planner placed it, on the trunk's final drop, sized
// from the hub chip so the two read as one family.
void draw_buffer_section(const RenderCtx& ctx, const LinearHubFrame& f) {
    lv_area_t hit{};
    const int32_t cap_h = f.cap_h > 0 ? f.cap_h : buffer_capsule_height(f.hub_h);
    // Under a view scale the capsule stays narrower than the hub over it.
    const int32_t max_w =
        ctx.data->view_hub_h > 0 ? hub_box_width(*ctx.data, ctx.geo, f) * 4 / 5 : 0;
    draw_buffer_tension(ctx, f.center_x, f.buffer_y, cap_h, &hit, max_w);
    ctx.data->hits.buffer = hit;
    ctx.data->hits.buffer_valid = true;
}

// Bypass spool hit region (absolute coords). The spool is a sibling widget,
// so the rect is anchored to the bypass merge geometry: the click handler's
// full-extent test is abs(dx) < sensor_r*3, abs(dy) < sensor_r*4, read with
// margin 0 via hub_box_hit.
void record_bypass_hit(const RenderCtx& ctx, const LinearHubFrame& f) {
    const BaseGeometry& g = ctx.geo;
    int32_t bypass_x = bypass_feed_x(*ctx.data, g.x_off, g.width);
    ctx.data->hits.bypass = {bypass_x - f.sensor_r * 3, f.bypass_merge_y - f.sensor_r * 4,
                             bypass_x + f.sensor_r * 3, f.bypass_merge_y + f.sensor_r * 4};
    ctx.data->hits.bypass_valid = true;
}

// Extruder glyph, in the color of whatever filament reached the nozzle.
void draw_nozzle_glyph(const RenderCtx& ctx, const LinearHubFrame& f) {
    FilamentPathData* data = ctx.data;
    std::optional<lv_color_t> noz_color;
    if (data->bypass_active) {
        noz_color = lv_color_hex(data->bypass_color);
    } else if (data->active_slot >= 0 && is_segment_active(PathSegment::NOZZLE, f.fil_seg)) {
        noz_color =
            (f.has_error && f.error_seg == PathSegment::NOZZLE) ? f.error_color : f.active_color;
    }
    draw_toolhead(ctx.layer, f.head_x, f.nozzle_y, noz_color, f.tool_scale);
}

// LINEAR/HUB renderer: frame → plan → tubes → boxes and glyphs. Hit-rect
// valid flags are reset here and re-recorded where the boxes are drawn; the
// active route's filled prefix becomes the animation pass's path.
void render_linear_hub(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data) {
    data->hits.hub_valid = false;
    data->hits.hub_anchor_valid = false;
    data->hits.buffer_valid = false;
    data->hits.bypass_valid = false;

    apply_debug_flow_override(obj, data);
    RenderCtx ctx{layer, data, compute_base_geometry(obj, data)};
    // Rail art whose images do not load gives way to the bar before anything is laid out for it.
    drop_unloadable_art(*data, rail_art_rect(*data, ctx.geo));

    // LINEAR: the output exit snaps to the active slot unless it is sliding there.
    const int active = data->active_slot;
    if (data->topology == 0 && active >= 0 && active < ctx.geo.slot_count &&
        !data->anim.output_x_active) {
        data->anim.output_x_current = linear_exit_x(*data, ctx.geo, active);
        data->anim.output_x_target = data->anim.output_x_current;
    }

    LinearHubFrame f = compute_linear_hub_frame(*data, ctx.geo);
    if (drop_unloadable_art(*data, f.through))
        f = compute_linear_hub_frame(*data, ctx.geo);
    PathPlan& plan = plan_scratch();
    plan_linear_hub(f, *data, ctx.geo, plan);
    warn_if_dropped(plan);

    // A hub that feeds no toolhead ends at the hub: nothing below it is drawn.
    const bool feeds = data->feeds_toolhead;
    // The tube is painted over the head, so it stays visible across the top surface to the inlet.
    if (feeds)
        draw_nozzle_glyph(ctx, f);

    const TubePalette pal = tube_palette(*data);
    paint_tubes(layer, plan, pal);
    if (f.through.w > 0)
        draw_through_art(ctx, f.through);
    draw_hub_section(ctx, f);
    draw_offpage_chips(ctx, f);
    if (feeds && f.has_buffer)
        draw_buffer_section(ctx, f);
    else if (feeds && f.sync_on_output) // the outlet band stands in for the buffer
        record_outlet_buffer_hit(data, f);
    // Bands on the hub/selector edges clamp the tube where it enters the box.
    paint_box_bands(layer, plan, pal);
    paint_sensor_marks(layer, plan, *data);
    if (feeds && data->show_bypass)
        record_bypass_hit(ctx, f);

    data->path_cache.path = (plan.active_route >= 0) ? filled_prefix(plan.routes[plan.active_route])
                                                     : pg::FilamentPath{};
    data->path_cache.center_x = f.center_x;
    data->path_cache.nozzle_y = f.nozzle_y;
    data->path_cache.tool_scale = f.tool_scale;
    data->path_cache.sensor_r = f.sensor_r;
    data->path_cache.origin = {ctx.geo.x_off, ctx.geo.y_off};
    for (int i = 0; i < pg::FilamentPath::kMaxSegs; ++i)
        data->path_cache.seg_shown[i] =
            plan.active_route >= 0 && plan.routes[plan.active_route].style[i].painted;
    // Lanes plan in order, one route each: the working lane's is its own, without the trunk.
    const int ws = data->working_slot;
    const bool work = ws >= 0 && ws < plan.route_count && ws != plan.active_route &&
                      ws < data->slot_count && ws < FilamentPathData::kMaxSlots;
    data->path_cache.work_path = work ? filled_prefix(plan.routes[ws]) : pg::FilamentPath{};
    data->path_cache.work_color = work ? f.states[ws].color : lv_color_t{};
    for (int i = 0; i < pg::FilamentPath::kMaxSegs; ++i)
        data->path_cache.work_shown[i] = work && plan.routes[ws].style[i].painted;
    cache_lane_motion(*data, plan, f.states);
    // The run the operation's tip moves along, on the route that flows. A sensor reading moves
    // its start, and the tip begins the next run from there.
    const int tip_route = work ? ws : plan.active_route;
    const TipRun run =
        tip_route >= 0 ? tip_run(plan.routes[tip_route], plan, (float)f.toolhead_y) : TipRun{};
    data->path_cache.tip_valid = run.valid;
    data->path_cache.tip_path = run.path;
    data->path_cache.tip_fill_end = run.fill_end;
    data->path_cache.tip_prev = run.prev;
    data->path_cache.tip_next = run.next;
    data->path_cache.tip_next_is_head = run.next_is_head;
    data->path_cache.tip_color =
        work ? f.states[ws].color : (plan.active_route >= 0 ? f.active_color : lv_color_t{});
    if (std::fabs(run.fill_end - data->anim.run_fill_end) > 0.5f) {
        data->anim.run_fill_end = run.fill_end;
        data->anim.run_start_tick = lv_tick_get();
    }
    data->path_cache.valid = true;
}

// DRAW_POST animation overlays

// The tip of the filament an operation moves, between the sensor it last passed and the next:
// on a load the filament runs on from the static fill to the tip; on an unload it has left the
// stretch from the tip back to the sensor still reading. Nothing while no operation runs, or
// with animations off (nothing would move it).
bool draw_operation_tip(lv_layer_t* layer, const FilamentPathData& data, int32_t dx, int32_t dy) {
    const auto t = operation_tip(data, lv_tick_elaps(data.anim.run_start_tick));
    if (!t)
        return false;
    const PathCache& pc = data.path_cache;
    pg::FilamentPath path = pc.tip_path;
    pg::translate_path(path, (float)dx, (float)dy);
    // The filament runs on from the furthest sensor reading to its tip.
    pg::FilamentPath before, rest, moved, after;
    pg::split_path(path, t->lo, before, rest);
    pg::split_path(rest, t->tip - t->lo, moved, after);
    const TubePass bore{pc.tip_color, LV_MAX(1, data.theme.tube_gauge - 2), LV_OPA_COVER};
    if (moved.count > 0)
        stroke_path(layer, moved, &bore, 1);
    const pg::PathPoint at = pg::path_point_at(path, t->tip);
    draw_filament_tip(layer, (int32_t)lroundf(at.x), (int32_t)lroundf(at.y), pc.tip_color,
                      pc.sensor_r);
    return true;
}

// Animation overlay for LINEAR/HUB — flow chevrons, heat glow, segment
// transition filament tip. Reads the active path cached by the state-tied
// renderer (populated in render_linear_hub).
void draw_animation_linear_hub(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data) {
    if (!data->path_cache.valid)
        return;

    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    const int32_t dx = coords.x1 - data->path_cache.origin.x;
    const int32_t dy = coords.y1 - data->path_cache.origin.y;

    lv_color_t active_color = lv_color_hex(data->filament_color);
    int32_t sensor_r = data->path_cache.sensor_r;
    int32_t center_x = data->path_cache.center_x + dx;
    int32_t nozzle_y = data->path_cache.nozzle_y + dy;
    pg::FilamentPath path = data->path_cache.path;
    pg::translate_path(path, static_cast<float>(dx), static_cast<float>(dy));

    // Flow chevrons along the active filament path, unless the operation works another lane.
    if (stream_flows(*data) && data->active_slot >= 0 && data->working_slot < 0) {
        // The route ends at the head's filament inlet, painted over the head like the tube.
        const pg::FilamentPath flow_path = path;
        // The hub and buffer boxes are drawn over the tube with their labels.
        pg::PathBox avoid[2];
        int n_avoid = 0;
        const int32_t hx = coords.x1 - data->hits.origin.x;
        const int32_t hy = coords.y1 - data->hits.origin.y;
        for (const auto& [rect, ok] : {std::pair{data->hits.hub, data->hits.hub_valid},
                                       std::pair{data->hits.buffer, data->hits.buffer_valid}}) {
            if (ok)
                avoid[n_avoid++] = {
                    static_cast<float>(rect.x1 + hx), static_cast<float>(rect.y1 + hy),
                    static_cast<float>(rect.x2 + hx), static_cast<float>(rect.y2 + hy)};
        }
        draw_flow(layer, *data, flow_path, active_color, flow_reversed(*data),
                  data->path_cache.seg_shown, avoid, n_avoid);
    }
    // A lane worked off the active route streams along its own filled run.
    if (stream_flows(*data) && data->path_cache.work_path.count > 0) {
        pg::FilamentPath work = data->path_cache.work_path;
        pg::translate_path(work, static_cast<float>(dx), static_cast<float>(dy));
        draw_flow(layer, *data, work, data->path_cache.work_color, flow_reversed(*data),
                  data->path_cache.work_shown, nullptr, 0);
    }
    // A lane the unit moves on its own streams along its run to the hub, unless the
    // operation already streams it as the lane it works.
    draw_lane_motion(obj, layer, *data,
                     data->anim.lane_motion_slot == data->working_slot && stream_flows(*data));

    // Heat glow halo around the nozzle tip.
    if (data->anim.heat_active && data->feeds_toolhead) {
        int32_t tip_y = toolhead_tip_y(nozzle_y, data->path_cache.tool_scale);
        const int32_t head_x =
            center_x + path_toolhead_inlet(nozzle_y, data->path_cache.tool_scale).dx;
        draw_heat_glow(layer, head_x, tip_y, sensor_r, data->anim.heat_pulse_opa);
    }

    // The operation's tip, moving along its run between sensors.
    const bool tip_drawn = draw_operation_tip(layer, *data, dx, dy);

    // Segment transition tip — interpolated along the path.
    if (!tip_drawn && data->anim.segment_active && data->active_slot >= 0 && path.count > 0) {
        PathSegment prev_seg = static_cast<PathSegment>(data->anim.prev_segment);
        PathSegment fil_seg = static_cast<PathSegment>(data->filament_segment);
        float progress_factor = data->anim.progress / 100.0f;
        const float kNumIntervals = static_cast<float>(static_cast<int>(PathSegment::NOZZLE) -
                                                       static_cast<int>(PathSegment::SPOOL));
        float base = static_cast<float>(static_cast<int>(prev_seg) - 1);
        float target = static_cast<float>(static_cast<int>(fil_seg) - 1);
        float tip_fraction = (base + (target - base) * progress_factor) / kNumIntervals;
        tip_fraction = LV_CLAMP(0.0f, tip_fraction, 1.0f);
        float tip_distance = tip_fraction * pg::path_length(path);
        pg::PathPoint tip = pg::path_point_at(path, tip_distance);
        int32_t tip_x = (int32_t)lroundf(tip.x);
        int32_t tip_y = (int32_t)lroundf(tip.y);
        bool in_nozzle_body =
            (prev_seg == PathSegment::TOOLHEAD && fil_seg == PathSegment::NOZZLE) ||
            (prev_seg == PathSegment::NOZZLE && fil_seg == PathSegment::TOOLHEAD);
        if (!in_nozzle_body) {
            draw_filament_tip(layer, tip_x, tip_y, active_color, sensor_r);
        }
    }
}

// Animation overlay for PARALLEL — flow chevrons on the mounted slot's entry
// run. Painted via DRAW_POST on top of the overlay canvas.
void draw_animation_parallel(lv_obj_t* obj, lv_layer_t* layer, const BaseGeometry& g,
                             const SlotRenderStates& states, const FilamentPathData* data) {
    // The operation streams the mounted lane; a lane the unit moves streams on its own.
    const int moving = data->anim.lane_motion_slot;
    draw_lane_motion(obj, layer, *data,
                     stream_flows(*data) && moving >= 0 && moving < FilamentPathData::kMaxSlots &&
                         states[moving].is_mounted);
    if (!stream_flows(*data))
        return;
    const ParallelRows rows = parallel_rows(*data, g);
    int32_t entry_y = rows.entry_y;
    int32_t sensor_y = rows.sensor_y;
    int32_t sensor_r = data->theme.sensor_radius;
    int count = LV_MIN(data->slot_count, FilamentPathData::kMaxSlots);
    for (int i = 0; i < count; i++) {
        const SlotRenderState& s = states[i];
        if (!s.is_mounted || !s.has_filament || !is_segment_active(kParallelRunUntil, s.segment))
            continue;
        pg::FilamentPath run;
        run.add_line(static_cast<float>(g.slot_x[i]), static_cast<float>(entry_y),
                     static_cast<float>(g.slot_x[i]), static_cast<float>(sensor_y - sensor_r));
        draw_flow(layer, *data, run, s.color, flow_reversed(*data));
    }
}

} // namespace

// Entry points (called by the layers module and the widget's DRAW_POST event)

void render_overlay_content(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data) {
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    data->hits.origin = {coords.x1, coords.y1};
#if HELIX_HAS_PATH_SENSORS
    data->hits.sensor_mark_valid = false;
#endif
    data->hits.pulse_mark_count = 0;
    if (data->topology == static_cast<int>(PathTopology::MIXED)) {
        render_mixed(obj, layer, data);
    } else if (data->topology == static_cast<int>(PathTopology::PARALLEL)) {
        render_parallel(obj, layer, data);
    } else {
        render_linear_hub(obj, layer, data);
    }
}

void render_animation_overlay(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data) {
    int topo = data->topology;
    if (topo == static_cast<int>(PathTopology::PARALLEL)) {
        BaseGeometry g = compute_base_geometry(obj, data);
        SlotRenderStates states = compute_slot_render_states(data);
        draw_animation_parallel(obj, layer, g, states, data);
    } else if (topo == static_cast<int>(PathTopology::LINEAR) ||
               topo == static_cast<int>(PathTopology::HUB)) {
        draw_rail_carriage(obj, layer, data);
        draw_animation_linear_hub(obj, layer, data);
    } else {
        // MIXED animates only a lane the unit moves on its own.
        draw_lane_motion(obj, layer, *data, false);
    }
    if (data->anim.error_pulse_active && data->hits.pulse_mark_count > 0) {
        lv_area_t coords;
        lv_obj_get_coords(obj, &coords);
        for (int i = 0; i < data->hits.pulse_mark_count; i++) {
            const HitRects::PulseMark& mark = data->hits.pulse_marks[i];
            draw_glow_rings(layer, mark.at.x + coords.x1 - data->hits.origin.x,
                            mark.at.y + coords.y1 - data->hits.origin.y, data->theme.sensor_radius,
                            mark.error ? data->theme.color_error : data->theme.color_accent,
                            data->anim.error_pulse_opa);
        }
    }
}

} // namespace helix::ui::fpath
