// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// LINEAR/HUB route plan: the pure frame → plan step and the layered painter.
// See ui_filament_path_plan.h for the model.

#include "ui_filament_path_plan.h"

#include "ui_ams_lane_spool.h"
#include "ui_bypass_spool_widget.h"
#include "ui_icon_codepoints.h"

#include "i18n_plural.h"
#include "lvgl.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_intersect
#include "path_view_scale.h"
#include "theme_manager.h"
#include "tube_router.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace helix::ui::fpath {

// Frame

int32_t tube_gauge_for_spacing(int32_t space_xs) {
    return LV_MAX(3, space_xs - 3) + 2;
}

TubePalette tube_palette(const FilamentPathData& data) {
    const ThemeCache& t = data.theme;
    TubePalette pal{t.color_idle, t.color_accent, t.color_error, t.color_bg, t.tube_gauge};
    pal.warning = t.color_warning;
    pal.homing = t.color_accent;
    return pal;
}

lv_area_t offpage_chip_rect(int side, const lv_area_t& hub, int32_t w, int32_t h, int32_t gap,
                            int32_t min_x, int32_t max_x) {
    const int32_t cy = (hub.y1 + hub.y2) / 2;
    int32_t x1 = side == 0 ? hub.x1 - gap - w : hub.x2 + gap;
    x1 = std::clamp(x1, min_x, std::max(min_x, max_x - w));
    return {x1, cy - h / 2, x1 + w, cy - h / 2 + h};
}

OffpageChipFit fit_offpage_chip(int side, const lv_area_t& hub, int32_t long_w, int32_t short_w,
                                int32_t glyph_extra, int32_t pad, int32_t h, int32_t gap,
                                int32_t min_x, int32_t max_x) {
    struct Form {
        bool long_text, glyph;
    };
    const Form forms[] = {{true, true}, {false, true}, {false, false}};
    for (const Form& form : forms) {
        if (!form.glyph && glyph_extra == 0)
            continue; // the same as the form before it
        const int32_t w =
            (form.long_text ? long_w : short_w) + 2 * pad + (form.glyph ? glyph_extra : 0);
        const lv_area_t r = offpage_chip_rect(side, hub, w, h, gap, min_x, max_x);
        const bool clear = side == 0 ? r.x2 <= hub.x1 - gap / 2 : r.x1 >= hub.x2 + gap / 2;
        if (clear)
            return {true, form.long_text, form.glyph && glyph_extra > 0, r};
    }
    return {};
}

std::string offpage_label_text(int count) {
    char buf[48];
    snprintf(buf, sizeof(buf), tr_plural("1 unit", "%d units", static_cast<uint64_t>(count)),
             count);
    return buf;
}

int32_t hub_box_width(const FilamentPathData& data, const BaseGeometry& g,
                      const LinearHubFrame& f) {
    if (data.topology == static_cast<int>(PathTopology::LINEAR) && data.slot_count > 1) {
        const int32_t slot_pad = LV_MAX(data.slot_width, f.sensor_r * 4);
        return (g.slot_x[data.slot_count - 1] - g.slot_x[0]) + slot_pad;
    }
    return data.topology == static_cast<int>(PathTopology::HUB) ? f.hub_box_w
                                                                : data.theme.hub_width;
}

int32_t hub_box_right_limit(const FilamentPathData& data, const BaseGeometry& g,
                            const LinearHubFrame& f) {
    // A spool standing across the merge line stands right of the hub, which it never clips.
    if (data.topology != static_cast<int>(PathTopology::LINEAR) || !lays_out_bypass(data) ||
        !data.feeds_toolhead || data.hub_on_toolhead || data.slot_count < 1 || f.bypass_beside_hub)
        return INT32_MAX;
    // The box the spool widget stands in, over the merge line at its spot.
    const int32_t spool =
        data.bypass_spool_size > 0 ? data.bypass_spool_size : helix::ui::ams_slot_spool_size();
    const int32_t box = helix::ui::bypass_spool_box_size(spool);
    const int32_t spool_bottom = f.bypass_merge_y - helix::ui::bypass_spool_bottom_above_merge();
    const int32_t spool_top = spool_bottom - box;
    // The bar's gear may stand a little taller than the bar; half a bar's height of margin
    // covers it.
    const int32_t reach = f.hub_h;
    if (spool_top > f.hub_y + reach || spool_bottom < f.hub_y - reach)
        return INT32_MAX;
    // The spool itself, inside its box's padding.
    const int32_t spool_left = bypass_spool_x(data, g.x_off, g.width) - spool / 2;
    // The bar always reaches the last lane's tube.
    return LV_MAX(spool_left, g.slot_x[data.slot_count - 1] + data.theme.tube_gauge);
}

lv_area_t hub_box_area(const FilamentPathData& data, const BaseGeometry& g,
                       const LinearHubFrame& f) {
    const int32_t w = hub_box_width(data, g, f);
    const int32_t x1 = f.center_x - w / 2;
    // An even width, so the box drawn about its middle is this one.
    const int32_t x2 = LV_MIN(f.center_x + w / 2, hub_box_right_limit(data, g, f));
    return {x1, f.hub_y - f.hub_h / 2, x1 + (x2 - x1) / 2 * 2, f.hub_y + f.hub_h / 2};
}

namespace {
// Room above the rail art for the lanes to bend in from their slots, as a share of the height.
constexpr float kRailFanRatio = 0.08f;
constexpr float kRailMaxWidthRatio = 0.9f;
// Below this the art's detail is lost; the bar is drawn instead.
constexpr int32_t kRailArtMinH = 40;
// A pass-through unit's art is never taller than this share of the canvas.
constexpr float kThroughMaxHRatio = 0.3f;

// The short stub of shared tube between a hub on the print head and the head.
int32_t hub_stub_height(const BaseGeometry& g) {
    return LV_MAX(10, (int32_t)(g.height * 0.03f));
}

// The height-search ceiling under a view scale: well past a canvas the unit has squeezed, whose
// own height says nothing about what the path needs.
int32_t height_search_ceiling(int32_t own, const FilamentPathData& data) {
    return std::max(own * 4, data.view_hub_h * 24);
}

// A tube's round cap: how far below the edge it hangs from its top reaches.
int32_t tube_cap(const FilamentPathData& data) {
    return (data.theme.tube_gauge + 1) / 2;
}

// The size head-on art takes in a band @p band_h tall: as tall as fits, never wider than most of
// the canvas. Empty when the art would be too small to read.
RailArtRect fit_art(const FilamentPathData& data, const BaseGeometry& g, int32_t band_h) {
    int32_t h = band_h;
    int32_t w = (int32_t)std::lround(h * data.rail_art->aspect);
    const int32_t max_w = (int32_t)(g.width * kRailMaxWidthRatio);
    if (w > max_w) {
        w = max_w;
        h = (int32_t)std::lround(w / data.rail_art->aspect);
    }
    if (h < kRailArtMinH)
        return {};
    return {0, 0, w, h};
}
} // namespace

namespace {
/// How many tubes' and bands' room a hub's or selector's lanes keep straight below the spool
/// box's edge before their row: two, under a view scale one, so the unit's drawing keeps the
/// height. Per-lane paths keep two (box_edge_above()'s default).
int32_t lane_stub_tubes(const FilamentPathData& data) {
    return view_unit(data) > 0.0f ? 1 : 2;
}
} // namespace

int32_t box_edge_above(const FilamentPathData& data, const BaseGeometry& g, int32_t cap,
                       int32_t row, int32_t stub_tubes) {
    if (g.lane_entry_y == INT32_MIN)
        return INT32_MIN;
    const int32_t y = g.lane_entry_y + cap;
    return y <= row - stub_tubes * data.theme.tube_gauge - kBandThickness ? y : INT32_MIN;
}

int32_t lanes_row_y(const FilamentPathData& data, const BaseGeometry& g) {
    const int32_t prep_y = g.y_off + (int32_t)(g.height * kPrepYRatio);
    if (g.lane_entry_y == INT32_MIN)
        return prep_y;
    // Lanes that drop their bands below a slanted edge keep a band's room under the lowest.
    int32_t drop = 0;
    for (int i = 0; i < FilamentPathData::kMaxSlots; ++i)
        drop = std::max(drop, data.lane_band_drop[i]);
    if (drop == 0)
        return prep_y;
    const int32_t stub = lane_stub_tubes(data);
    return std::max(prep_y,
                    g.lane_entry_y + drop + stub * (data.theme.tube_gauge + kBandThickness));
}

int32_t lanes_leave_y(const FilamentPathData& data, const BaseGeometry& g) {
    const int32_t prep_y = lanes_row_y(data, g);
    // The lanes leave the spool box at its front edge, through their prep sensors.
    const int32_t edge = box_edge_above(data, g, 0, prep_y, lane_stub_tubes(data));
    return edge != INT32_MIN ? edge : prep_y;
}

int32_t art_fan_room(const FilamentPathData& data, const BaseGeometry& g) {
    return LV_MAX(4 * data.theme.sensor_radius, (int32_t)(g.height * kRailFanRatio));
}

namespace {
// The selector's slot, between the lanes' sensors and the buffer, centred, as tall as fits: the
// art sits on the band's bottom. Empty when it is too short to show the art.
RailArtRect selector_slot_rect(const FilamentPathData& data, const BaseGeometry& g) {
    const int32_t sensor_r = data.theme.sensor_radius;
    const int32_t buffer_box_h = LV_MAX(16, (int32_t)(g.height * kHubHeightRatio));
    const int32_t top = lanes_leave_y(data, g) + art_fan_room(data, g);
    // Clear of the buffer box, or of where the exit's jog to the trunk ends above a buffer.
    const int32_t buffer_y = g.y_off + (int32_t)(g.height * kBufferYRatio);
    const int32_t bottom =
        (data.buffer_present ? buffer_y - buffer_box_h : buffer_y - buffer_box_h / 2) -
        2 * sensor_r;
    const RailArtRect size = fit_art(data, g, bottom - top);
    return size.w > 0 ? RailArtRect{g.center_x - size.w / 2, bottom - size.h, size.w, size.h}
                      : RailArtRect{};
}
} // namespace

BufferControlGeometry buffer_control_geometry(int32_t cap_h, int32_t max_w) {
    BufferControlGeometry b;
    b.half = LV_MAX(cap_h * 2 + cap_h / 2, 22);
    b.cell = cap_h + 2;
    // A capped track still leaves its thumb room to travel between the end marks.
    if (max_w > 0)
        b.half = LV_MAX(LV_MIN(b.half, (max_w - b.cell) / 2), cap_h + cap_h / 2 + 6);
    b.thumb_w = LV_MAX(6, cap_h * 2 / 5);
    b.thumb_h = cap_h + 6;
    return b;
}

lv_area_t buffer_control_hit(int32_t cx, int32_t cy, int32_t cap_h, int32_t max_w) {
    const BufferControlGeometry b = buffer_control_geometry(cap_h, max_w);
    // The thumb's glow reaches 3 px past it.
    const int32_t reach = LV_MAX(cap_h / 2, b.thumb_h / 2 + 3) + 4;
    return {cx - b.half - 4, cy - reach, cx + b.half + b.cell + 4, cy + reach};
}

RailArtRect rail_art_rect(const FilamentPathData& data, const BaseGeometry& g) {
    if (!data.rail_art || data.rail_art_failed || !data.rail_carriage ||
        data.topology != static_cast<int>(PathTopology::LINEAR) || data.hub_on_toolhead ||
        data.rail_art->aspect <= 0)
        return {};
    return selector_slot_rect(data, g);
}

namespace {
// The canvas has a pass-through unit's art to draw: HUB or MIXED, art that loads, no head hub.
bool has_through_art(const FilamentPathData& data) {
    const bool spread = data.topology == static_cast<int>(PathTopology::HUB) ||
                        data.topology == static_cast<int>(PathTopology::MIXED);
    return data.rail_art && !data.rail_art_failed && spread && !data.hub_on_toolhead &&
           data.rail_art->aspect > 0;
}
} // namespace

RailArtRect through_art_rect(const FilamentPathData& data, const BaseGeometry& g, int32_t top,
                             int32_t bottom, int32_t center_x) {
    if (!has_through_art(data))
        return {};
    // The lanes come in just above a pass-through unit: it sits on the band's top.
    const RailArtRect size = fit_art(data, g, bottom - top);
    return size.w > 0 ? RailArtRect{center_x - size.w / 2, top, size.w, size.h} : RailArtRect{};
}

int32_t canvas_head_scale(const FilamentPathData& data, const BaseGeometry& g) {
    // A view scale sizes its own head; a hub's grows into the room its bus leaves over it.
    if (const float unit = view_unit(data); unit > 0.0f) {
        if (data.topology != static_cast<int>(PathTopology::HUB))
            return data.theme.extruder_scale;
        return head_scale_within_height(
            (int32_t)std::lround((float)data.theme.extruder_scale * kHeadGrow),
            kHeadUnits * kHeadGrow * unit);
    }
    float bottom_ratio = kToolheadGlyphBottomRatio;
    if (data.topology == static_cast<int>(PathTopology::PARALLEL))
        bottom_ratio = kParallelGlyphBottomRatio;
    else if (data.topology == static_cast<int>(PathTopology::MIXED))
        bottom_ratio = kMixedGlyphBottomRatio;
    // The head's rows run top to bottom inclusive, so it needs one more than its bottom-top.
    return head_scale_within_height(data.theme.extruder_scale,
                                    (float)g.height * bottom_ratio - 1.0f);
}

int32_t linear_hub_nozzle_y(const FilamentPathData& data, const BaseGeometry& g) {
    return linear_hub_nozzle_y(data, g, canvas_head_scale(data, g));
}

int32_t linear_hub_nozzle_y(const FilamentPathData& data, const BaseGeometry& g, int32_t scale) {
    if (const float unit = view_unit(data); unit > 0.0f)
        return toolhead_standing_on(g.y_off + g.height - head_foot(unit), scale);
    return toolhead_standing_on(g.y_off + (int32_t)(g.height * kToolheadGlyphBottomRatio), scale);
}

int32_t lane_start_y(const FilamentPathData& data, const LinearHubFrame& f, int lane) {
    // On a box edge, a lane starts where the edge crosses its column.
    if (!f.prep_on_box_edge || f.rail.w != 0 || f.through.w != 0 || lane < 0 ||
        lane >= FilamentPathData::kMaxSlots)
        return f.entry_y;
    return f.entry_y - std::max<int32_t>(0, data.lane_entry_rise[lane]);
}

float unit_edge_slope(const FilamentPathData& data, const BaseGeometry& g) {
    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    if (n < 2 || g.slot_x[n - 1] == g.slot_x[0])
        return 0.0f;
    // A lane rising less starts lower on the edge.
    return (float)(std::max<int32_t>(0, data.lane_entry_rise[0]) -
                   std::max<int32_t>(0, data.lane_entry_rise[n - 1])) /
           (float)(g.slot_x[n - 1] - g.slot_x[0]);
}

float lane_starts_slope(const FilamentPathData& data, const BaseGeometry& g,
                        const LinearHubFrame& f) {
    // On a box edge the lanes start along it (lane_start_y()); elsewhere on one row.
    const bool on_edge = f.prep_on_box_edge && f.rail.w == 0 && f.through.w == 0;
    return on_edge ? unit_edge_slope(data, g) : 0.0f;
}

LaneLoadMark lane_load_mark(const FilamentPathData& data, int lane, bool tube_shows_run) {
    if (lane < 0 || lane >= FilamentPathData::kMaxSlots)
        return LaneLoadMark::None;
    switch (data.slot_load_sensor[lane]) {
    case helix::ui::LoadSensorPlace::None:
        return LaneLoadMark::None;
    case helix::ui::LoadSensorPlace::HubInlet:
        return LaneLoadMark::FillsToInlet;
    case helix::ui::LoadSensorPlace::LaneExit:
        break;
    }
    if (data.art_sensors)
        return LaneLoadMark::OnArtEdge;
    return tube_shows_run ? LaneLoadMark::OnTube : LaneLoadMark::None;
}

int32_t lane_band_y(const FilamentPathData& data, const LinearHubFrame& f, int lane) {
    // Below its start, on a line parallel to the edge; a band's width above its row at most.
    if (f.rail.w != 0 || f.through.w != 0 || lane < 0 || lane >= FilamentPathData::kMaxSlots)
        return f.prep_band_y;
    const int32_t start = f.prep_on_box_edge ? lane_start_y(data, f, lane) : f.prep_band_y;
    return std::clamp(start + std::max<int32_t>(0, data.lane_band_drop[lane]), start,
                      std::max(start, f.prep_y - kBandThickness));
}

int32_t linear_hub_required_height(const FilamentPathData& data, BaseGeometry g) {
    // The short stub under a hub on the head holds no buffer at any height, so only the head's
    // size asks for room there.
    const bool wants_buffer = data.buffer_present && !data.hub_on_toolhead && !data.buffer_in_hub;
    const auto fits = [&](int32_t height) {
        g.height = height;
        const int32_t scale = canvas_head_scale(data, g);
        const int32_t nozzle = linear_hub_nozzle_y(data, g, scale);
        const LinearHubFrame f = compute_linear_hub_frame(data, g, toolhead_top_y(nozzle, scale));
        if (f.tool_scale != scale || (wants_buffer && !f.has_buffer))
            return false;
        // The hub stands low enough for its lanes' bus: none of them climbs back to reach it.
        const bool bus =
            data.topology == static_cast<int>(PathTopology::HUB) && !data.hub_on_toolhead;
        if (bus && !hub_bus_fits(data, f))
            return false;
        if (data.view_hub_h <= 0)
            return true;
        // A pass-through unit's own drawing needs its room between the lanes and the hub.
        if (has_through_art(data) && f.through.w <= 0)
            return false;
        // Whatever stands between, the head stands clear below where the lanes leave the
        // unit: their bands, a run of tube and the room over the head.
        const int32_t head_top = toolhead_top_y(nozzle, scale);
        if (head_top - f.prep_band_y < 6 * f.sensor_r + kBandThickness)
            return false;
        // Under a view scale the hub keeps the room over the head, the trunk from the hub to the
        // head its least length, and a buffer on the trunk its even gaps: as much room over it
        // as the bypass merge and toolhead band take under it.
        const int32_t r = f.sensor_r;
        if (f.output_y + 2 * r > toolhead_top_y(nozzle, scale))
            return false;
        if (bus && toolhead_top_y(nozzle, scale) - f.output_y < (int32_t)(kHubTrunkHubs * f.hub_h))
            return false;

        return !wants_buffer || f.buffer_y - f.cap_h / 2 - f.output_y >= 3 * r;
    };
    const int32_t own = g.height;
    // Under a view scale the answer is the least height that lays it out, so a unit above
    // can take what the path leaves; otherwise a canvas that fits keeps its own.
    const bool least = data.view_hub_h > 0;
    if (own <= 0 || (!least && fits(own)))
        return own;
    if (least) {
        // The layout's room is not monotonic in the height (the head's scale steps with it), so
        // the least height is the first that fits, walked up. Above the head's top stand at
        // least the lanes' bus room and the hub (two and a half hub heights together) and the
        // room over the head; heights short of that lay out no frame.
        const auto head_room = [&](int32_t height) {
            BaseGeometry at = g;
            at.height = height;
            const int32_t scale = canvas_head_scale(data, at);
            return toolhead_top_y(linear_hub_nozzle_y(data, at, scale), scale) - g.y_off;
        };
        const int32_t ceiling = height_search_ceiling(own, data);
        int32_t h = data.view_hub_h;
        const int32_t stack = data.view_hub_h * 5 / 2 + 3 * data.theme.sensor_radius;
        while (h <= ceiling && head_room(h) < stack)
            h += 2;
        for (; h <= ceiling; h += 2)
            if (fits(h))
                return h;
        return own;
    }
    int32_t lo = own + 1, hi = own * 4;
    // Where even four times the height does not lay it out at full size, no height asked for
    // would: the canvas keeps its own.
    if (!fits(hi))
        return own;
    while (lo < hi) {
        const int32_t mid = lo + (hi - lo) / 2;
        if (fits(mid))
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

float hub_bus_min_drop(const FilamentPathData& data) {
    // A band on a lane's drop needs room on it.
    for (int i = 0; i < LV_MIN(data.slot_count, FilamentPathData::kMaxSlots); ++i)
        if (lane_load_mark(data, i, /*tube_shows_run=*/true) == LaneLoadMark::OnTube)
            return 4.0f * (float)data.theme.tube_gauge;
    return 0.0f;
}

float hub_junction_drop(const FilamentPathData& data, const LinearHubFrame& f) {
    return std::max(hub_bus_min_drop(data), (float)(f.hub_h / 2 + kBandThickness));
}

float hub_bus_top(const FilamentPathData& data, const LinearHubFrame& f,
                  const pg::MergeLaneIn* bus_in, int n) {
    // A lane downhill of the hub runs back up the bus to the hub's face: it drops at least as
    // far as that run rises, so it never climbs above its own start (half the theme's hub width,
    // the narrowest the hub is drawn, measures the run long).
    const float k = f.bus_slope;
    const float half_w = (float)f.hub_box_w / 2.0f;
    float climb = 0.0f;
    for (int i = 0; i < n; ++i) {
        const float dx = bus_in[i].slot_x - (float)f.center_x;
        if (dx * k > 0.0f)
            climb = std::max(climb, std::fabs(k) * std::max(0.0f, std::fabs(dx) - half_w));
    }
    return pg::merge_bus_y_at(bus_in, n, (float)f.center_x, hub_bus_fillet(data),
                              std::max(hub_junction_drop(data, f), climb), k) -
           (float)(f.hub_h / 2);
}

bool hub_bus_fits(const FilamentPathData& data, const LinearHubFrame& f) {
    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    pg::MergeLaneIn starts[FilamentPathData::kMaxSlots];
    for (int i = 0; i < n; ++i)
        starts[i] = {f.hub_bus[i].pts[0].x, f.hub_bus[i].pts[0].y};
    return n <= 0 || (float)(f.hub_y - f.hub_h / 2) + 0.5f >= hub_bus_top(data, f, starts, n);
}

namespace {
// The share of the canvas an on-head selector stands below the lanes' row, past half a hub.
constexpr float kOnHeadSelectorDropRatio = 0.02f;
// The least gap kept between the hub's sensor room and the bypass merge (or the buffer's room).
constexpr int32_t kHubMergeGap = 8;

/// Sets the hub box's top at @p top, its center row and its outlet under it with it.
void set_hub_top(LinearHubFrame& f, int32_t top) {
    f.hub_y = top + f.hub_h / 2;
    f.output_y = f.hub_y + f.hub_h / 2;
    if (f.hub_face)
        f.hub_face->cy = (float)f.hub_y;
}

int32_t hub_top_of(const LinearHubFrame& f) {
    return f.hub_y - f.hub_h / 2;
}

/// What compute_linear_hub_frame()'s steps share: the canvas, the frame being laid out, and
/// the head's top, which moves down when the head shrinks to fit.
struct HubFrameCtx {
    const FilamentPathData& data;
    const BaseGeometry& g;
    LinearHubFrame& f;
    int32_t glyph_top;
    bool linear = false;
    bool hub_unit = false;             ///< a hub under the unit's lanes, not on the head
    bool trunk_buffer = false;         ///< the buffer stands on the trunk, not in the hub box
    bool selector_buffer = false;      ///< LINEAR's selector with a buffer on the trunk below it
    int32_t r = 0;                     ///< the sensor radius
    int32_t buf_box_h = 0;             ///< the buffer capsule's height
    int32_t badges_bottom = INT32_MIN; ///< the lowest lane number's bottom, plus a radius
    int32_t lanes_top = 0;             ///< the highest a hub's top stands: under the lanes' starts
    bool buffer_placed = false;        ///< place_buffer_under_unit() decided the buffer's place
};

// The gap above and below a buffer on the trunk, and the room a selector's jog to the center
// takes above it.
int32_t buffer_gap(const HubFrameCtx& c) {
    return c.r;
}
int32_t jog_room(const HubFrameCtx& c) {
    return 2 * c.r;
}

/// The room the trunk keeps under a hub: with a buffer, a gap, the buffer and an equal gap, each
/// gap the buffer's least gap plus the band's clear room above the head where the bypass merges
/// and the toolhead band sit; with none, only that room, and a radius more where the bypass
/// merges below the hub (the output sensor stands inside the hub box).
int32_t room_under_hub(const HubFrameCtx& c, bool buffer) {
    if (buffer)
        return 2 * (buffer_gap(c) + 2 * c.r) + c.buf_box_h;
    return (lays_out_bypass(c.data) ? c.r : 0) + 2 * c.r;
}

/// The lowest a hub's top stands and still leaves its sensor room and a gap above the bypass
/// merge, or above the buffer's room when the trunk carries one.
int32_t lowest_free_hub_top(const HubFrameCtx& c) {
    const LinearHubFrame& f = c.f;
    const int32_t buffer_room = 2 * f.sensor_r + 2 * c.buf_box_h;
    const int32_t next_y = f.bypass_merge_y - (f.has_buffer ? buffer_room : 0);
    return next_y - f.hub_h - 2 * f.sensor_r - kHubMergeGap;
}

/// The ratio layout's rows, the lanes' row moved onto the spool box's edge where they leave it
/// there, and the sizes every later step reads.
void base_rows(const FilamentPathData& data, const BaseGeometry& g, LinearHubFrame& f) {
    f.bypass_beside_hub = data.bypass_side_entry;
    f.entry_y = g.y_off + (int32_t)(g.height * kEntryYRatio);
    f.prep_y = lanes_row_y(data, g);
    f.prep_band_y = lanes_leave_y(data, g);
    if (f.prep_band_y != f.prep_y) {
        f.entry_y = f.prep_band_y;
        f.prep_on_box_edge = true;
    }
    f.hub_y = g.y_off + (int32_t)(g.height * kHubYRatio);
    f.hub_h = data.view_hub_h > 0 ? data.view_hub_h : (int32_t)(g.height * kHubHeightRatio);
    f.toolhead_y = g.y_off + (int32_t)(g.height * kToolheadYRatio);
    // The selector is part of the unit, butted against the prep sensors.
    if (data.hub_on_toolhead)
        f.selector_y =
            f.prep_y + (int32_t)(g.height * (kHubHeightRatio / 2 + kOnHeadSelectorDropRatio));
    f.sensor_r = data.theme.sensor_radius;
    f.cap_h = data.view_cap_h > 0 ? data.view_cap_h : buffer_capsule_height(f.hub_h);
    // A buffer riding in the hub box takes no room on the trunk. A selector drawn as its rail
    // art carries it on the art itself.
    f.rail = rail_art_rect(data, g);
    f.buffer_in_hub = data.buffer_present && data.buffer_in_hub && !data.hub_on_toolhead;
    f.tool_scale = canvas_head_scale(data, g);
    f.nozzle_y = linear_hub_nozzle_y(data, g, f.tool_scale);
}

/// Under a drawn unit each lane's number stands centered on its band, the band dropped below
/// the lane's start by at least half a number (the least drop): the lowest number's bottom
/// plus a radius, INT32_MIN when no lane drops its band.
/// @p over, where given, takes only the lanes it gives a shift for (by index), each number's
/// bottom moved by that shift.
template <typename Over>
int32_t lane_numbers_bottom(const FilamentPathData& data, const LinearHubFrame& f, Over over) {
    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    int32_t least_drop = INT32_MAX;
    for (int i = 0; i < n; ++i)
        if (data.lane_band_drop[i] > 0)
            least_drop = std::min(least_drop, data.lane_band_drop[i]);
    int32_t bottom = INT32_MIN;
    for (int i = 0; i < n; ++i) {
        if (data.lane_band_drop[i] <= 0)
            continue;
        if (const std::optional<int32_t> shift = over(i))
            bottom = std::max(bottom, lane_band_y(data, f, i) + least_drop + f.sensor_r + *shift);
    }
    return bottom;
}

int32_t lane_numbers_bottom(const FilamentPathData& data, const LinearHubFrame& f) {
    return lane_numbers_bottom(data, f, [](int) { return std::optional<int32_t>(0); });
}

/// The selector's bottom edge: its rail art's outlet, or the bar's bottom.
int32_t selector_bottom(const HubFrameCtx& c) {
    const LinearHubFrame& f = c.f;
    return f.rail.w > 0 ? rail_outlet_y(*c.data.rail_art, f.rail) : f.prep_y + c.r + f.hub_h;
}

/// A selector (a bar, or its rail art) with a buffer: the filament leaves under the active lane
/// and jogs to the center, and the buffer stands on the final drop below that jog. The selector
/// rises toward the lanes to make the room, as a hub does.
void raise_selector_for_buffer(HubFrameCtx& c) {
    if (!c.selector_buffer)
        return;
    LinearHubFrame& f = c.f;
    const int32_t deficit =
        selector_bottom(c) - (c.glyph_top - room_under_hub(c, c.trunk_buffer) - jog_room(c));
    if (deficit > 0 && f.rail.w > 0) {
        const int32_t min_top = lanes_leave_y(c.data, c.g) + art_fan_room(c.data, c.g);
        f.rail.y -= LV_MIN(deficit, LV_MAX(0, f.rail.y - min_top));
    } else if (deficit > 0 && f.prep_on_box_edge) {
        // The bar stays butted against the prep sensors; they rise toward the box edge,
        // keeping a band's room under it.
        f.prep_y -= LV_MIN(deficit, LV_MAX(0, f.prep_y - (f.prep_band_y + 2 * c.r)));
    }
}

/// Without a view scale, a canvas too short for the risen unit and the room under it above a
/// full-size head draws a smaller head, down to a third of its size. A view scale keeps its
/// head at every height: the art above gives up the room instead.
void fit_toolhead_scale(HubFrameCtx& c) {
    if (!(c.hub_unit || c.selector_buffer) || c.data.view_hub_h > 0)
        return;
    LinearHubFrame& f = c.f;
    const int32_t min_scale = LV_MAX(3, canvas_head_scale(c.data, c.g) / 3);
    const auto need = [&] {
        const int32_t under = room_under_hub(c, c.trunk_buffer);
        return c.hub_unit ? c.lanes_top + f.hub_h + under
                          : selector_bottom(c) + under + jog_room(c);
    };
    while (f.tool_scale > min_scale && c.glyph_top < need()) {
        --f.tool_scale;
        f.nozzle_y = linear_hub_nozzle_y(c.data, c.g, f.tool_scale);
        c.glyph_top = toolhead_top_y(f.nozzle_y, f.tool_scale);
    }
}

/// The head, its inlet and the trunk's column; the rows just over the head (the toolhead band
/// and the bypass merge), and a hub on the head over its short stub.
void place_head(HubFrameCtx& c) {
    const FilamentPathData& data = c.data;
    const BaseGeometry& g = c.g;
    LinearHubFrame& f = c.f;
    const helix::ui::ToolheadInlet inlet = path_toolhead_inlet(f.nozzle_y, f.tool_scale);
    // The head is drawn first and the tube painted over it, down to the head's filament inlet.
    f.inlet_y = inlet.y;
    // Under a view scale a hub under its own lanes stands centered on them, the trunk and head
    // with it, so each lane drops straight into its entry.
    int32_t trunk_x = g.center_x;
    if (data.view_hub_h > 0 && c.hub_unit && data.slot_count > 1 &&
        data.slot_count <= FilamentPathData::kMaxSlots && data.offpage_before <= 0 &&
        data.offpage_after <= 0)
        trunk_x = (g.slot_x[0] + g.slot_x[data.slot_count - 1]) / 2;
    f.head_x = trunk_x + inlet.dx;
    f.center_x = trunk_x;
    // The toolhead sensor band stays in the clear room above the head, so the tube never
    // runs down over the head's face to reach it.
    f.toolhead_y = LV_MIN(f.toolhead_y, c.glyph_top - c.r);
    f.bypass_merge_y = g.y_off + (int32_t)(g.height * kBypassMergeYRatio);
    if (c.hub_unit)
        f.bypass_merge_y = LV_MIN(f.bypass_merge_y, c.glyph_top - 2 * c.r);
    // The hub moves down to the print head with a short shared stub below. A direct feed
    // enters the head past that hub, so the bypass merges midway down the stub.
    if (data.hub_on_toolhead) {
        const int32_t stub = hub_stub_height(g);
        f.hub_y = f.toolhead_y - stub - f.hub_h / 2;
        f.bypass_merge_y = f.toolhead_y - stub / 2;
    }
}

/// The buffer hangs just under the outlet: on many units it is built onto the unit itself, so
/// it never stands down by the toolhead. Where it cannot fit above the bypass merge (or the
/// toolhead sensor), its reading moves to the outlet's band. A buffer
/// place_buffer_under_unit() placed stays where it is.
void hang_buffer_under_outlet(HubFrameCtx& c) {
    LinearHubFrame& f = c.f;
    if (!f.has_buffer || c.buffer_placed)
        return;
    f.buffer_y = f.output_y + 2 * f.sensor_r + c.buf_box_h;
    f.buf_fil_top = f.buffer_y - c.buf_box_h;
    const int32_t floor =
        LV_MIN(lays_out_bypass(c.data) ? f.bypass_merge_y : f.toolhead_y, c.glyph_top);
    if (f.buffer_y + c.buf_box_h / 2 + 2 * f.sensor_r > floor) {
        f.has_buffer = false;
        f.sync_on_output = true;
    }
}

/// Places the buffer evenly between the unit's outlet (f.output_y) and the head: the gap above
/// it equals the gap below, and the one below holds the bypass merge and the toolhead band in
/// the clear room over the head. @p top is the highest its gap may start (a selector's jog to
/// the center ends there), which only ever pushes it lower. A room too short for even gaps
/// keeps that room below and at least the buffer's gap above; shorter still, the buffer's
/// reading moves to the unit's outlet band.
void place_buffer_under_unit(HubFrameCtx& c, int32_t top) {
    LinearHubFrame& f = c.f;
    c.buffer_placed = true;
    f.toolhead_y = c.glyph_top - c.r;
    if (lays_out_bypass(c.data))
        f.bypass_merge_y = c.glyph_top - 2 * c.r;
    if (!f.has_buffer)
        return;
    const int32_t half = c.buf_box_h / 2;
    const int32_t below = buffer_gap(c) + 2 * c.r;
    int32_t y = LV_MAX((f.output_y + c.glyph_top) / 2, top + below + half);
    y = LV_MIN(y, c.glyph_top - below - half);
    if (y - half < LV_MAX(f.output_y, top) + buffer_gap(c)) {
        f.has_buffer = false;
        f.sync_on_output = true;
        return;
    }
    f.buffer_y = y;
    f.buf_fil_top = LV_MAX(LV_MAX(f.output_y, top), y - half - below);
}

/// HUB with no bypass lane and no buffer: the hub hangs above the toolhead glyph, giving the
/// lanes the height it would otherwise occupy. The stack only ever moves it down; a canvas
/// too short for it keeps the ratio layout.
void stack_hub_over_head(HubFrameCtx& c) {
    LinearHubFrame& f = c.f;
    if (c.linear || c.data.hub_on_toolhead || lays_out_bypass(c.data) || f.has_buffer)
        return;
    const int32_t gap = f.hub_h / 2 + 2 * f.sensor_r;
    const int32_t hub_bottom = c.glyph_top - 2 * gap;
    const int32_t stacked_hub_y = hub_bottom - f.hub_h / 2;
    if (stacked_hub_y > f.hub_y) {
        f.hub_stacked = true;
        f.hub_y = stacked_hub_y;
        // The toolhead sensor band sits in the clear gap above the glyph.
        f.toolhead_y = (hub_bottom + c.glyph_top) / 2;
    }
}

/// The frame's colors and the path's filament and error state.
void resolve_frame_state(const FilamentPathData& data, const BaseGeometry& g, LinearHubFrame& f) {
    const ThemeCache& theme = data.theme;
    f.idle_color = theme.color_idle;
    f.active_color = lv_color_hex(data.filament_color);
    f.hub_bg = theme.color_hub_bg;
    f.hub_border = theme.color_hub_border;
    f.error_color = theme.color_error;

    f.output_x = f.center_x;
    if (data.topology == static_cast<int>(PathTopology::LINEAR) && data.active_slot >= 0 &&
        data.active_slot < g.slot_count) {
        f.output_x = data.anim.output_x_active ? data.anim.output_x_current
                                               : linear_exit_x(data, g, data.active_slot);
    }

    f.has_error = data.error_segment > 0;
    f.error_seg = static_cast<PathSegment>(data.error_segment);
    f.fil_seg = static_cast<PathSegment>(data.filament_segment);
    f.states = compute_slot_render_states(&data);
}

/// Where a pass-through unit's art went: the highest the hub's top may stand under it, and
/// whether the art took the selector's slot (the hub then hangs right under it).
struct ThroughPlacement {
    int32_t floor = INT32_MIN;
    bool in_slot = false;
};

/// A pass-through unit stands between the lanes' sensors and the hub, as tall as the room
/// above the hub's lowest place allows; the lanes run into the hub from its outlets. With no
/// room above the hub's place the art takes the selector's slot and the hub hangs below it,
/// clear of the bypass merge: the buffer keeps its place under the hub where the room is there,
/// otherwise its sync reading moves to the hub's outlet band.
ThroughPlacement place_through_art(HubFrameCtx& c) {
    const FilamentPathData& data = c.data;
    LinearHubFrame& f = c.f;
    ThroughPlacement out;
    const int32_t fan = art_fan_room(data, c.g);
    const int32_t lowest_hub_top =
        f.hub_stacked ? hub_top_of(f)
                      : LV_MIN(lowest_free_hub_top(c),
                               c.glyph_top - room_under_hub(c, c.trunk_buffer) - f.hub_h);
    // The lanes converge from the whole row of spools onto the unit: twice a rail's room.
    const int32_t top = f.prep_band_y + 2 * fan;
    const int32_t bottom =
        LV_MIN(lowest_hub_top - 2 * fan, top + (int32_t)(c.g.height * kThroughMaxHRatio));
    f.through = through_art_rect(data, c.g, top, bottom, f.center_x);
    if (f.through.w > 0) {
        // Clear of the art's outlets by the lanes' room to turn.
        out.floor = f.through.y + f.through.h + 2 * fan;
        return out;
    }
    if (!has_through_art(data))
        return out;
    const RailArtRect slot = selector_slot_rect(data, c.g);
    const int32_t below = slot.y + slot.h + fan;
    const int32_t limit = (lays_out_bypass(data) ? f.bypass_merge_y : c.glyph_top) - 2 * f.sensor_r;
    if (slot.w <= 0 || below + f.hub_h > limit)
        return out;
    f.through = slot;
    out.floor = below;
    out.in_slot = true;
    if (below + f.hub_h + 2 * buffer_gap(c) + c.buf_box_h + 2 * c.r > c.glyph_top) {
        f.has_buffer = false;
        f.sync_on_output = c.trunk_buffer;
    }
    return out;
}

/// Where each lane starts its run to the hub: the on-toolhead selector's bottom edge, a
/// pass-through unit's outlet, else the foot of its band under the unit's edge. Returns the lane
/// count.
int gather_bus_starts(const HubFrameCtx& c, pg::MergeLaneIn* bus_in) {
    const FilamentPathData& data = c.data;
    const LinearHubFrame& f = c.f;
    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    for (int i = 0; i < n; i++) {
        int32_t start_y = lane_band_y(data, f, i);
        int32_t start_x = c.g.slot_x[i];
        if (data.hub_on_toolhead)
            start_y = f.selector_y + f.hub_h / 2;
        if (f.through.w > 0) {
            start_x = rail_outlet_x(*data.rail_art, f.through, i);
            start_y = rail_outlet_y(*data.rail_art, f.through);
        }
        bus_in[i] = {(float)start_x, (float)start_y};
    }
    return n;
}

/// The hub's top, every rule in the order it applies, each later one winning:
/// 1. Under a pass-through unit's art, clear of its outlets (or right under it in the
///    selector's slot).
/// 2. Never over the lanes' numbers, nor over the bus (hub_bus_top(): its center on it).
/// 3. A hub whose place leaves too little room under it, and every hub under a view scale,
///    rises toward the lanes (under the art and the lanes' starts still): the room under it is
///    sized for the buffer the hub still carries. Under a view scale it stands on the lanes'
///    bus as high as the bus runs, so the lanes' drops onto it stay short, and whatever the
///    canvas has past that goes to the trunk down to the head. Where it reaches a lane's tap
///    rows the lane keeps its taps (hit-testing gives a lane its own zone).
/// Every bound on its top holds for its sheared corners too (pathgeo::HubFace::reach()).
/// @p risen is set when rule 3 placed it.
int32_t choose_hub_top(const HubFrameCtx& c, const ThroughPlacement& art,
                       const pg::MergeLaneIn* bus_in, int n, bool& risen) {
    const FilamentPathData& data = c.data;
    const LinearHubFrame& f = c.f;
    risen = false;
    int32_t top = hub_top_of(f);
    if (art.in_slot)
        top = art.floor;
    else if (f.through.w > 0)
        top = LV_MAX(top, art.floor);
    if (data.hub_on_toolhead)
        return top;
    // A hub sheared to the bus's slope reaches this far above its center column's top.
    const int32_t reach = f.hub_face ? f.hub_face->reach() : 0;
    if (top - reach < c.badges_bottom)
        top = c.badges_bottom + reach;
    // Its sheared corners keep the room under it too: the bypass merge and the toolhead band.
    const int32_t roomy_top = c.glyph_top - room_under_hub(c, f.has_buffer) - f.hub_h - reach;
    const int32_t bus_top = n > 0 ? (int32_t)std::ceil(hub_bus_top(data, f, bus_in, n)) : top;
    const bool scaled = data.view_hub_h > 0;
    if (!scaled) {
        // Without a view scale the hub keeps its place, lowered under the lanes' bus where it
        // stands higher.
        top = LV_MAX(top, bus_top);
        if (top <= roomy_top)
            return top;
    }
    int32_t rise_to = roomy_top;
    if (scaled && n > 0) {
        // On the bus, as high as it runs: the lanes' drops onto it stay short.
        rise_to = std::min(roomy_top, bus_top);
    }
    risen = true;
    // A hub on the bus already keeps its top edge clear under the lanes' starts (hub_bus_top());
    // past that only the numbers of the lanes over it bound it, its top edge sloping under them.
    int32_t floor = c.lanes_top + reach;
    if (f.hub_face) {
        const pg::HubFace& face = *f.hub_face;
        floor = lane_numbers_bottom(data, f, [&](int i) -> std::optional<int32_t> {
            const float x = (float)c.g.slot_x[i];
            if (x <= face.cx - face.half_w || x >= face.cx + face.half_w)
                return std::nullopt;
            return -(int32_t)std::floor(face.offset(x));
        });
    }
    return LV_MAX(LV_MAX(rise_to, floor), art.floor);
}
} // namespace

LinearHubFrame compute_linear_hub_frame(const FilamentPathData& data, const BaseGeometry& g) {
    return compute_linear_hub_frame(
        data, g, toolhead_top_y(linear_hub_nozzle_y(data, g), canvas_head_scale(data, g)));
}

namespace {

/// The frame with the head no larger than @p scale_cap (0: no cap).
LinearHubFrame build_linear_hub_frame(const FilamentPathData& data, const BaseGeometry& g,
                                      int32_t glyph_top, int32_t scale_cap) {
    LinearHubFrame f;
    base_rows(data, g, f);
    if (scale_cap > 0 && f.tool_scale > scale_cap) {
        f.tool_scale = scale_cap;
        f.nozzle_y = linear_hub_nozzle_y(data, g, f.tool_scale);
        glyph_top = toolhead_top_y(f.nozzle_y, f.tool_scale);
    }
    HubFrameCtx c{data, g, f, glyph_top};
    c.linear = data.topology == static_cast<int>(PathTopology::LINEAR);
    c.hub_unit = !c.linear && !data.hub_on_toolhead;
    c.trunk_buffer = data.buffer_present && !f.buffer_in_hub;
    c.selector_buffer = c.linear && !data.hub_on_toolhead && c.trunk_buffer;
    c.r = f.sensor_r;
    c.buf_box_h = f.cap_h;
    // The lanes' bus needs a band's room between where they leave the spools and the hub top,
    // clear of the lanes' numbers.
    c.badges_bottom = lane_numbers_bottom(data, f);
    c.lanes_top =
        std::max((f.prep_on_box_edge ? f.prep_band_y : f.prep_y + c.r) + 2 * c.r, c.badges_bottom);

    raise_selector_for_buffer(c);
    fit_toolhead_scale(c);
    place_head(c);
    f.has_buffer = c.trunk_buffer;
    stack_hub_over_head(c);

    // LINEAR's selector is butted against the prep sensors; the output sensor against the hub's
    // bottom (mirroring the hub-top entries), or at the selected gate's outlet on rail art.
    set_hub_top(f, c.linear ? f.prep_y + f.sensor_r : hub_top_of(f));
    if (f.rail.w > 0)
        f.output_y = rail_outlet_y(*data.rail_art, f.rail);
    // The buffer stands on the drop below the jog from the outlet to the center.
    if (c.selector_buffer && f.has_buffer)
        place_buffer_under_unit(c, f.output_y + jog_room(c));
    resolve_frame_state(data, g, f);
    // The hub is only as wide as its label: the lanes all enter it at its center.
    f.hub_box_w = data.theme.hub_width;
    if (c.linear) {
        hang_buffer_under_outlet(c);
        return f;
    }

    const ThroughPlacement art = place_through_art(c);
    pg::MergeLaneIn bus_in[FilamentPathData::kMaxSlots];
    const int bus_n = gather_bus_starts(c, bus_in);
    // A selector on the head gathers its lanes level at its bottom.
    f.bus_slope = data.hub_on_toolhead ? 0.0f : lane_starts_slope(data, g, f);
    // A hub under the unit stands on its lanes' bus, its face at the bus's slope; one on the head
    // takes its lanes' drops into its top.
    f.hub_on_bus = c.hub_unit;
    if (c.hub_unit) {
        const HubBoxShape shape = hub_section_shape(data, g, f);
        f.hub_face = pg::HubFace{(float)shape.cx, (float)f.hub_y, (float)(shape.width / 2),
                                 (float)(f.hub_h / 2), f.bus_slope};
    }
    bool risen = false;
    const int32_t hub_top = choose_hub_top(c, art, bus_in, bus_n, risen);
    set_hub_top(f, hub_top);
    // Under the risen hub the buffer sits centered with even gaps, and below it the bypass
    // merges and the toolhead band sits in the clear room above the head.
    if (risen)
        place_buffer_under_unit(c, f.output_y);
    if (f.hub_face) {
        pg::build_merge_junction(bus_in, bus_n, *f.hub_face, f.hub_bus);
    } else {
        pg::build_merge_bus(bus_in, bus_n, (float)f.center_x, (float)hub_top, hub_bus_fillet(data),
                            f.hub_bus, hub_bus_min_drop(data), f.bus_slope);
    }
    // Units on the hub's other pages: a chip beside the hub, drawn with it.
    if (!data.hub_on_toolhead) {
        f.stubs[0] = {data.offpage_before > 0, data.offpage_before, data.offpage_before_drying};
        f.stubs[1] = {data.offpage_after > 0, data.offpage_after, data.offpage_after_drying};
    }
    // The buffer stands centered on the trunk between the hub and the head.
    if (f.has_buffer && !c.buffer_placed)
        place_buffer_under_unit(c, f.output_y);
    place_offpage_chips(data, g, f);
    return f;
}

} // namespace

LinearHubFrame compute_linear_hub_frame(const FilamentPathData& data, const BaseGeometry& g,
                                        int32_t glyph_top) {
    LinearHubFrame f = build_linear_hub_frame(data, g, glyph_top, 0);
    // A tall head leaves a hub on the bus no room under it: the hub would climb over the bus
    // and cut its lanes' drops short, so the head gives way first. Under a view scale the head
    // keeps the scale's size and the unit above gives up the room instead.
    const int32_t min_scale = LV_MAX(3, canvas_head_scale(data, g) / 3);
    while (data.view_hub_h <= 0 && f.hub_on_bus && !data.hub_on_toolhead &&
           f.tool_scale > min_scale && !hub_bus_fits(data, f))
        f = build_linear_hub_frame(data, g, glyph_top, f.tool_scale - 1);
    return f;
}

namespace {

// The Y @p fraction of the way from @p top to @p bottom.
int32_t row_between(int32_t top, int32_t bottom, float fraction) {
    return top + (int32_t)((bottom - top) * fraction);
}

} // namespace

namespace {
namespace tr = helix::ui::tuberoute;

/// The router's settings for lanes converging under a view scale: a tube's clearance between
/// any two, short fillets, 45-degree jogs where the height allows and the flattest a lane
/// takes (kLaneMinSlope) where it does not, never a sideways run, the jogs low near the sinks.
tr::RouterConfig scaled_router(float clearance, float slope) {
    tr::RouterConfig cfg;
    cfg.clearance = clearance;
    cfg.fillet_r = kScaledFillet;
    cfg.slope = slope;
    cfg.alt_slope = slope > kLaneMinSlope ? kLaneMinSlope : 0.0f;
    cfg.allow_horizontal = false;
    cfg.align = 1.0f;
    return cfg;
}
} // namespace

float lane_clearance(const FilamentPathData& data) {
    return (float)LV_MAX(haloed_tube_width(data.theme.tube_gauge) + 2,
                         2 * data.theme.sensor_radius + 2);
}

float view_unit(const FilamentPathData& data) {
    return data.view_unit > 0.0f ? data.view_unit : (float)data.view_hub_h / kPathHubUnits;
}

bool route_lanes(const pg::PathPoint* sources, pg::MergeLaneOut* out, int n, float clearance) {
    if (n <= 0 || n > tr::kMaxTraces)
        return false;
    pg::PathPoint sinks[tr::kMaxTraces];
    for (int i = 0; i < n; ++i)
        sinks[i] = out[i].pts[3];
    const tr::Bus bus{sources, sinks, n};
    tr::Trace traces[tr::kMaxTraces];
    if (tr::plan_routes(&bus, 1, scaled_router(clearance, 1.0f), traces, tr::kMaxTraces) !=
        tr::RouteStatus::Ok)
        return false;
    for (int i = 0; i < n; ++i) {
        const tr::Trace& t = traces[i];
        if (t.count == 4) {
            for (int k = 0; k < 4; ++k)
                out[i].pts[k] = t.pts[k];
        } else {
            const pg::PathPoint a = t.pts[0], b = t.pts[t.count - 1];
            out[i].pts[0] = a;
            out[i].pts[1] = {a.x, a.y + (b.y - a.y) / 3.0f};
            out[i].pts[2] = {a.x, a.y + 2.0f * (b.y - a.y) / 3.0f};
            out[i].pts[3] = b;
        }
    }
    return true;
}

namespace {
template <typename BoundsAt>
int32_t shrink_to_height(int32_t scale, float max_h, BoundsAt bounds_at) {
    while (scale > kMinHeadScale) {
        const GlyphBounds b = bounds_at(scale);
        if ((float)(b.bottom - b.top) <= max_h)
            break;
        --scale;
    }
    return scale;
}
} // namespace

int32_t head_scale_within_height(int32_t scale, float max_h) {
    return shrink_to_height(scale, max_h, [](int32_t s) { return toolhead_glyph_bounds(0, 0, s); });
}

int32_t head_scale_within_height(helix::ToolheadStyle style, int32_t scale, float max_h) {
    return shrink_to_height(
        scale, max_h, [style](int32_t s) { return helix::ui::toolhead_bounds(style, 0, 0, s); });
}

namespace {
/// The share of the canvas width a row of per-lane heads may take under a view scale.
constexpr int32_t kHeadRowShareNum = 1, kHeadRowShareDen = 2;
/// The gap a scaled row of heads' tool tags leaves above the canvas bottom.
constexpr int32_t kHeadsFootMargin = 2;
/// View units (path_view_scale.h) at and below which a per-lane path takes its compact runs,
/// and at and above which its full ones.
constexpr float kCompactViewUnit = 5.0f;
constexpr float kRoomyViewUnit = 9.0f;
/// A PARALLEL lane's least run from its outlet to its head, in view units: compact, roomy.
constexpr float kParallelRunCompact = 6.0f, kParallelRunRoomy = 9.2f;
/// The most a tool changer's heads grow past the view's own head, into the room their canvas
/// leaves under the lanes.
constexpr float kParallelHeadGrowMax = 1.6f;

/// The least run, in pixels, of @p compact view units on a compact view and @p full on a roomy
/// one: a compact view spends more of its column on text that does not shrink with it.
float least_run_px(const FilamentPathData& data, float compact, float full) {
    const float unit = view_unit(data);
    const float roomy =
        std::clamp((unit - kCompactViewUnit) / (kRoomyViewUnit - kCompactViewUnit), 0.0f, 1.0f);
    return (compact + (full - compact) * roomy) * unit;
}

/// The width one head at @p scale takes in a row: its drawing and the gap to its neighbor.
int32_t head_row_width(const FilamentPathData& data, int32_t scale) {
    const GlyphBounds b = toolhead_glyph_bounds(0, 0, scale);
    return (b.right - b.left) + 4 * data.theme.sensor_radius;
}

/// The narrowest step between neighboring lanes of @p n; a lone lane's is the row's share of
/// the canvas.
int32_t narrowest_lane_pitch(const BaseGeometry& g, int n) {
    if (n < 2)
        return g.width * kHeadRowShareNum / kHeadRowShareDen;
    int32_t pitch = INT32_MAX;
    for (int i = 1; i < n; i++)
        pitch = std::min(pitch, std::abs(g.slot_x[i] - g.slot_x[i - 1]));
    return pitch;
}

/// The size of @p heads per-lane heads standing in a row: under a view scale the hub layout's
/// (no taller than kHeadUnits), shrunk where the row would take more than kHeadRowShare of the
/// canvas width, so several heads leave the drawing above its height.
int32_t per_lane_tool_scale(const FilamentPathData& data, const BaseGeometry& g, int heads) {
    const int32_t base = canvas_head_scale(data, g);
    if (data.view_hub_h <= 0)
        return std::min(base, LV_MAX(6, base * 2 / 3));
    const int32_t budget = g.width * kHeadRowShareNum / kHeadRowShareDen;
    const auto row = [&](int32_t scale) { return heads * head_row_width(data, scale); };
    const float unit = view_unit(data);
    int32_t scale = head_scale_within_height(base, kHeadUnits * unit);
    while (heads > 1 && scale > kMinHeadScale && row(scale) > budget)
        --scale;
    return scale;
}
/// Where a row of per-lane heads stands: @p ratio of the way down the canvas, or under a view
/// scale on its foot, with room for the tool tags hanging below them and no more.
int32_t per_lane_heads_bottom(const FilamentPathData& data, const BaseGeometry& g, float ratio) {
    if (data.view_hub_h > 0)
        return g.y_off + g.height - data.theme.tool_tag_h / 2 - kHeadsFootMargin;
    return g.y_off + (int32_t)(g.height * ratio);
}

/// The columns a per-lane head stands in with its drawing, shifted by the art's inlet offset,
/// and its tool tag, which overhangs the drawing's lower right, inside the canvas. A canvas
/// narrower than the head keeps it at the left edge.
struct HeadColumns {
    int32_t lo, hi;
};

HeadColumns head_columns(const FilamentPathData& data, const BaseGeometry& g, int32_t nozzle_y,
                         int32_t scale) {
    const GlyphBounds b =
        toolhead_glyph_bounds(path_toolhead_inlet(nozzle_y, scale).dx, nozzle_y, scale);
    int32_t left = b.left, right = b.right;
    if (data.theme.tool_tag_w > 0) {
        const lv_area_t tag = toolhead_badge_rect(b, data.theme.tool_tag_w, data.theme.tool_tag_h,
                                                  data.theme.tool_tag_inset);
        left = std::min(left, tag.x1);
        right = std::max(right, tag.x2);
    }
    const int32_t lo = g.x_off - left;
    return {lo, std::max(lo, g.x_off + g.width - 1 - right)};
}

/// A tool changer's heads, one under each of @p n lanes, grown from @p base into the room they
/// have under a view scale: no taller than the run from @p entry_y down to @p foot leaves over
/// the lanes' least run, each with its gap no wider than the lanes' narrowest pitch and the
/// outer ones, tool tags included, inside the canvas, so none moves off its lane; the lanes'
/// sensor row above the heads' inlets; and at most kParallelHeadGrowMax times the view's head.
/// Never below @p base.
int32_t grown_parallel_scale(const FilamentPathData& data, const BaseGeometry& g, int n,
                             int32_t base, int32_t entry_y, int32_t foot) {
    if (data.view_hub_h <= 0 || n < 1)
        return base;
    const float room =
        (float)(foot - entry_y) - least_run_px(data, kParallelRunCompact, kParallelRunRoomy);
    const int32_t ceiling =
        (int32_t)std::lround((float)data.theme.extruder_scale * kParallelHeadGrowMax);
    if (ceiling <= base || room <= 0.0f)
        return base;
    int32_t scale = head_scale_within_height(ceiling, room);
    const int32_t pitch = narrowest_lane_pitch(g, n);
    const auto misfits = [&](int32_t s) {
        if (head_row_width(data, s) > pitch)
            return true;
        const int32_t nozzle_y = toolhead_standing_on(foot, s);
        const HeadColumns c = head_columns(data, g, nozzle_y, s);
        if (g.slot_x[0] < c.lo || g.slot_x[n - 1] > c.hi)
            return true;
        // The lanes' sensor row stays on the tube, above the head it feeds.
        return row_between(entry_y, nozzle_y, kParallelSensorFraction) >
               path_toolhead_inlet(nozzle_y, s).y;
    };
    while (scale > base && misfits(scale))
        --scale;
    return std::max(scale, base);
}

} // namespace

ParallelRows parallel_rows(const FilamentPathData& data, const BaseGeometry& g) {
    ParallelRows r;
    const int n = LV_MIN(g.slot_count, FilamentPathData::kMaxSlots);
    const int32_t foot = per_lane_heads_bottom(data, g, kParallelGlyphBottomRatio);
    r.entry_y = g.y_off + (int32_t)(g.height * kEntryYRatio);
    // A tool changer's heads take the room their lanes leave them, measured from the lowest
    // the lanes may start: the spools' bottom edge, where they hang from it.
    const int32_t lowest_entry = g.lane_entry_y == INT32_MIN
                                     ? r.entry_y
                                     : std::max(r.entry_y, g.lane_entry_y + tube_cap(data));
    r.tool_scale =
        grown_parallel_scale(data, g, n, per_lane_tool_scale(data, g, n), lowest_entry, foot);
    r.toolhead_y = toolhead_standing_on(foot, r.tool_scale);
    r.sensor_y = row_between(r.entry_y, r.toolhead_y, kParallelSensorFraction);
    // The tubes hang from the spools' bottom edge, the round cap's top on it.
    if (const int32_t edge = box_edge_above(data, g, tube_cap(data), r.sensor_y);
        edge != INT32_MIN) {
        r.entry_y = edge;
        r.sensor_y = row_between(r.entry_y, r.toolhead_y, kParallelSensorFraction);
    }
    // A lane's entry sensor clamps the tube three gauges below its cap, clear
    // of the spool's glow, and keeps two gauges and a band of tube above the
    // toolhead sensor. On a run too short for both it stands on the cap.
    const int32_t gauge = data.theme.tube_gauge;
    r.prep_y =
        LV_MAX(r.entry_y, LV_MIN(r.entry_y + 3 * gauge, r.sensor_y - 2 * gauge - kBandThickness));
    return r;
}

namespace {
/// The space a row of per-lane heads at @p scale keeps between neighbors' columns: a head's
/// width and gap, and no less than its tool tag needs to stand clear of the next. Under a row
/// of lanes that scrolls it is no more than the lanes' own pitch: they stand far enough apart
/// already (calculate_ams_staggered_spool_row()), and a wider row of heads would drift off its
/// lanes along the row.
int32_t head_step(const FilamentPathData& data, const BaseGeometry& g, int32_t scale) {
    const int32_t step = std::max(head_row_width(data, scale), data.theme.tool_tag_step);
    return g.scroll_pitch > 0 ? LV_MIN(step, g.scroll_pitch) : step;
}

/// Places a row of @p k heads, @p x their wanted columns left to right: each moves inside
/// @p c, and where any two then stand closer than @p step the row spreads evenly @p step apart
/// (closer on a canvas too narrow for that), centered where it stood and kept inside @p c.
/// A gap a pixel short of @p step is a flex layout's rounding, not crowding.
void place_head_row(int32_t* x, int k, const HeadColumns& c, int32_t step) {
    bool crowded = false;
    for (int j = 0; j < k; j++) {
        x[j] = std::clamp(x[j], c.lo, c.hi);
        crowded |= j > 0 && x[j] - x[j - 1] < step - 1;
    }
    if (!crowded)
        return;
    const int32_t span = std::min<int32_t>((k - 1) * step, c.hi - c.lo);
    const int32_t each = span / (k - 1);
    const int32_t left = std::clamp((x[0] + x[k - 1]) / 2 - span / 2, c.lo, c.hi - span);
    for (int j = 0; j < k; j++)
        x[j] = left + j * each;
}
} // namespace

int32_t parallel_head_x(const FilamentPathData& data, const BaseGeometry& g,
                        const ParallelRows& rows, int i) {
    const int n = LV_MIN(g.slot_count, FilamentPathData::kMaxSlots);
    if (i < 0 || i >= n)
        return i >= 0 && i < FilamentPathData::kMaxSlots ? g.slot_x[i] : g.center_x;
    int32_t x[FilamentPathData::kMaxSlots];
    std::copy(g.slot_x, g.slot_x + n, x);
    place_head_row(x, n, head_columns(data, g, rows.toolhead_y, rows.tool_scale),
                   head_step(data, g, rows.tool_scale));
    return x[i];
}

/// The lowest a MIXED hub's top stands: a short stub of shared tube over its head.
static int32_t mixed_hub_lowest_top(const BaseGeometry& g, const MixedFrame& f) {
    return toolhead_glyph_bounds(0, f.toolhead_y, f.tool_scale).top - hub_stub_height(g) - f.hub_h;
}

/// The highest a MIXED hub's top stands under its lanes' bus: the lanes leave their sensors on
/// one row, so the bus runs level a drop below it.
static int32_t mixed_hub_bus_top(const FilamentPathData& data, const MixedFrame& f) {
    const pg::MergeLaneIn row{0.0f, (float)f.sensor_y};
    return (int32_t)std::ceil(pg::merge_bus_hub_top(&row, 1, 0.0f, hub_bus_fillet(data)));
}

int32_t per_lane_required_height(const FilamentPathData& data, BaseGeometry g) {
    if (data.view_hub_h <= 0 || g.height <= 0)
        return 0;
    const bool mixed = data.topology == static_cast<int>(PathTopology::MIXED);
    // A run from each lane's outlet down to its head long enough to read as a tube with its
    // sensors on it; a shared hub's run also holds the hub between them; and a pass-through
    // unit's own drawing its room.
    // The least runs in view units: a MIXED lane's holds its hub; a PARALLEL lane's only its
    // sensor. A compact view (few pixels to the unit) spends more of its column on text that
    // does not shrink with it, so its runs shorten toward the compact length.
    const int32_t run_need = (int32_t)std::lround(least_run_px(data, 9.0f, 11.5f));
    bool require_art = true;
    const auto fits = [&](int32_t height) {
        g.height = height;
        if (mixed) {
            const MixedFrame f = compute_mixed_frame(data, g);
            if (require_art && has_through_art(data) && f.through.w <= 0)
                return false;
            // The hub stands low enough for its lanes' bus over it.
            if (!data.hub_on_toolhead && f.hub_count > 0 &&
                mixed_hub_bus_top(data, f) > mixed_hub_lowest_top(g, f))
                return false;
            const int32_t head_top = toolhead_glyph_bounds(0, f.toolhead_y, f.tool_scale).top;
            return head_top - f.entry_y >= run_need;
        }
        // Each lane runs to its head only as far as its sensor's room or its lean out to a head
        // spread from the others needs, no flatter than a hub's lanes.
        const ParallelRows r = parallel_rows(data, g);
        const int32_t head_top = toolhead_glyph_bounds(0, r.toolhead_y, r.tool_scale).top;
        float spread = 0.0f;
        for (int i = 0; i < LV_MIN(g.slot_count, FilamentPathData::kMaxSlots); i++)
            spread =
                std::max(spread, (float)std::abs(parallel_head_x(data, g, r, i) - g.slot_x[i]));
        const float lean = spread > 1.0f ? lane_lean_drop(spread) : 0.0f;
        return (float)(head_top - r.entry_y) >=
               std::max(least_run_px(data, kParallelRunCompact, kParallelRunRoomy), lean);
    };
    const int32_t ceiling = height_search_ceiling(g.height, data);
    const int32_t own = g.height;
    // A pass-through unit too wide for any height here goes undrawn: the path then asks only
    // for its lanes.
    for (int pass = 0; pass < 2; ++pass, require_art = false) {
        for (int32_t h = data.view_hub_h; h <= ceiling; h += 2)
            if (fits(h))
                return h;
    }
    return own;
}

// MIXED layout: the toolhead glyphs stand on a line near the bottom; the lane
// sensors and the hub sit fixed fractions of the way down to the toolheads.
namespace {
/// Whether a MIXED path's lanes leave a pass-through unit drawn at @p through from its own
/// outlets: only under a view scale. (A HUB's lanes leave the outlets at every scale.)
bool mixed_lanes_leave_outlets(const FilamentPathData& data, const RailArtRect& through) {
    return through.w > 0 && data.view_hub_h > 0;
}

/// The column lane @p i of a MIXED path leaves from: its outlet in @p through where
/// mixed_lanes_leave_outlets(), else its slot's column.
int32_t mixed_lane_column(const FilamentPathData& data, const BaseGeometry& g,
                          const RailArtRect& through, int i) {
    return mixed_lanes_leave_outlets(data, through) ? rail_outlet_x(*data.rail_art, through, i)
                                                    : g.slot_x[i];
}

/// compute_mixed_frame() with a pass-through unit's drawing ending @p art_cut higher under a
/// view scale.
MixedFrame mixed_frame_with(const FilamentPathData& data, const BaseGeometry& g, int32_t art_cut) {
    MixedFrame f;
    constexpr float kSensorFraction = 0.36f;
    constexpr float kHubFraction = 0.59f;
    constexpr float kHubHFraction = 0.11f;
    // A pass-through unit's art ends no lower than this share of the run.
    constexpr float kMixedArtBottom = 0.5f;

    f.entry_y = g.y_off + (int32_t)(g.height * kEntryYRatio);
    int heads = 0;
    bool shared = false;
    for (int i = 0; i < LV_MIN(data.slot_count, FilamentPathData::kMaxSlots); i++) {
        if (data.slot_is_hub_routed[i])
            shared = true;
        else
            ++heads;
    }
    f.tool_scale = per_lane_tool_scale(data, g, heads + (shared ? 1 : 0));
    f.toolhead_y =
        toolhead_standing_on(per_lane_heads_bottom(data, g, kMixedGlyphBottomRatio), f.tool_scale);
    const int32_t run = f.toolhead_y - f.entry_y;
    f.sensor_y = row_between(f.entry_y, f.toolhead_y, kSensorFraction);
    f.hub_h = LV_MAX(16, (int32_t)(run * kHubHFraction));
    if (data.hub_on_toolhead) {
        // Combiner on the print head: the box hugs the toolhead over a short
        // stub of shared tube, measured from the nozzle glyph's top so the two
        // never overlap.
        const int32_t nozzle_top = toolhead_glyph_bounds(0, f.toolhead_y, f.tool_scale).top;
        const int32_t stub = hub_stub_height(g);
        f.hub_bottom = nozzle_top - stub;
        f.hub_cy = f.hub_bottom - f.hub_h / 2;
    } else {
        f.hub_cy = row_between(f.entry_y, f.toolhead_y, kHubFraction);
        f.hub_bottom = f.hub_cy + f.hub_h / 2;
    }

    // The tubes hang from the spools' bottom edge, the round cap's top on it; the rows below
    // keep their places.
    if (const int32_t edge = box_edge_above(data, g, tube_cap(data), f.sensor_y); edge != INT32_MIN)
        f.entry_y = edge;

    f.states = compute_slot_render_states(&data);

    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    // A pass-through unit stands between the spools and the lane sensors. The sensors and the
    // hub move down below it, never so far that the hub reaches the shared head.
    if (n > 0) {
        const int32_t fan = art_fan_room(data, g);
        const int32_t stub = hub_stub_height(g);
        const int32_t nozzle_top = toolhead_glyph_bounds(0, f.toolhead_y, f.tool_scale).top;
        const int32_t sensor_to_hub = (f.hub_cy - f.hub_h / 2) - f.sensor_y;
        const int32_t lowest = nozzle_top - stub - f.hub_h - sensor_to_hub - fan;
        // The lanes converge from the whole row of spools onto the unit: twice a rail's room
        // (once under a view scale, whose rows are already tight to the unit).
        const int32_t top = f.entry_y + (data.view_hub_h > 0 ? fan : 2 * fan);
        // Under a view scale the drawing takes the room down to what the sensors, the hub and
        // the shared head need below it; the rows below it then follow it down.
        const int32_t scaled_lowest =
            nozzle_top - stub - f.hub_h - fan - 2 * data.theme.sensor_radius - art_cut;
        const int32_t bottom =
            data.view_hub_h > 0
                ? scaled_lowest
                : LV_MIN(lowest, row_between(f.entry_y, f.toolhead_y, kMixedArtBottom));
        f.through = through_art_rect(data, g, top, bottom, (g.slot_x[0] + g.slot_x[n - 1]) / 2);
        if (f.through.w > 0 && data.view_hub_h > 0 && !data.hub_on_toolhead) {
            f.sensor_y = f.through.y + f.through.h + fan / 2;
            // The hub stands just over its shared head, leaving the lanes from the outlets the
            // whole run above it to lean in.
            const int32_t hub_top =
                LV_MAX(f.sensor_y + fan / 2, nozzle_top - stub - f.hub_h - fan / 2);
            f.hub_cy = hub_top + f.hub_h / 2;
            f.hub_bottom = hub_top + f.hub_h;
        } else if (f.through.w > 0) {
            const int32_t shift = LV_MAX(0, f.through.y + f.through.h + fan - f.sensor_y);
            f.sensor_y += shift;
            f.hub_cy += shift;
            f.hub_bottom += shift;
        }
    }
    int32_t hub_x_sum = 0;
    for (int i = 0; i < n; i++) {
        if (data.slot_is_hub_routed[i]) {
            hub_x_sum += g.slot_x[i];
            f.hub_count++;
            if (f.first_hub_lane < 0)
                f.first_hub_lane = i;
        }
    }
    f.hub_cx = (f.hub_count > 0) ? (hub_x_sum / f.hub_count) : (g.x_off + 150);
    // The heads, each direct lane's and the shared one, stand in a row inside the canvas; where
    // any two stand closer than a head is wide they spread evenly a head's width apart, centered
    // where they were.
    {
        struct Head {
            int32_t x;
            int lane; // -1: the shared head
        };
        Head heads[FilamentPathData::kMaxSlots + 1];
        int k = 0;
        const bool from_outlets = mixed_lanes_leave_outlets(data, f.through);
        for (int i = 0; i < n; i++) {
            f.head_x[i] = mixed_lane_column(data, g, f.through, i);
            if (!data.slot_is_hub_routed[i])
                heads[k++] = {f.head_x[i], i};
        }
        if (f.hub_count > 0) {
            // The shared head stands in the row where its lanes leave the unit, so the heads
            // keep the lanes' order and no tube crosses another.
            int32_t sum = 0;
            for (int i = 0; i < n; i++)
                sum += data.slot_is_hub_routed[i] ? f.head_x[i] : 0;
            f.hub_cx = from_outlets ? sum / f.hub_count : f.hub_cx;
            heads[k++] = {f.hub_cx, -1};
        }
        std::sort(heads, heads + k, [](const Head& l, const Head& r) { return l.x < r.x; });
        int32_t x[FilamentPathData::kMaxSlots + 1];
        for (int j = 0; j < k; j++)
            x[j] = heads[j].x;
        place_head_row(x, k, head_columns(data, g, f.toolhead_y, f.tool_scale),
                       head_step(data, g, f.tool_scale));
        for (int j = 0; j < k; j++) {
            if (heads[j].lane >= 0)
                f.head_x[heads[j].lane] = x[j];
            else
                f.hub_cx = x[j];
        }
    }
    f.shared_head_x = f.hub_cx;
    // ~60% of the full hub topology width, enough for the hub lanes
    f.hub_w = LV_MAX(40, data.theme.hub_width * 3 / 5);
    // Under a view scale the hub's lanes merge into it over a bus as the hub layout's do
    // (per_lane_required_height asks the height for it). Leaving a pass-through unit's outlets
    // they meet halfway over to the shared head, clear of the direct lanes' outlets either side,
    // and the trunk leans on down to the head; otherwise the hub drops toward its head, no
    // higher than its bus allows.
    if (data.view_hub_h > 0 && !data.hub_on_toolhead && f.hub_count > 0) {
        const bool from_outlets = f.through.w > 0;
        if (from_outlets) {
            int32_t sum = 0, lo = INT32_MIN, hi = INT32_MAX;
            for (int i = 0; i < n; i++)
                sum += data.slot_is_hub_routed[i] ? f.head_x[i] : 0;
            const int32_t meet = sum / f.hub_count;
            const int32_t clear = 2 * data.theme.sensor_radius;
            for (int i = 0; i < n; i++) {
                if (data.slot_is_hub_routed[i])
                    continue;
                const int32_t out = rail_outlet_x(*data.rail_art, f.through, i);
                if (out < meet)
                    lo = std::max(lo, out + clear + f.hub_w / 2);
                else
                    hi = std::min(hi, out - clear - f.hub_w / 2);
            }
            // Halfway over to the shared head, so the lanes in and the trunk out share the lean.
            const int32_t mid = (meet + f.shared_head_x) / 2;
            f.hub_cx = lo <= hi ? std::clamp(mid, lo, hi) : mid;
        }
        const int32_t bus_top = std::min(mixed_hub_bus_top(data, f), mixed_hub_lowest_top(g, f));
        const int32_t hub_top = from_outlets ? bus_top : std::max(f.hub_cy - f.hub_h / 2, bus_top);
        f.hub_cy = hub_top + f.hub_h / 2;
        f.hub_bottom = hub_top + f.hub_h;
    } else if (!data.hub_on_toolhead && f.hub_count > 0) {
        // Without a view scale the hub keeps its place, lowered under its lanes' bus where it
        // stands higher, never past the short stub over its head.
        const int32_t hub_top =
            std::max(f.hub_cy - f.hub_h / 2,
                     std::min(mixed_hub_bus_top(data, f), mixed_hub_lowest_top(g, f)));
        f.hub_cy = hub_top + f.hub_h / 2;
        f.hub_bottom = hub_top + f.hub_h;
    }

    for (int i = 0; i < FilamentPathData::kMaxSlots; i++)
        f.slot_to_bus[i] = -1;
    const int32_t hub_top = f.hub_cy - f.hub_h / 2;
    pg::MergeLaneIn bus_in[FilamentPathData::kMaxSlots];
    int bus_n = 0;
    for (int i = 0; i < n; i++) {
        if (!data.slot_is_hub_routed[i])
            continue;
        const float col = (float)mixed_lane_column(data, g, f.through, i);
        bus_in[bus_n] = {col, (float)f.sensor_y};
        f.slot_to_bus[i] = bus_n++;
    }
    pg::build_merge_bus(bus_in, bus_n, (float)f.hub_cx, (float)hub_top, hub_bus_fillet(data),
                        f.hub_bus);
    return f;
}
} // namespace

MixedFrame compute_mixed_frame(const FilamentPathData& data, const BaseGeometry& g) {
    MixedFrame f = mixed_frame_with(data, g, 0);
    // Under a view scale a pass-through unit's drawing gives up the height its lanes need to
    // reach the hub on steep enough diagonals, as far as it still draws; its outlets move as it
    // shrinks, so the need is measured again.
    int32_t cut = 0;
    for (int pass = 0; pass < 3; ++pass) {
        if (f.through.w <= 0 || data.view_hub_h <= 0 || data.hub_on_toolhead || f.hub_count <= 0)
            break;
        const int32_t over = mixed_hub_bus_top(data, f) - mixed_hub_lowest_top(g, f);
        if (over <= 0)
            break;
        cut += over;
        const MixedFrame shorter = mixed_frame_with(data, g, cut);
        if (shorter.through.w <= 0)
            break; // the drawing stays; the canvas asks for more height instead
        f = shorter;
    }
    return f;
}

// Routes, styles, bands

bool hub_is_bare(const FilamentPathData& data) {
    return data.topology == static_cast<int>(PathTopology::HUB) && !data.hub_on_toolhead &&
           data.slot_count == 1;
}

bool operator==(const SpanStyle& a, const SpanStyle& b) {
    return a.wall == b.wall && lv_color_eq(a.bore, b.bore) && a.filled == b.filled &&
           a.painted == b.painted;
}

bool route_append(Route& r, const pg::FilamentPath& piece, SpanStyle s) {
    for (int i = 0; i < piece.count; i++) {
        if (r.path.count == pg::FilamentPath::kMaxSegs) {
            r.dropped += piece.count - i;
            return false;
        }
        r.style[r.path.count] = s;
        r.path.segs[r.path.count++] = piece.segs[i];
    }
    return true;
}

int coalesce(const Route& r, Stroke* out, int max_out) {
    int n = 0;
    for (int i = 0; i < r.path.count;) {
        if (!r.style[i].painted) {
            i++;
            continue;
        }
        int j = i + 1;
        while (j < r.path.count && r.style[j] == r.style[i])
            j++;
        if (n < max_out)
            out[n++] = {i, j, r.style[i]};
        i = j;
    }
    return n;
}

pg::FilamentPath filled_prefix(const Route& r) {
    pg::FilamentPath p;
    int last = -1;
    for (int i = 0; i < r.path.count; i++)
        if (r.style[i].filled)
            last = i;
    for (int i = 0; i <= last; i++)
        p.segs[p.count++] = r.path.segs[i];
    return p;
}

SpanStyle span_style(PathSegment span, PathSegment until, PathSegment reached, bool on_active_route,
                     PathSegment error_seg, lv_color_t filament, lv_color_t bg) {
    const bool error = span == error_seg;
    if (!is_segment_active(until, reached))
        return {error ? TubeWall::Error : TubeWall::Plain, bg, false, true};
    const TubeWall wall =
        error ? TubeWall::Error : (on_active_route ? TubeWall::Active : TubeWall::Plain);
    return {wall, filament, true, true};
}

BandState band_state(PathSegment sensor, PathSegment reached, bool on_active_route,
                     PathSegment error_seg) {
    if (sensor == error_seg)
        return BandState::Error;
    if (!is_segment_active(sensor, reached))
        return BandState::Empty;
    return on_active_route ? BandState::Active : BandState::Loaded;
}

#if HELIX_HAS_PATH_SENSORS
BandState marked_band_state(BandState base, PathSegment sensor, uint8_t disabled,
                            PathSegment conflict, PathSegment homing) {
    if (base == BandState::Error || sensor == PathSegment::NONE)
        return base;
    if (sensor == conflict)
        return BandState::Conflict;
    if (sensor == homing)
        return BandState::Homing;
    if (disabled & (1u << static_cast<unsigned>(sensor)))
        return BandState::Disabled;
    return base;
}
#endif

void band_segment(const SensorBand& band, int32_t gauge, pg::PathPoint& p0, pg::PathPoint& p1) {
    const float h = (gauge + (band.tube_wide() ? 0 : kBandExtra)) / 2.0f - kBandThickness / 2.0f;
    const float nx = -band.tangent.y;
    const float ny = band.tangent.x;
    p0 = {band.at.x - nx * h, band.at.y - ny * h};
    p1 = {band.at.x + nx * h, band.at.y + ny * h};
}

namespace {
/// How much of the idle wall an empty sensor on a box keeps over the background.
constexpr lv_opa_t kBoxSensorInsetMix = LV_OPA_30;
/// How much of the idle wall a disabled sensor keeps over the background.
constexpr lv_opa_t kDisabledBandMix = LV_OPA_40;
} // namespace

lv_color_t band_color(const SensorBand& b, const TubePalette& pal) {
    switch (b.state) {
    case BandState::Active:
        return pal.accent;
    case BandState::Error:
        return pal.error;
    case BandState::Loaded:
    case BandState::Sync:
        return b.fill;
    case BandState::Conflict:
        return pal.warning;
    case BandState::Homing:
        return pal.homing;
    case BandState::Disabled:
        // Switched off: fainter than an empty sensor, most of the way to the background.
        return lv_color_mix(pal.idle_wall, pal.bg, kDisabledBandMix);
    case BandState::Empty:
        break;
    }
    // The hub's own sensor stands on the box, whose border is the idle grey too: empty, it is a
    // dark inset there, most of the way to the background.
    if (b.thickness > 0)
        return lv_color_mix(pal.idle_wall, pal.bg, kBoxSensorInsetMix);
    return pal.idle_wall;
}

void snap_skewed_line(pg::PathPoint& p0, pg::PathPoint& p1) {
    const float dx = p1.x - p0.x;
    const float dy = p1.y - p0.y;
    if (std::fabs(dx) < 1e-3f || std::fabs(dy) < 1e-3f)
        return;
    const bool flat = std::fabs(dx) >= std::fabs(dy);
    const float major = flat ? dx : dy;
    const float k = (flat ? dy : dx) / major;
    // The whole-pixel length near the line's whose whole-pixel rise comes closest to its slope,
    // the nearer length breaking a tie.
    const float len = std::fabs(major);
    int best = 1;
    float best_err = INFINITY;
    for (int run = LV_MAX(1, (int)std::floor(len) - 1); run <= (int)std::ceil(len) + 1; ++run) {
        const float err = std::fabs(std::round(k * (float)run) / (float)run - k) +
                          1e-4f * std::fabs((float)run - len);
        if (err < best_err) {
            best_err = err;
            best = run;
        }
    }
    const float run = major < 0.0f ? -(float)best : (float)best;
    const float rise = std::round(k * run);
    const float sx = flat ? run : rise;
    const float sy = flat ? rise : run;
    const float cx = (p0.x + p1.x) / 2.0f;
    const float cy = (p0.y + p1.y) / 2.0f;
    p0 = {std::round(cx - sx / 2.0f), std::round(cy - sy / 2.0f)};
    p1 = {p0.x + sx, p0.y + sy};
}

void draw_sensor_band(lv_layer_t* layer, const SensorBand& band, int32_t gauge, lv_color_t color) {
    pg::PathPoint p0, p1;
    band_segment(band, gauge, p0, p1);
    snap_skewed_line(p0, p1);
    if (band.dot) {
        // A sensor drawn round, small enough to leave the art round it: a faint light halo keeps
        // it legible on a head of its own color.
        const int32_t r = LV_MAX(3, gauge / 2 + 1);
        const int32_t x = (int32_t)std::lround(band.at.x), y = (int32_t)std::lround(band.at.y);
        lv_draw_fill_dsc_t fill;
        lv_draw_fill_dsc_init(&fill);
        fill.radius = LV_RADIUS_CIRCLE;
        fill.color = lv_color_white();
        fill.opa = LV_OPA_30;
        const lv_area_t ring = {x - r - 1, y - r - 1, x + r + 1, y + r + 1};
        lv_draw_fill(layer, &fill, &ring);
        fill.color = color;
        fill.opa = LV_OPA_COVER;
        const lv_area_t dot = {x - r, y - r, x + r, y + r};
        lv_draw_fill(layer, &fill, &dot);
        return;
    }
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = color;
    dsc.width = band.thickness > 0 ? band.thickness : kBandThickness;
    dsc.opa = LV_OPA_COVER;
    dsc.p1.x = p0.x;
    dsc.p1.y = p0.y;
    dsc.p2.x = p1.x;
    dsc.p2.y = p1.y;
    dsc.round_start = true;
    dsc.round_end = true;
    lv_draw_line(layer, &dsc);
}

void append_line(Route& r, float x0, float y0, float x1, float y1, SpanStyle s) {
    pg::FilamentPath piece;
    piece.add_line(x0, y0, x1, y1);
    route_append(r, piece, s);
}

void append_bypass_feed(Route& r, float spool_x, float merge_y, float merge_x, SpanStyle s) {
    const float drop = (float)helix::ui::bypass_spool_bottom_above_merge();
    const pg::PathPoint pts[3] = {
        {spool_x, merge_y - drop}, {spool_x, merge_y}, {merge_x, merge_y}};
    pg::FilamentPath piece;
    pg::route_polyline_filleted(piece, pts, 3, drop);
    route_append(r, piece, s);
}

void add_band(PathPlan& plan, BandKind kind, pg::PathPoint at, pg::PathPoint tangent,
              BandState state, lv_color_t fill, bool on_box_edge) {
    const bool full = (kind == BandKind::Lane)
                          ? plan.band_count - plan.trunk_band_count >= kMaxBands - kTrunkBands
                          : plan.band_count >= kMaxBands;
    if (full) {
        plan.dropped++;
        return;
    }
    plan.trunk_band_count += kind == BandKind::Trunk;
    SensorBand& band = plan.bands[plan.band_count++];
    band = {at, tangent, state, fill, on_box_edge};
    band.kind = kind;
}

// A band where the route currently ends, across its last segment.
void add_band_at_end(PathPlan& plan, BandKind kind, const Route& r, BandState state,
                     lv_color_t fill, bool on_box_edge) {
    if (r.path.count == 0)
        return;
    pg::PathPoint tangent;
    const pg::PathPoint at = pg::path_point_at(r.path, pg::path_length(r.path), &tangent);
    add_band(plan, kind, at, tangent, state, fill, on_box_edge);
}

Route& new_route(PathPlan& plan) {
    Route& r = plan.routes[plan.route_count++];
    r.path.clear();
    r.dropped = 0;
    r.cut_count = 0;
    r.ink = nullptr;
    return r;
}

const FilamentInk* lane_ink(const FilamentPathData& data, int slot) {
    if (slot < 0 || slot >= FilamentPathData::kMaxSlots || !data.slot_ink[slot].multi())
        return nullptr;
    return &data.slot_ink[slot];
}

void attach_lane_inks(PathPlan& plan, const FilamentPathData& data) {
    const int lanes = std::min({plan.route_count, data.slot_count, FilamentPathData::kMaxSlots});
    for (int i = 0; i < lanes; i++)
        plan.routes[i].ink = lane_ink(data, i);
}

void cut_tube_end(Route& r, bool at_start, pg::PathPoint at, float slope, bool keep_below) {
    if (slope == 0.0f || r.path.count == 0 || r.cut_count >= 2)
        return;
    r.cuts[r.cut_count++] = {at_start ? 0 : r.path.count - 1, at_start, at, slope, keep_below};
}

SpanStyle unpainted(SpanStyle s) {
    s.painted = false;
    return s;
}

float tip_progress(uint32_t elapsed_ms, uint32_t expected_ms, int measured_pct) {
    if (measured_pct >= 0)
        return std::clamp((float)measured_pct / 100.0f, 0.0f, kTipMaxFraction);
    const float tau = (float)std::max<uint32_t>(expected_ms, 1) / std::log(10.0f);
    return kTipMaxFraction * (1.0f - std::exp(-(float)elapsed_ms / tau));
}

std::optional<OperationTip> operation_tip(const FilamentPathData& data, uint32_t elapsed_ms) {
    const PathCache& pc = data.path_cache;
    const AnimDirection op = data.anim.operation;
    if (op == AnimDirection::NONE || !pc.tip_valid || !data.anim.flow_active)
        return std::nullopt;
    // Both ways the filament stands between the furthest sensor still reading (fill_end) and
    // the next one along: a load heads for it, an unload has just left it and retreats.
    OperationTip t;
    t.load = op == AnimDirection::LOADING;
    t.lo = pc.tip_fill_end;
    t.hi = pc.tip_next;
    if (t.hi - t.lo < 2.0f)
        return std::nullopt;
    const uint32_t expected = pc.tip_next_is_head && data.bowden_move_ms > 0
                                  ? (uint32_t)data.bowden_move_ms
                                  : kTipRunGenericMs;
    // A backend's bowden position is how far the bowden is filled from the hub, either way.
    int measured = -1;
    if (data.bowden_fill >= 0 && pc.tip_next_is_head)
        measured = t.load ? data.bowden_fill : 100 - data.bowden_fill;
    const float p = tip_progress(elapsed_ms, expected, measured);
    t.tip = t.load ? t.lo + p * (t.hi - t.lo) : t.hi - p * (t.hi - t.lo);
    return t;
}

TipRun tip_run(const Route& r, const PathPlan& plan, float head_y) {
    TipRun run;
    if (r.path.count == 0)
        return run;
    run.path = r.path;
    const float total = pg::path_length(r.path);
    run.fill_end = pg::path_length(filled_prefix(r));
    run.prev = 0.0f;
    run.next = total;
    // A band sits on this route where the route passes within a couple of pixels of it.
    constexpr float kOnRoute = 3.0f;
    for (int i = 0; i < plan.band_count; i++) {
        const SensorBand& b = plan.bands[i];
        if (b.merge)
            continue;
        float dist = 0.0f;
        const float at = pg::path_project(r.path, b.at, &dist);
        if (dist >= kOnRoute)
            continue;
        // A sensor at the route's very end (the head's inlet dot) still bounds the run.
        if (at > run.fill_end + 1.0f && at <= run.next) {
            run.next = at;
            // The toolhead sensor: a band on the toolhead row, or the head's inlet dot.
            run.next_is_head = b.dot || std::fabs(b.at.y - head_y) < 2.5f;
        } else if (at < run.fill_end - 1.0f && at > run.prev) {
            run.prev = at;
        }
    }
    run.valid = true;
    return run;
}

BandState merge_band(const Lane& lane) {
    // No sensor stands at the merge: the path sensors' marks are not its to show.
    const BandState state = band_state(PathSegment::OUTPUT, lane.reached, lane.on, lane.error);
    if (state == BandState::Error || is_segment_active(PathSegment::TOOLHEAD, lane.reached))
        return state;
    return BandState::Empty;
}

namespace {

// The hub's output sensor, on the hub box's bottom edge: inside a HUB's box, so the trunk below
// keeps no room for it; across a selector's outlet. With the buffer box given way, that outlet
// carries its sync sensor instead, banded in the buffer's colour while there is a reading to judge.

void add_hub_output_band(PathPlan& plan, const Lane& lane, const LinearHubFrame& f,
                         const FilamentPathData& data) {
    const bool sync = f.sync_on_output;
    if (!sync && (data.hub_on_toolhead || !data.has_hub_sensor))
        return;
    BandState state = lane.band(PathSegment::OUTPUT);
    // With no lane on the trunk, an error at the hub is its sensor reading a strand no lane owns,
    // and so is a hub that reads the strand faulted at the toolhead.
    if (!lane.on && (lane.error == PathSegment::HUB ||
                     (toolhead_strand_fault(data) && data.hub_sensor_triggered)))
        state = BandState::Error;
    lv_color_t fill = lane.color;
    if (sync && state != BandState::Error && data.buffer_fault_state >= 0) {
        state = BandState::Sync;
        fill = buffer_box_colors(data, false, fill).border;
    }
    const bool in_box = data.topology == static_cast<int>(PathTopology::HUB);
    // In the box: its bottom row is the box's last (f.output_y), the band's thickness above it.
    const float y =
        in_box ? (float)f.output_y - (kHubSensorThickness - 1) / 2.0f : (float)f.output_y;
    // A hub drawn sloped carries it along its bottom edge, tilted with it; the outlet stands at
    // the face's center column, where that edge is at the level box's bottom row.
    pg::PathPoint tangent{0, 1};
    if (in_box && f.hub_face && f.hub_face->reach() > 0)
        tangent = f.hub_face->across();
    const int before = plan.band_count;
    add_band(plan, BandKind::Trunk, {(float)f.output_x, y}, tangent, state, fill,
             /*on_box_edge=*/true);
    if (in_box && plan.band_count > before)
        plan.bands[plan.band_count - 1].thickness = kHubSensorThickness;
}

// Hub bottom → inlet, appended to the route that owns the trunk. Ends at the
// merge when an active bypass (@p bypass_owner) owns everything below it.
void append_trunk(PathPlan& plan, Route& r, const Lane& owner, const LinearHubFrame& f,
                  const FilamentPathData& data, bool bypass_on_trunk, const Lane* bypass_owner) {
    // A strand faulted at the toolhead shows as filament in the error color filling the tube's
    // last short run into the head, in place of the toolhead sensor's mark, and nothing above.
    const bool head_strand = !owner.on && toolhead_strand_fault(data);
    Lane lane = owner;
    if (head_strand)
        lane.error = PathSegment::NONE;
    const BandState head_band = lane.band(PathSegment::TOOLHEAD);
    const float cx = (float)f.center_x;
    const float hub_bot = (float)f.output_y;
    add_hub_output_band(plan, lane, f, data);

    const float output_end = (float)(bypass_on_trunk ? f.bypass_merge_y : f.toolhead_y);
    // LINEAR: the exit jogs from under the active slot to the center above the buffer.
    const float jog_end = f.has_buffer ? (float)f.buf_fil_top : output_end;
    pg::FilamentPath piece;
    pg::route_orthogonal(piece, (float)f.output_x, hub_bot, cx, jog_end, kFilletRadius);
    if (jog_end < output_end)
        piece.add_line(cx, jog_end, cx, output_end);
    // The bowden ends at the toolhead sensor: a hub sensor alone puts no filament in it, and a
    // measured bowden position moves the operation's tip (tip_run()), never the fill.
    route_append(r, piece, lane.style(PathSegment::OUTPUT, PathSegment::TOOLHEAD));

    if (bypass_on_trunk) {
        if (bypass_owner) {
            add_band_at_end(plan, BandKind::Trunk, r, bypass_owner->band(PathSegment::OUTPUT),
                            bypass_owner->color);
            return;
        }
        {
            const int before = plan.band_count;
            add_band_at_end(plan, BandKind::Trunk, r, merge_band(lane), lane.color);
            if (plan.band_count > before)
                plan.bands[plan.band_count - 1].merge = true;
        }
        append_line(r, cx, output_end, cx, (float)f.toolhead_y, lane.style(PathSegment::TOOLHEAD));
    }
    if (head_strand) {
        const float start = LV_MAX((float)f.toolhead_y, (float)f.inlet_y - head_fault_run(data));
        if (start > (float)f.toolhead_y)
            append_line(r, cx, (float)f.toolhead_y, cx, start, lane.style(PathSegment::NOZZLE));
        append_line(r, cx, start, cx, (float)f.inlet_y,
                    SpanStyle{TubeWall::Plain, f.error_color, true, true});
        return;
    }
    // Under a view scale the toolhead sensor is part of the head: its mark stands at the head's
    // filament inlet, plain unless it reports a fault.
    const bool on_head = data.view_hub_h > 0;
    if (data.has_toolhead_sensor && !on_head)
        add_band_at_end(plan, BandKind::Trunk, r, head_band, lane.color);
    append_line(r, cx, (float)f.toolhead_y, cx, (float)f.inlet_y, lane.style(PathSegment::NOZZLE));
    if (data.has_toolhead_sensor && on_head) {
        const int before = plan.band_count;
        add_band_at_end(plan, BandKind::Trunk, r, head_band, lane.color);
        if (plan.band_count > before)
            plan.bands[plan.band_count - 1].dot = true;
    }
}

// The load sensor sits midway down the lane's straight run below the prep row.
float load_band_y(const LinearHubFrame& f, float run_end) {
    return ((float)f.prep_y + run_end) / 2;
}

} // namespace

// Plan

void reset_plan(PathPlan& out) {
    out.route_count = 0;
    out.band_count = 0;
    out.trunk_band_count = 0;
    out.dropped = 0;
    out.active_route = -1;
    out.top_route = -1;
    out.trunk_route = -1;
    out.bypass_route = -1;
    out.buffer_has_filament = false;
}

void total_dropped(PathPlan& out) {
    for (int i = 0; i < out.route_count; i++)
        out.dropped += out.routes[i].dropped;
}

PathSegment lane_error(const SlotRenderState& s, bool on_active_route, PathSegment system_error) {
    if (on_active_route)
        return system_error;
    if (!s.has_error)
        return PathSegment::NONE;
    return s.has_filament ? s.segment : PathSegment::SPOOL;
}

namespace {

// A lane's own state: how far its filament reached, mounted or not.
Lane lane_of(const SlotRenderState& s, PathSegment error, lv_color_t bg) {
    return with_sensor_marks({s.has_filament ? s.segment : PathSegment::NONE, s.is_mounted,
                              lane_error(s, s.is_mounted, error), s.color, bg},
                             s);
}

// Spool entry down to the lane's sensor, with its band where the unit has
// one. The sensor reads filament once it has reached the toolhead segment.
Route& start_lane(PathPlan& out, const Lane& lane, float x, int32_t entry_y, int32_t sensor_y,
                  bool has_sensor = true) {
    Route& r = new_route(out);
    append_line(r, x, (float)entry_y, x, (float)sensor_y,
                lane.style(PathSegment::SPOOL, PathSegment::TOOLHEAD));
    if (has_sensor)
        add_band_at_end(out, BandKind::Lane, r, lane.band(PathSegment::TOOLHEAD), lane.color);
    return r;
}

// The fillet of an S-bend between two columns @p dx apart: as round as half the offset allows.
float bend_radius(float dx) {
    return std::clamp(std::fabs(dx) / 2.0f, 0.5f, 18.0f);
}

// From (@p x, @p from_y) the lane bends in above head-on art to its gate's inlet. Returns the
// inlet; the lane goes on behind the art's face from there.
pg::PathPoint route_to_inlet(Route& r, const FilamentPathData& data, const RailArtRect& art,
                             int lane, float x, float from_y, SpanStyle s) {
    const float in_x = (float)rail_gate_x(*data.rail_art, art, lane);
    const float in_y = (float)rail_inlet_y(*data.rail_art, art);
    const float top = (float)art.y;
    const pg::PathPoint pts[4] = {
        {x, from_y}, {x, from_y + (top - from_y) / 3}, {in_x, top}, {in_x, in_y}};
    pg::FilamentPath bend;
    pg::route_polyline_filleted(bend, pts, 4, bend_radius(x - in_x));
    route_append(r, bend, s);
    return pts[3];
}

// Into a pass-through unit's art and hidden behind its face to the lane's own outlet. Returns
// the outlet.
pg::PathPoint route_into_art(Route& r, const FilamentPathData& data, const RailArtRect& art,
                             int lane, float x, float from_y, SpanStyle s) {
    const pg::PathPoint in = route_to_inlet(r, data, art, lane, x, from_y, s);
    const pg::PathPoint outlet{(float)rail_outlet_x(*data.rail_art, art, lane),
                               (float)rail_outlet_y(*data.rail_art, art)};
    append_line(r, in.x, in.y, outlet.x, outlet.y, unpainted(s));
    return outlet;
}

// Spool entry, through a pass-through unit's art, back out to the lane's own column at its
// sensor, with the sensor's band.
Route& start_lane_through_art(PathPlan& out, const Lane& lane, const FilamentPathData& data,
                              const RailArtRect& art, int i, float x, int32_t entry_y,
                              int32_t sensor_y) {
    Route& r = new_route(out);
    const SpanStyle s = lane.style(PathSegment::SPOOL, PathSegment::TOOLHEAD);
    const pg::PathPoint at = route_into_art(r, data, art, i, x, (float)entry_y, s);
    const float run = ((float)sensor_y - at.y) / 3;
    const pg::PathPoint pts[4] = {
        at, {at.x, at.y + run}, {x, at.y + 2 * run}, {x, (float)sensor_y}};
    pg::FilamentPath back;
    pg::route_polyline_filleted(back, pts, 4, bend_radius(x - at.x));
    route_append(r, back, s);
    add_band_at_end(out, BandKind::Lane, r, lane.band(PathSegment::TOOLHEAD), lane.color);
    return r;
}

} // namespace

void plan_parallel(const FilamentPathData& data, const BaseGeometry& g, PathPlan& out) {
    reset_plan(out);
    const ParallelRows rows = parallel_rows(data, g);
    const int32_t entry_y = rows.entry_y;
    const int32_t sensor_y = rows.sensor_y;
    const float nozzle_top = (float)path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).y;
    const PathSegment error = static_cast<PathSegment>(data.error_segment);
    const SlotRenderStates states = compute_slot_render_states(&data);

    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    // Under a view scale the tube router lays the lanes out to their heads as one ribbon; where
    // it finds no room each lane takes its own down-diagonal-down.
    pg::MergeLaneOut routed[FilamentPathData::kMaxSlots];
    bool use_router = false;
    if (data.view_hub_h > 0 && n > 0) {
        pg::PathPoint src[FilamentPathData::kMaxSlots];
        for (int i = 0; i < n; i++) {
            const bool prep_row = !data.art_sensors && data.slot_has_prep_sensor[i];
            src[i] = {(float)g.slot_x[i], (float)(prep_row ? rows.prep_y : entry_y)};
            routed[i].pts[3] = {(float)parallel_head_x(data, g, rows, i), (float)sensor_y};
        }
        use_router = route_lanes(src, routed, n, lane_clearance(data));
    }
    for (int i = 0; i < n; i++) {
        const Lane lane = lane_of(states[i], error, data.theme.color_bg);
        const float x = (float)g.slot_x[i];
        const float hx = (float)parallel_head_x(data, g, rows, i);
        Route* r = &new_route(out);
        float top = (float)entry_y;
        if (data.art_sensors) {
            // Leaving a drawn unit, the tube starts where the unit's slanted edge crosses its
            // column, and the lane's one sensor mark lies along that edge, as on a hub's lanes.
            const float start = (float)(entry_y - std::max<int32_t>(0, data.lane_entry_rise[i]));
            const float k = unit_edge_slope(data, g);
            append_line(*r, x, start, x, top, lane.style(PathSegment::SPOOL, kParallelRunUntil));
            cut_tube_end(*r, true, {x, start}, k, true);
            const bool load =
                lane_load_mark(data, i, /*tube_shows_run=*/false) == LaneLoadMark::OnArtEdge;
            if (load || (data.slot_has_prep_sensor[i] && !data.art_draws_prep)) {
                const float norm = std::sqrt(1.0f + k * k);
                const BandState state = data.lane_load_fault[i] ? BandState::Error
                                        : load                  ? lane.band(PathSegment::LANE)
                                                                : lane.band(PathSegment::PREP);
                add_band(out, BandKind::Lane, {x, start}, {-k / norm, 1.0f / norm}, state,
                         lane.color, false);
            }
        } else {
            // A staggered back row's lane leaves its spool above the front row's and runs
            // straight down between two front spools to their row.
            if (const int32_t rise = std::max<int32_t>(0, data.lane_entry_rise[i]); rise > 0)
                append_line(*r, x, (float)(entry_y - rise), x, top,
                            lane.style(PathSegment::SPOOL, data.slot_has_prep_sensor[i]
                                                               ? PathSegment::PREP
                                                               : kParallelRunUntil));
        }
        if (!data.art_sensors && data.slot_has_prep_sensor[i]) {
            // Filament the entry sensor alone sees fills the tube to its band.
            append_line(*r, x, (float)entry_y, x, (float)rows.prep_y,
                        lane.style(PathSegment::SPOOL, PathSegment::PREP));
            add_band_at_end(out, BandKind::Lane, *r, lane.band(PathSegment::PREP), lane.color);
            top = (float)rows.prep_y;
        }
        const SpanStyle run_style =
            lane.style(data.slot_has_prep_sensor[i] && !data.art_sensors ? PathSegment::LANE
                                                                         : PathSegment::SPOOL,
                       kParallelRunUntil);
        if (std::fabs(hx - x) < 0.5f) {
            append_line(*r, x, top, x, (float)sensor_y, run_style);
        } else if (use_router) {
            pg::FilamentPath bend;
            pg::route_polyline_filleted(bend, routed[i].pts, 4, kScaledFillet);
            route_append(*r, bend, run_style);
        } else {
            // Out to its own head, spread wider than the lanes: down, one diagonal, down, all
            // above the heads.
            const float run = (float)sensor_y - top;
            const pg::PathPoint pts[4] = {
                {x, top}, {x, top + run * 0.15f}, {hx, top + run * 0.85f}, {hx, (float)sensor_y}};
            pg::FilamentPath bend;
            pg::route_polyline_filleted(bend, pts, 4, bend_radius(hx - x));
            route_append(*r, bend, run_style);
        }
        append_line(*r, hx, (float)sensor_y, hx, nozzle_top, lane.style(PathSegment::NOZZLE));
        // Each head's own sensor is the round dot at its filament inlet, as on a hub's head:
        // the lane's color while it sees filament, red on a fault.
        if (data.has_toolhead_sensor) {
            const int before = out.band_count;
            add_band_at_end(out, BandKind::Lane, *r, lane.band(PathSegment::TOOLHEAD), lane.color);
            if (out.band_count > before)
                out.bands[out.band_count - 1].dot = true;
        }
        if (lane.on)
            out.active_route = i;
    }
    total_dropped(out);
    attach_lane_inks(out, data);
}

void plan_mixed(const MixedFrame& f, const FilamentPathData& data, const BaseGeometry& g,
                PathPlan& out) {
    reset_plan(out);
    const lv_color_t bg = data.theme.color_bg;
    const float nozzle_top = (float)path_toolhead_inlet(f.toolhead_y, f.tool_scale).y;
    const PathSegment error = static_cast<PathSegment>(data.error_segment);

    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    // Under a view scale the tube router lays the direct lanes out to their heads as one
    // ribbon; where it finds no room each takes its own down-diagonal-down.
    pg::MergeLaneOut routed[FilamentPathData::kMaxSlots];
    int route_of[FilamentPathData::kMaxSlots];
    bool use_router = false;
    if (data.view_hub_h > 0) {
        pg::PathPoint src[FilamentPathData::kMaxSlots];
        int m = 0;
        for (int i = 0; i < n; i++) {
            route_of[i] = -1;
            if (f.slot_to_bus[i] >= 0)
                continue;
            const float x = (float)mixed_lane_column(data, g, f.through, i);
            src[m] = {x, (float)f.sensor_y};
            routed[m].pts[3] = {(float)f.head_x[i], nozzle_top};
            route_of[i] = m++;
        }
        use_router = m > 0 && route_lanes(src, routed, m, lane_clearance(data));
    }
    for (int i = 0; i < n; i++) {
        const Lane lane = lane_of(f.states[i], error, bg);
        float x = (float)g.slot_x[i];
        Route* rp;
        if (mixed_lanes_leave_outlets(data, f.through)) {
            // Under a view scale the tube leaves the unit's drawing straight down from its own
            // outlet, with no jog back to its lane's column.
            rp = &new_route(out);
            const SpanStyle to_sensor = lane.style(PathSegment::SPOOL, PathSegment::TOOLHEAD);
            const pg::PathPoint at =
                route_into_art(*rp, data, f.through, i, x, (float)f.entry_y, to_sensor);
            x = at.x;
            append_line(*rp, x, at.y, x, (float)f.sensor_y, to_sensor);
            add_band_at_end(out, BandKind::Lane, *rp, lane.band(PathSegment::TOOLHEAD), lane.color);
        } else {
            rp = f.through.w > 0 ? &start_lane_through_art(out, lane, data, f.through, i, x,
                                                           f.entry_y, f.sensor_y)
                                 : &start_lane(out, lane, x, f.entry_y, f.sensor_y);
        }
        Route& r = *rp;
        const int bi = f.slot_to_bus[i];
        if (bi >= 0) {
            pg::FilamentPath bus;
            pg::route_polyline_filleted(bus, f.hub_bus[bi].pts, 4, hub_bus_fillet(data));
            // No sensor at the merge: the bus fills once the lane reached the shared nozzle.
            route_append(r, bus, lane.style(PathSegment::SPOOL, PathSegment::NOZZLE));
        } else if (const float hx = (float)f.head_x[i]; std::fabs(hx - x) < 0.5f) {
            append_line(r, x, (float)f.sensor_y, x, nozzle_top, lane.style(PathSegment::NOZZLE));
        } else if (use_router && route_of[i] >= 0) {
            pg::FilamentPath bend;
            pg::route_polyline_filleted(bend, routed[route_of[i]].pts, 4, kScaledFillet);
            route_append(r, bend, lane.style(PathSegment::NOZZLE));
        } else {
            // Out to its own head, spread from the others: down, one diagonal, down.
            const float run = nozzle_top - (float)f.sensor_y;
            const pg::PathPoint pts[4] = {{x, (float)f.sensor_y},
                                          {x, (float)f.sensor_y + run * 0.15f},
                                          {hx, (float)f.sensor_y + run * 0.7f},
                                          {hx, nozzle_top}};
            pg::FilamentPath bend;
            pg::route_polyline_filleted(bend, pts, 4, bend_radius(hx - x));
            route_append(r, bend, lane.style(PathSegment::NOZZLE));
        }
        if (lane.on)
            out.active_route = i;
    }

    if (f.hub_count > 0) {
        // The shared trunk shows the first hub lane that reached the nozzle.
        // With none there it is idle, and still shows an error unless a direct
        // lane is the mounted one.
        const bool direct_mounted = data.active_slot >= 0 && data.active_slot < n &&
                                    !data.slot_is_hub_routed[data.active_slot];
        int trunk_lane = -1;
        Lane trunk{PathSegment::NONE, !direct_mounted, direct_mounted ? PathSegment::NONE : error,
                   f.states[f.first_hub_lane].color, bg};
        for (int j = 0; j < n; j++) {
            if (data.slot_is_hub_routed[j] && f.states[j].segment >= PathSegment::NOZZLE) {
                trunk = lane_of(f.states[j], error, bg);
                trunk_lane = j;
                break;
            }
        }
        out.trunk_route = out.route_count;
        Route& r = new_route(out);
        r.ink = lane_ink(data, trunk_lane);
        const float hx = (float)f.hub_cx, tx = (float)f.shared_head_x;
        if (std::fabs(tx - hx) < 0.5f) {
            append_line(r, hx, (float)f.hub_bottom, hx, nozzle_top,
                        trunk.style(PathSegment::NOZZLE));
        } else {
            // From where the lanes meet, down and over to the shared head.
            const float run = nozzle_top - (float)f.hub_bottom;
            const pg::PathPoint pts[4] = {{hx, (float)f.hub_bottom},
                                          {hx, (float)f.hub_bottom + run * 0.15f},
                                          {tx, (float)f.hub_bottom + run * 0.7f},
                                          {tx, nozzle_top}};
            pg::FilamentPath bend;
            pg::route_polyline_filleted(bend, pts, 4, bend_radius(tx - hx));
            route_append(r, bend, trunk.style(PathSegment::NOZZLE));
        }
    }
    total_dropped(out);
    attach_lane_inks(out, data);
}

float bypass_side_tube_end(const FilamentPathData& data, const BaseGeometry& g, float card_x) {
    if (data.bypass_rim_x < 0)
        return card_x;
    // The tube is open where it meets the spool: its square end stops a pixel short of the rim.
    return std::max(card_x, (float)(g.x_off + data.bypass_rim_x - 1));
}

namespace {
/// What every step of a LINEAR/HUB plan reads: the frame, and what it decides for the whole path.
struct HubPlanCtx {
    const LinearHubFrame& f;
    const FilamentPathData& data;
    const BaseGeometry& g;
    PathPlan& out;
    lv_color_t bg;
    bool linear;
    bool on_head;
    int active;
    bool feeds;  // a hub that feeds no toolhead ends there: no trunk, buffer or bypass
    bool bypass; // the bypass merges on the trunk
    bool bare;
    bool bypass_owns;
    Lane bypass_lane; // the bypass filament's own route takes an AMS lane's error rules
    const Lane* bypass_owner;
    float hub_top; // box edges in whole pixels, as the boxes are drawn
    float hub_bot;
    float cx;
};

HubPlanCtx hub_plan_ctx(const LinearHubFrame& f, const FilamentPathData& data,
                        const BaseGeometry& g, PathPlan& out) {
    const bool linear = data.topology == static_cast<int>(PathTopology::LINEAR);
    const int n = LV_MIN(data.slot_count, FilamentPathData::kMaxSlots);
    const bool bypass = data.show_bypass && data.feeds_toolhead;
    const bool on_head = data.hub_on_toolhead && !linear;
    HubPlanCtx c{f,
                 data,
                 g,
                 out,
                 data.theme.color_bg,
                 linear,
                 on_head,
                 (data.active_slot >= 0 && data.active_slot < n) ? data.active_slot : -1,
                 data.feeds_toolhead,
                 bypass,
                 hub_is_bare(data),
                 bypass && data.bypass_active,
                 Lane{data.bypass_active ? PathSegment::NOZZLE : PathSegment::NONE,
                      data.bypass_active, data.bypass_active ? f.error_seg : PathSegment::NONE,
                      lv_color_hex(data.bypass_color), data.theme.color_bg},
                 nullptr,
                 (float)(f.hub_y - f.hub_h / 2),
                 (float)f.output_y,
                 (float)f.center_x};
    return c;
}

/// A lane's run along its bus waypoints @p pts into the hub: on a hub standing on the bus, down
/// onto it and along it to the hub's side face, the rest inside the hub to its center and down
/// to its outlet; on a hub on the head, its drop into the hub's top. Inside the hub the tube is
/// hidden under the box; a lone lane's tube runs on, drawn, where a hub box would stand. False
/// for a lane that ends at the hub: only the lane that goes on runs through it. @p to_inlet: what
/// fills the run up to the hub's inlet (the hub sensor's reading, or the lane's load sensor where
/// that stands at the inlet).
bool route_into_hub(const HubPlanCtx& c, Route& r, const pg::PathPoint* pts, const Lane& lane,
                    PathSegment to_hub, PathSegment to_inlet) {
    const LinearHubFrame& f = c.f;
    const FilamentPathData& data = c.data;
    const bool bare = c.bare;
    const float cx = c.cx, hub_top = c.hub_top, hub_bot = c.hub_bot;
    if (bare && f.hub_face) {
        // No hub box stands here: the lone lane drops to the bus's row, turns along it to the
        // trunk's column and down it, filleted at both corners, in the hub's style past the
        // place the hub would stand.
        const pg::PathPoint run[4] = {pts[0], {pts[0].x, pts[3].y}, {cx, pts[3].y}, {cx, hub_bot}};
        pg::FilamentPath whole, head, tail;
        pg::route_polyline_filleted(whole, run, 4, hub_bus_fillet(data));
        pg::split_path(whole, pg::path_project(whole, pts[3], nullptr), head, tail);
        route_append(r, head, lane.style(PathSegment::LANE, to_inlet));
        route_append(r, tail, lane.style(PathSegment::HUB, to_hub));
        return lane.on;
    }
    const int shown = f.hub_face ? 3 : 4;
    pg::FilamentPath bus;
    pg::route_polyline_filleted(bus, pts, shown, hub_bus_fillet(data));
    route_append(r, bus, lane.style(PathSegment::LANE, f.hub_face ? to_inlet : to_hub));
    // A drop into a sheared face's top edge is cut along it; one into its side, a plumb
    // edge, stays level.
    if (f.hub_face && f.hub_face->reach() > 0 && pts[1].x == pts[2].x)
        cut_tube_end(r, false, {pts[2].x, f.hub_face->edge_y(pts[2].x, -1)}, f.hub_face->slope,
                     false);
    if (!bare && !lane.on)
        return false;
    const SpanStyle inside = bare ? lane.style(PathSegment::HUB, to_hub)
                                  : unpainted(lane.style(PathSegment::HUB, to_hub));
    if (f.hub_face) {
        append_line(r, pts[2].x, pts[2].y, pts[3].x, pts[3].y, inside);
        append_line(r, pts[3].x, pts[3].y, cx, hub_bot, inside);
    } else {
        append_line(r, pts[3].x, hub_top, cx, hub_bot, inside);
    }
    return lane.on;
}

/// The sensor mark where lane @p i leaves the unit. Leaving a drawn unit, a lane shows one: a
/// short marker where its tube leaves the unit, lying along the unit's bottom edge as drawn. It
/// stands for the load sensor, or for the prep sensor where the lane has no load sensor and the
/// art draws no prep region; the lane's color while it sees filament, red on a fault, plain
/// while empty. A lane with neither sensor has no mark. Without a drawing the prep sensor is a
/// band across the tube.
void add_lane_start_marks(const HubPlanCtx& c, int i, const Lane& lane, lv_color_t color,
                          LaneLoadMark load_mark, float start_y, float band_y) {
    const FilamentPathData& data = c.data;
    const float x = (float)c.g.slot_x[i];
    const BandState prep = lane.band(PathSegment::PREP);
    if (data.art_sensors) {
        // The mark where the lane leaves the drawing stands for its load sensor where that
        // stands there, else for its prep sensor.
        const bool load = load_mark == LaneLoadMark::OnArtEdge;
        const bool prep_mark = !load && data.slot_has_prep_sensor[i] && !data.art_draws_prep;
        if (load || prep_mark) {
            const float k = lane_starts_slope(data, c.g, c.f);
            const float norm = std::sqrt(1.0f + k * k);
            // A prep fault the art cannot show reddens the one mark too.
            const bool prep_fault = prep == BandState::Error && !data.art_draws_prep;
            const BandState state = data.lane_load_fault[i] || prep_fault ? BandState::Error
                                    : load ? lane.band(PathSegment::LANE)
                                           : prep;
            add_band(c.out, BandKind::Lane, {x, start_y}, {-k / norm, 1.0f / norm}, state, color,
                     false);
        }
    } else if (data.slot_has_prep_sensor[i]) {
        add_band(c.out, BandKind::Lane, {x, band_y}, {0, 1}, prep, color,
                 c.f.prep_on_box_edge && band_y == start_y);
    }
}

/// Lane @p i's route: from where it leaves the unit, its sensor marks, down to and into the hub,
/// and on down the trunk where it is the lane that goes on.
void plan_hub_lane(const HubPlanCtx& c, int i) {
    const LinearHubFrame& f = c.f;
    const FilamentPathData& data = c.data;
    const BaseGeometry& g = c.g;
    PathPlan& out = c.out;
    const bool linear = c.linear, on_head = c.on_head, feeds = c.feeds;
    const bool bypass_on_trunk = c.bypass;
    const Lane* bypass_owner = c.bypass_owner;
    const int active = c.active;
    const lv_color_t bg = c.bg;
    const float hub_top = c.hub_top, hub_bot = c.hub_bot;
    const SlotRenderState& s = f.states[i];
    const Lane lane =
        with_sensor_marks({s.has_filament ? s.segment : PathSegment::NONE, i == active,
                           lane_error(s, i == active, f.error_seg), s.color, bg},
                          s);
    const float x = (float)g.slot_x[i];
    Route& r = new_route(out);

    const bool straight = f.rail.w == 0 && f.through.w == 0;
    const float start_y = (float)lane_start_y(data, f, i);
    const float band_y = (float)lane_band_y(data, f, i);
    // Each span fills only once the sensor at its far end reads filament: the prep sensor,
    // the load sensor where the tube shows one, then the hub's output sensor.
    // A load sensor at the hub's inlet (an ACE lane staged at the hub) fills the lane's whole
    // run up to the hub; one at the lane's exit stands on the tube there.
    const LaneLoadMark load_mark = lane_load_mark(data, i, !linear && f.through.w == 0);
    const bool load_at_hub = load_mark == LaneLoadMark::FillsToInlet;
    const bool load_on_tube = load_mark == LaneLoadMark::OnTube;
    const PathSegment to_hub = data.has_hub_sensor ? PathSegment::OUTPUT : PathSegment::HUB;
    const PathSegment to_load = load_on_tube ? PathSegment::LANE : to_hub;
    const PathSegment to_inlet = load_at_hub ? PathSegment::LANE : to_hub;
    // The lane whose strand reached past the hub tops the shared bus, the loaded lane's
    // first: a stuck strand shows over an empty lane that is merely selected.
    if (is_segment_active(to_hub, lane.reached) && (out.top_route < 0 || i == active))
        out.top_route = out.route_count - 1;
    append_line(r, x, start_y, x, band_y,
                lane.style(PathSegment::SPOOL,
                           data.slot_has_prep_sensor[i] ? PathSegment::PREP : PathSegment::SPOOL));
    // Leaving the unit along its slanted edge, the tube's end is cut along it.
    cut_tube_end(r, true, {x, start_y}, lane_starts_slope(data, g, f), true);
    add_lane_start_marks(c, i, lane, s.color, load_mark, start_y, band_y);
    // A hub lane's bus starts at its band's foot; a selector's lanes run on to its row.
    const bool bus_lane = straight && !linear && !on_head;
    if (straight && !bus_lane)
        append_line(r, x, band_y, x, (float)f.prep_y, lane.style(PathSegment::LANE, to_load));

    if (linear && f.rail.w > 0) {
        // Each lane bends in above the art to its gate and goes in behind the art's face.
        const pg::PathPoint in = route_to_inlet(r, data, f.rail, i, x, (float)f.prep_band_y,
                                                lane.style(PathSegment::LANE, to_hub));
        if (!lane.on)
            return;
        append_line(r, in.x, in.y, (float)f.output_x, (float)f.output_y,
                    unpainted(lane.style(PathSegment::HUB, to_hub)));
    } else if (f.through.w > 0) {
        // Into the unit's art and out of its own outlet, then down onto the bus to the hub.
        route_into_art(r, data, f.through, i, x, (float)f.prep_band_y,
                       lane.style(PathSegment::LANE, to_hub));
        if (!route_into_hub(c, r, f.hub_bus[i].pts, lane, to_hub, to_inlet))
            return;
    } else if (linear) {
        append_line(r, x, (float)f.prep_y, x, hub_top, lane.style(PathSegment::LANE, to_hub));
        if (!lane.on)
            return;
        // Hidden through the selector, as through a hub: drawn over it, the tube would cross
        // the bar's label.
        append_line(r, x, hub_top, (float)f.output_x, hub_bot,
                    unpainted(lane.style(PathSegment::HUB, to_hub)));
    } else {
        pg::PathPoint pts[4] = {f.hub_bus[i].pts[0], f.hub_bus[i].pts[1], f.hub_bus[i].pts[2],
                                f.hub_bus[i].pts[3]};
        // The lane's load sensor sits midway down its straight run below
        // the prep sensor (to the selector, or to its corner onto the bus).
        const bool load_band = load_on_tube;
        if (on_head && data.art_sensors) {
            // The unit's drawing shows its own selector: each tube runs unbroken from its
            // outlet down to the combiner on the head.
            append_line(r, x, (float)f.prep_y, x, pts[0].y, lane.style(PathSegment::LANE, to_hub));
        } else if (on_head) {
            const int32_t sel_top_px = f.selector_y - f.hub_h / 2;
            const float sel_top = (float)sel_top_px;
            if (load_band) {
                const float load_y = load_band_y(f, sel_top);
                append_line(r, x, (float)f.prep_y, x, load_y, lane.style(PathSegment::LANE));
                add_band_at_end(out, BandKind::Lane, r, lane.band(PathSegment::LANE), s.color);
                append_line(r, x, load_y, x, sel_top, lane.style(PathSegment::LANE, to_hub));
            } else {
                append_line(r, x, (float)f.prep_y, x, sel_top,
                            lane.style(PathSegment::LANE, to_hub));
            }
            append_line(r, x, sel_top, x, pts[0].y,
                        unpainted(lane.style(PathSegment::LANE, to_hub)));
        } else {
            if (!bus_lane)
                pts[0].y = (float)f.prep_y;
            if (load_band) {
                const float load_y =
                    bus_lane ? (pts[0].y + pts[1].y) / 2 : load_band_y(f, pts[1].y);
                append_line(r, x, pts[0].y, x, load_y, lane.style(PathSegment::LANE));
                add_band_at_end(out, BandKind::Lane, r, lane.band(PathSegment::LANE), s.color);
                pts[0].y = load_y;
            }
        }
        if (!route_into_hub(c, r, pts, lane, to_hub, to_inlet))
            return;
    }

    out.active_route = i;
    if (feeds)
        append_trunk(out, r, lane, f, data, bypass_on_trunk, bypass_owner);
    else
        add_hub_output_band(out, lane, f, data);
}

/// With nothing loaded, the trunk no lane owns: it still shows an error at its sensors, and the
/// hub sensor reading a strand no lane owns (stuck after a failed load or unload) at its band.
void plan_idle_trunk(const HubPlanCtx& c) {
    const LinearHubFrame& f = c.f;
    const FilamentPathData& data = c.data;
    PathPlan& out = c.out;
    const lv_color_t bg = c.bg;
    const bool feeds = c.feeds, bypass_on_trunk = c.bypass;
    const Lane* bypass_owner = c.bypass_owner;
    // Nothing loaded owns the trunk. It still shows an error at its
    // sensors, and the hub sensor reading a strand no lane owns (stuck
    // after a failed load or unload) shows at that sensor's band.
    const bool parked = data.has_hub_sensor && data.hub_sensor_triggered;
    const Lane idle{parked ? PathSegment::OUTPUT : PathSegment::NONE, false, f.error_seg,
                    f.idle_color, bg};
    if (feeds) {
        out.trunk_route = out.route_count;
        Route& r = new_route(out);
        append_trunk(out, r, idle, f, data, bypass_on_trunk, bypass_owner);
    } else {
        add_hub_output_band(out, idle, f, data);
    }
}

/// The bypass spool's route to its merge on the trunk, and on down it where the bypass owns it.
void plan_bypass_route(const HubPlanCtx& c) {
    const LinearHubFrame& f = c.f;
    const FilamentPathData& data = c.data;
    const BaseGeometry& g = c.g;
    PathPlan& out = c.out;
    const Lane& bypass_lane = c.bypass_lane;
    const bool bypass_owns = c.bypass_owns;
    const float cx = c.cx;
    const float merge_y = (float)f.bypass_merge_y;
    const float spool_x = (float)bypass_feed_x(data, g.x_off, g.width);
    out.bypass_route = out.route_count;
    Route& b = new_route(out);
    // Spool → merge carries the SPOOL tag: no AMS error lands on it.
    if (data.bypass_side_entry) {
        append_line(b, bypass_side_tube_end(data, g, spool_x), merge_y, cx, merge_y,
                    bypass_lane.style(PathSegment::SPOOL));
    } else
        append_bypass_feed(b, spool_x, merge_y, cx, bypass_lane.style(PathSegment::SPOOL));
    if (bypass_owns) {
        append_line(b, cx, merge_y, cx, (float)f.toolhead_y,
                    bypass_lane.style(PathSegment::TOOLHEAD));
        if (data.has_toolhead_sensor)
            add_band_at_end(out, BandKind::Trunk, b, bypass_lane.band(PathSegment::TOOLHEAD),
                            bypass_lane.color);
        append_line(b, cx, (float)f.toolhead_y, cx, (float)f.inlet_y,
                    bypass_lane.style(PathSegment::NOZZLE));
    }
}
} // namespace

void plan_linear_hub(const LinearHubFrame& f, const FilamentPathData& data, const BaseGeometry& g,
                     PathPlan& out) {
    reset_plan(out);
    HubPlanCtx c = hub_plan_ctx(f, data, g, out);
    c.bypass_owner = c.bypass_owns ? &c.bypass_lane : nullptr;

    // The buffer sits on the bowden, which fills only once the toolhead sensor reads.
    out.buffer_has_filament =
        c.active >= 0 && !data.bypass_active && is_segment_active(PathSegment::TOOLHEAD, f.fil_seg);
    out.buffer_fill = f.active_color;

    for (int i = 0; i < LV_MIN(data.slot_count, FilamentPathData::kMaxSlots); i++)
        plan_hub_lane(c, i);
    if (c.active < 0)
        plan_idle_trunk(c);
    if (c.bypass)
        plan_bypass_route(c);
    total_dropped(out);
    attach_lane_inks(out, data);
}

// Paint

namespace {

LaneStyle lane_style_for(const SpanStyle& s, const TubePalette& pal) {
    const lv_color_t wall = s.wall == TubeWall::Active  ? pal.accent
                            : s.wall == TubeWall::Error ? pal.error
                                                        : pal.idle_wall;
    return {wall, s.bore, pal.bg, pal.gauge, s.wall == TubeWall::Active};
}

/// The clips that together cover what a tube cut at @p cut keeps within @p clip, its end in
/// column @p x and @p half columns either side: everything past the edge's farthest row, then
/// each run of columns the edge crosses at one row, down (or up) to that row. They never overlap.
int cut_keep_rects(const TubeCut& cut, float x, int32_t half, const lv_area_t& clip, lv_area_t* out,
                   int max_out) {
    const int32_t c0 = (int32_t)std::floor(x) - half;
    const int32_t c1 = (int32_t)std::floor(x) + half;
    int32_t lo = INT32_MAX, hi = INT32_MIN;
    for (int32_t c = c0; c <= c1; ++c) {
        lo = std::min(lo, cut.row(c));
        hi = std::max(hi, cut.row(c));
    }
    int count = 0;
    const auto add = [&](lv_area_t a) {
        if (count < max_out && lv_area_intersect(&a, &a, &clip))
            out[count++] = a;
    };
    if (cut.keep_below)
        add({clip.x1, hi, clip.x2, clip.y2});
    else
        add({clip.x1, clip.y1, clip.x2, lo - 1});
    for (int32_t c = c0; c <= c1;) {
        const int32_t row = cut.row(c);
        int32_t e = c;
        while (e + 1 <= c1 && cut.row(e + 1) == row)
            ++e;
        if (cut.keep_below && row < hi)
            add({c, row, e, hi - 1});
        else if (!cut.keep_below && row > lo)
            add({c, lo, e, row - 1});
        c = e + 1;
    }
    return count;
}

/// A filled bore's multi-color ink, painted over its solid first color.
struct InkPaint {
    const FilamentInk* ink = nullptr;
    float s0 = 0.0f; // route distance of the stroke's start
    int32_t bore_w = 0;
    int32_t gauge = 0;
    void paint(lv_layer_t* layer, const pg::FilamentPath& sub) const {
        if (ink)
            paint_filament_ink(layer, sub, s0, bore_w, gauge, *ink);
    }
};

/// Strokes @p sub with its open ends at @p cuts cut along their edges: each cut end runs on past
/// its edge, and the stroke is drawn once in each clip of what every cut keeps, so no pixel is
/// painted twice. A cut only takes a straight end; an arc's end stays as it is.
void stroke_cut(lv_layer_t* layer, pg::FilamentPath sub, const TubePass* passes, int n,
                bool open_start, bool open_end, const TubeCut* const* cuts, int cut_count,
                const InkPaint& ink) {
    int32_t width = 0;
    for (int i = 0; i < n; ++i)
        width = std::max(width, passes[i].width);
    const int32_t half = width / 2 + 2;
    // One per column the end spans, at most, and the whole tube past the edge.
    constexpr int kMaxRects = 64;
    lv_area_t keep[2][kMaxRects];
    int keep_n[2] = {0, 0};
    int used = 0;
    const lv_area_t clip = layer->_clip_area;
    for (int k = 0; k < cut_count; ++k) {
        const TubeCut& cut = *cuts[k];
        pg::PathSeg& seg = cut.at_start ? sub.segs[0] : sub.segs[sub.count - 1];
        const float dx = seg.p1.x - seg.p0.x;
        const float dy = seg.p1.y - seg.p0.y;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (seg.type != pg::PathSeg::LINE || len <= 0.0f)
            continue;
        const float end_x = cut.at_start ? seg.p0.x : seg.p1.x;
        const float past = std::fabs(cut.slope) * (float)half + 2.0f;
        if (cut.at_start)
            seg.p0 = {seg.p0.x - dx / len * past, seg.p0.y - dy / len * past};
        else
            seg.p1 = {seg.p1.x + dx / len * past, seg.p1.y + dy / len * past};
        keep_n[used] = cut_keep_rects(cut, end_x, half, clip, keep[used], kMaxRects);
        ++used;
    }
    const auto draw_in = [&](const lv_area_t& a) {
        layer->_clip_area = a;
        stroke_path(layer, sub, passes, n, open_start, open_end);
        ink.paint(layer, sub);
    };
    if (used == 0) {
        stroke_path(layer, sub, passes, n, open_start, open_end);
        ink.paint(layer, sub);
        return;
    }
    for (int i = 0; i < keep_n[0]; ++i) {
        if (used == 1) {
            draw_in(keep[0][i]);
            continue;
        }
        for (int j = 0; j < keep_n[1]; ++j) {
            lv_area_t both;
            if (lv_area_intersect(&both, &keep[0][i], &keep[1][j]))
                draw_in(both);
        }
    }
    layer->_clip_area = clip;
}

void stroke_layer(lv_layer_t* layer, const Route& r, const Stroke& st, const TubePalette& pal,
                  TubeLayer which, bool simple) {
    TubePass passes[2];
    const int n = build_passes(lane_style_for(st.style, pal), which, passes, simple);
    if (n == 0)
        return;
    // A multi-color filament's bore is its first color under the ink.
    InkPaint ink;
    if (which == TubeLayer::Bore && st.style.filled && r.ink && r.ink->multi()) {
        passes[0].color = lv_color_hex(r.ink->rgb[0]);
        ink.ink = r.ink;
        ink.bore_w = passes[0].width;
        ink.gauge = pal.gauge;
        for (int i = 0; i < st.first; i++)
            ink.s0 += pg::seg_length(r.path.segs[i]);
    }
    pg::FilamentPath sub;
    for (int i = st.first; i < st.end; i++)
        sub.segs[sub.count++] = r.path.segs[i];
    // Where the tube meets a part (a route's own end: the unit it leaves, the head or spool it
    // reaches; or a box it goes on into unseen) it is open; where it goes on in another style
    // it joins round.
    const bool open_start = st.first == 0 || !r.style[st.first - 1].painted;
    const bool open_end = st.end == r.path.count || !r.style[st.end].painted;
    const TubeCut* cuts[2];
    int cut_count = 0;
    for (int i = 0; i < r.cut_count; ++i) {
        const TubeCut& cut = r.cuts[i];
        if ((cut.at_start && open_start && cut.seg == st.first) ||
            (!cut.at_start && open_end && cut.seg == st.end - 1))
            cuts[cut_count++] = &cut;
    }
    if (cut_count > 0)
        stroke_cut(layer, sub, passes, n, open_start, open_end, cuts, cut_count, ink);
    else {
        stroke_path(layer, sub, passes, n, open_start, open_end);
        ink.paint(layer, sub);
    }
}

void paint_bands(lv_layer_t* layer, const PathPlan& plan, const TubePalette& pal,
                 bool on_box_edge) {
    for (int i = 0; i < plan.band_count; i++) {
        const SensorBand& b = plan.bands[i];
        if (b.on_box_edge == on_box_edge)
            draw_sensor_band(layer, b, pal.gauge, band_color(b, pal));
    }
}

} // namespace

void paint_tubes(lv_layer_t* layer, const PathPlan& plan, const TubePalette& pal, bool simple) {
    auto each = [&](TubeLayer which, auto&& want) {
        Stroke strokes[pg::FilamentPath::kMaxSegs];
        for (int ri = 0; ri < plan.route_count; ri++) {
            const int n = coalesce(plan.routes[ri], strokes, pg::FilamentPath::kMaxSegs);
            for (int k = 0; k < n; k++)
                if (want(ri, strokes[k]))
                    stroke_layer(layer, plan.routes[ri], strokes[k], pal, which, simple);
        }
    };

    // Lanes overlap on a hub's bus: every other route whole (halo, walls, then bores, the filled
    // ones last so at a T their fill wins over a neighbour's cap), then the top route whole over
    // them, so the strand past the hub shows unbroken all the way into it.
    const int top = plan.top_route >= 0 ? plan.top_route : plan.active_route;
    for (const bool last : {false, true}) {
        const auto mine = [&](int ri) { return (ri == top) == last; };
        each(TubeLayer::Halo,
             [&](int ri, const Stroke& s) { return mine(ri) && s.style.wall == TubeWall::Active; });
        each(TubeLayer::Wall, [&](int ri, const Stroke&) { return mine(ri); });
        each(TubeLayer::Bore, [&](int ri, const Stroke& s) { return mine(ri) && !s.style.filled; });
        each(TubeLayer::Bore, [&](int ri, const Stroke& s) { return mine(ri) && s.style.filled; });
    }

    paint_bands(layer, plan, pal, /*on_box_edge=*/false);
}

void paint_box_bands(lv_layer_t* layer, const PathPlan& plan, const TubePalette& pal) {
    paint_bands(layer, plan, pal, /*on_box_edge=*/true);
}

void paint_sensor_marks(lv_layer_t* layer, const PathPlan& plan, FilamentPathData& data) {
    // An error's band and a homing move's target pulse as DRAW_POST rings: this canvas is
    // cached, and animation ticks never repaint it.
    for (int i = 0; i < plan.band_count; i++) {
        const BandState state = plan.bands[i].state;
        if ((state != BandState::Error && state != BandState::Homing) ||
            data.hits.pulse_mark_count >= HitRects::kMaxPulseMarks)
            continue;
        HitRects::PulseMark& mark = data.hits.pulse_marks[data.hits.pulse_mark_count++];
        mark.at = {(int32_t)std::lround(plan.bands[i].at.x),
                   (int32_t)std::lround(plan.bands[i].at.y)};
        mark.error = state == BandState::Error;
    }
#if HELIX_HAS_PATH_SENSORS
    const SensorBand* conflict = nullptr;
    for (int i = 0; i < plan.band_count && !conflict; i++) {
        if (plan.bands[i].state == BandState::Conflict)
            conflict = &plan.bands[i];
    }
    if (!conflict)
        return;
    const ThemeCache& t = data.theme;
    const lv_font_t* font = t.label_font ? t.label_font : lv_font_get_default();
    const int32_t r = LV_MAX(t.sensor_radius, lv_font_get_line_height(font) / 2 + 2);
    // Beside the band, on the side its normal points to, clear of the tube.
    const float nx = -conflict->tangent.y;
    const float ny = conflict->tangent.x;
    const float off = t.tube_gauge / 2.0f + kBandExtra / 2.0f + r + 2;
    const int32_t cx = (int32_t)std::lround(conflict->at.x + nx * off);
    const int32_t cy = (int32_t)std::lround(conflict->at.y + ny * off);
    const lv_area_t area{cx - r, cy - r, cx + r, cy + r};

    lv_draw_rect_dsc_t dot;
    lv_draw_rect_dsc_init(&dot);
    dot.bg_color = t.color_warning;
    dot.bg_opa = LV_OPA_COVER;
    dot.radius = LV_RADIUS_CIRCLE;
    dot.border_color = t.color_bg;
    dot.border_width = 1;
    dot.border_opa = LV_OPA_COVER;
    lv_draw_rect(layer, &dot, &area);

    lv_draw_label_dsc_t mark;
    lv_draw_label_dsc_init(&mark);
    mark.font = font;
    mark.color = theme_manager_get_readable_on(t.color_warning);
    mark.text = "!";
    mark.align = LV_TEXT_ALIGN_CENTER;
    const int32_t h = lv_font_get_line_height(font);
    const lv_area_t text{area.x1, cy - h / 2, area.x2, cy - h / 2 + h};
    lv_draw_label(layer, &mark, &text);

    data.hits.sensor_mark = area;
    data.hits.sensor_mark_valid = true;
#endif
}

} // namespace helix::ui::fpath
