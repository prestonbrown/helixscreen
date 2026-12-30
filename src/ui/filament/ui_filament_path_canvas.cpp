// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// filament_path_canvas widget: data registry, theme loading, LVGL lifecycle
// events, click dispatch, XML registration, and the public C API.
//
// The drawing itself lives in the sibling units (see the file map in
// ui_filament_path_internal.h): topology renderers, glyphs, animations, and
// the layered canvas machinery. This file owns the widget's state block and
// routes LVGL events into those units.

#include "ui_filament_path_canvas.h"

#include "ui_ams_slot.h"
#include "ui_filament_path_internal.h"
#include "ui_filament_path_plan.h"
#include "ui_fonts.h"
#include "ui_settings_toolhead.h"
#include "ui_utils.h"

#if HELIX_HAS_PATH_SENSORS
#include "ams_path_sensors.h"
#endif
#include "clog_meter_geometry.h"
#include "display_numbering.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_utils.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "lvgl/src/core/lv_refr_private.h" // lv_obj_refr
#include "path_view_scale.h"
#include "theme_manager.h"
#include "widget_data_registry.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

using namespace helix::ui::fpath;

// Registry + theme

static helix::WidgetDataRegistry<FilamentPathData> s_registry;

namespace helix::ui::fpath {

FilamentPathData* get_data(lv_obj_t* obj) {
    return s_registry.get(obj);
}

} // namespace helix::ui::fpath

namespace helix::ui::fpath {

bool refresh_theme_colors(FilamentPathData* data) {
    ThemeCache& theme = data->theme;
    lv_subject_t* changed = theme_manager_get_changed_subject();
    const int generation = changed ? lv_subject_get_int(changed) : 0;
    const bool dark_mode = theme_manager_is_dark_mode();
    if (theme.colors_loaded && theme.generation == generation && theme.dark_mode == dark_mode)
        return false;
    theme.colors_loaded = true;
    theme.generation = generation;
    theme.dark_mode = dark_mode;

    theme.color_idle =
        theme_manager_get_color(dark_mode ? "filament_idle_dark" : "filament_idle_light");
    theme.color_error = theme_manager_get_color("filament_error");
    theme.color_selected = theme_manager_get_color("primary");
    theme.color_hub_bg =
        theme_manager_get_color(dark_mode ? "filament_hub_bg_dark" : "filament_hub_bg_light");
    theme.color_hub_border = theme_manager_get_color(dark_mode ? "filament_hub_border_dark"
                                                               : "filament_hub_border_light");
    theme.color_text = theme_manager_get_color("text");
    theme.color_bg = theme_manager_get_color("card_bg");
    theme.color_success = theme_manager_get_color("success");
    theme.color_warning = theme_manager_get_color("warning");
    theme.color_muted = theme_manager_get_color("text_muted");
    theme.color_accent = helix::ui::tube_accent();
    for (int s = 0; s < 3; ++s) {
        theme.color_buffer[s] = theme_manager_get_color(
            helix::ui::buffer_status_token(static_cast<helix::ui::ClogMeterStatus>(s)));
    }
    spdlog::trace("[FilamentPath] Theme colors loaded (dark={}, generation={})", dark_mode,
                  generation);
    return true;
}

} // namespace helix::ui::fpath

// The LINEAR and HUB layouts share one renderer: lanes into a hub, then on to a toolhead.
static bool is_linear_hub(const FilamentPathData& data) {
    return data.topology == static_cast<int>(helix::PathTopology::HUB) ||
           data.topology == static_cast<int>(helix::PathTopology::LINEAR);
}

// Sizes and the label font are bound to the breakpoint, not the theme, so a
// theme switch leaves them as read at creation.
static void load_theme_sizes(FilamentPathData* data) {
    ThemeCache& theme = data->theme;
    int32_t space_xs = theme_manager_get_spacing("space_xs");
    int32_t space_md = theme_manager_get_spacing("space_md");

    // Scale line widths based on spacing (responsive)
    theme.line_width_idle = LV_MAX(2, space_xs / 2);
    theme.line_width_active = LV_MAX(3, space_xs - 3);
    theme.tube_gauge = tube_gauge_for_spacing(space_xs);
    theme.sensor_radius = LV_MAX(4, space_xs);
    theme.hub_width = LV_MAX(50, space_md * 5);
    theme.border_radius = LV_MAX(4, space_xs);
    theme.extruder_scale = LV_MAX(8, space_md); // Extruder scales with space_md
    const helix::ui::ToolBadgeLook tag = helix::ui::tool_badge_look();
    theme.tool_tag_h = tag.height;
    theme.tool_tag_w = helix::ui::tool_badge_width(tag, "T00");
    theme.tool_tag_inset = tag.inset;
    theme.tool_tag_step = helix::ui::tool_badge_row_step(tag);

    // Get responsive font from globals.xml (font_small → responsive variant)
    const char* font_name = lv_xml_get_const(nullptr, "font_small");
    theme.label_font = font_name ? lv_xml_get_font(nullptr, font_name) : &noto_sans_12;
}

// Geometry helpers (shared with the topology renderers)

namespace helix::ui::fpath {

// Get slot center X relative to the canvas left edge.
// Primary: the slot's spool container, read live from the grid, for pixel-perfect alignment.
// Fallback: computes position from slot_width/overlap when slot_grid unavailable.
int32_t get_slot_x(const FilamentPathData* data, int slot_index, int32_t canvas_x1) {
    if (slot_index >= 0 && slot_index < FilamentPathData::kMaxSlots && data->slot_grid &&
        slot_index < (int)lv_obj_get_child_count(data->slot_grid)) {
        lv_obj_t* spool_cont =
            ui_ams_slot_get_spool_container(lv_obj_get_child(data->slot_grid, slot_index));
        if (spool_cont) {
            // When spool_container is hidden (cleared slot), its flex-computed coords
            // are invalid. Use the parent slot widget center instead — it always stays
            // visible and at the correct fixed width.
            lv_obj_t* target =
                lv_obj_is_hidden(spool_cont) ? lv_obj_get_parent(spool_cont) : spool_cont;
            if (target) {
                lv_area_t coords;
                lv_obj_get_coords(target, &coords);
                return (coords.x1 + coords.x2) / 2 - canvas_x1;
            }
        }
    }

    // Fallback: computed position (no slot_grid available)
    int32_t slot_width = data->slot_width;
    if (data->slot_count <= 1) {
        return slot_width / 2;
    }
    int32_t slot_spacing = slot_width - data->slot_overlap;
    return slot_width / 2 + slot_index * slot_spacing;
}

RowOverflow lane_row_overflow(lv_obj_t* slot_grid) {
    RowOverflow over;
    lv_obj_t* row = slot_grid ? lv_obj_get_parent(slot_grid) : nullptr;
    if (!row)
        return over;
    lv_area_t grid, view;
    lv_obj_get_coords(slot_grid, &grid);
    lv_obj_get_coords(row, &view);
    over.before = LV_MAX(0, view.x1 - grid.x1);
    over.after = LV_MAX(0, grid.x2 - view.x2);
    return over;
}

} // namespace helix::ui::fpath

// Pure coordinate hit-test for an axis-aligned box. Mirrors the inline
// distance checks used by the buffer/bypass hit-tests in the click handler,
// extracted here so it can be unit-tested without an LVGL display.
// NOTE: argument order is width-then-height.
bool helix::ui::hub_box_hit(lv_point_t p, int32_t cx, int32_t cy, int32_t w, int32_t h,
                            int32_t margin) {
    return (abs(p.x - cx) <= w / 2 + margin) && (abs(p.y - cy) <= h / 2 + margin);
}

bool helix::ui::recorded_box_hit(lv_point_t p, const lv_area_t& box, lv_point_t rendered_origin,
                                 lv_point_t current_origin, int32_t margin, int32_t min_size) {
    lv_point_t q{p.x + rendered_origin.x - current_origin.x,
                 p.y + rendered_origin.y - current_origin.y};
    // A box drawn smaller than a finger still takes a finger's tap, centered on it.
    return hub_box_hit(q, (box.x1 + box.x2) / 2, (box.y1 + box.y2) / 2,
                       std::max(box.x2 - box.x1, min_size - 2 * margin),
                       std::max(box.y2 - box.y1, min_size - 2 * margin), margin);
}

helix::ui::ParallelTap helix::ui::parallel_tap_at(lv_point_t p, const ParallelTapLayout& layout) {
    // The nearest column whose reach, [lo, hi] about its x, holds p.x.
    auto nearest = [&](int32_t lo, int32_t hi, const int32_t* columns) {
        int best = -1;
        int32_t best_d = INT32_MAX;
        for (int i = 0; i < layout.slot_count; i++) {
            const int32_t dx = p.x - columns[i];
            if (dx >= lo && dx <= hi && abs(dx) < best_d) {
                best = i;
                best_d = abs(dx);
            }
        }
        return best;
    };
    // The tube runs down to the glyph's top; only a glyph drawn up past the
    // sensor row cedes the stretch above that row.
    if (p.y < LV_MAX(layout.sensor_y, layout.head.y1)) {
        const int32_t r = layout.lane_half_width;
        if (const int i = nearest(-r, r, layout.slot_x); i >= 0) {
            return {ParallelTapTarget::Lane, i};
        }
        return {};
    }
    if (p.y >= layout.head.y1 && p.y <= layout.head.y2) {
        if (const int i = nearest(layout.head.x1, layout.head.x2,
                                  layout.head_x ? layout.head_x : layout.slot_x);
            i >= 0) {
            return {ParallelTapTarget::Toolhead, i};
        }
    }
    return {};
}

// Event handlers

// The slots' number badges sit on the spool box's front edge, where the lanes leave it, and the
// slot card is drawn before this canvas: they are drawn again over the lanes so a tube never
// covers a lane's number.
static void redraw_lane_badges(lv_layer_t* layer, const FilamentPathData* data) {
    lv_obj_t* badges[FilamentPathData::kMaxSlots] = {};
    const int n = lane_badges(*data, badges);
    // A badge standing below the unit's foot lies wholly past its own layer, which clips it
    // there; the canvas still draws it, so only a hidden badge or layer is skipped.
    for (int i = 0; i < n; i++) {
        lv_obj_t* parent = lv_obj_get_parent(badges[i]);
        if (!lv_obj_is_hidden(badges[i]) && (!parent || !lv_obj_is_hidden(parent)))
            lv_obj_refr(layer, badges[i]); // with its transform: a number shrunk to its pitch
    }
}

// DRAW_POST: child canvases hold the heavyweight static + state-tied painting
// (refreshed by the layers module); this pass only contributes the cheap
// per-frame animation overlay on top.
static void filament_path_draw_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    FilamentPathData* data = get_data(obj);
    if (!data)
        return;

    // A theme or dark-mode switch invalidates the screen; the first draw after
    // it repaints the canvas, whose tubes still hold the old colors.
    if (refresh_theme_colors(data))
        layered_schedule_repaint(obj, data);
    layered_on_draw(obj, data);
    render_animation_overlay(obj, layer, data);
    redraw_lane_badges(layer, data);
}

// What a point on a parallel-topology canvas lands on: a head, a lane, or nothing.
static helix::ui::ParallelTap parallel_tap_for(lv_obj_t* obj, FilamentPathData* data,
                                               lv_point_t point) {
    const BaseGeometry g = compute_base_geometry(obj, data);
    const ParallelRows rows = parallel_rows(*data, g);
    const helix::ui::GlyphBounds glyph = toolhead_glyph_bounds(
        path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).dx, rows.toolhead_y, rows.tool_scale);
    int32_t head_x[FilamentPathData::kMaxSlots] = {};
    for (int i = 0; i < g.slot_count && i < FilamentPathData::kMaxSlots; ++i)
        head_x[i] = parallel_head_x(*data, g, rows, i);
    helix::ui::ParallelTapLayout layout;
    layout.slot_x = g.slot_x;
    layout.head_x = head_x;
    layout.slot_count = g.slot_count;
    layout.sensor_y = rows.sensor_y;
    layout.lane_half_width = LV_MAX(20, rows.tool_scale * 3);
    layout.head = {glyph.left, glyph.top, glyph.right, glyph.bottom};
    return helix::ui::parallel_tap_at(point, layout);
}

static void filament_path_click_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    FilamentPathData* data = get_data(obj);
    if (!data)
        return;

    lv_point_t point;
    lv_indev_t* indev = lv_indev_active();
    lv_indev_get_point(indev, &point);

    lv_area_t obj_coords;
    lv_obj_get_coords(obj, &obj_coords);
    int32_t height = lv_area_get_height(&obj_coords);
    int32_t x_off = obj_coords.x1;
    int32_t y_off = obj_coords.y1;

    // For PARALLEL topology (tool changers), accept clicks on toolheads AND the
    // filament line/spool area (top half of canvas, above the sensor dots)
    if (data->topology == static_cast<int>(helix::PathTopology::PARALLEL) && data->slot_callback) {
        const helix::ui::ParallelTap tap = parallel_tap_for(obj, data, point);
        if (tap.target == helix::ui::ParallelTapTarget::Toolhead) {
            spdlog::debug("[FilamentPath] Toolhead {} clicked (parallel topology)", tap.slot);
            if (data->toolhead_callback) {
                data->toolhead_callback(tap.slot, data->toolhead_user_data);
            } else {
                data->slot_callback(tap.slot, data->slot_user_data);
            }
            return;
        }
        if (tap.target == helix::ui::ParallelTapTarget::Lane) {
            spdlog::debug("[FilamentPath] Spool {} clicked (parallel topology)", tap.slot);
            data->slot_callback(tap.slot, data->slot_user_data);
            return;
        }
    }

    // The lane whose own tap zone the point is in, if any: its column at the lanes' rows.
    int lane_tap = -1;
    const int32_t entry_y = y_off + (int32_t)(height * kEntryYRatio);
    const int32_t prep_y = y_off + (int32_t)(height * kPrepYRatio);
    if (data->slot_callback && point.y >= entry_y - kEntryHitMarginTop &&
        point.y <= prep_y + kEntryHitMarginBottom) {
        for (int i = 0; i < data->slot_count && lane_tap < 0; i++)
            if (abs(point.x - (x_off + get_slot_x(data, i, x_off))) < 20)
                lane_tap = i;
    }
    // A small widget takes a tap anywhere in its finger-sized target, except where that target
    // reaches past the widget as drawn into a lane's own tap zone: the lane keeps those.
    const auto widget_takes = [&](const lv_area_t& box, int32_t margin) {
        const lv_point_t now{x_off, y_off};
        if (!helix::ui::recorded_box_hit(point, box, data->hits.origin, now, margin,
                                         helix::ui::kPathFingerPx))
            return false;
        return lane_tap < 0 || helix::ui::recorded_box_hit(point, box, data->hits.origin, now, 0);
    };

    // The buffer's tension control, or the outlet band standing in for it. The renderer
    // records the drawn area in data->hits.buffer, valid only when drawn this pass.
    if (data->buffer_present && data->buffer_callback && data->hits.buffer_valid) {
        if (widget_takes(data->hits.buffer, 4)) {
            spdlog::debug("[FilamentPath] Buffer control clicked");
            data->buffer_callback(data->buffer_user_data);
            return;
        }
    }

#if HELIX_HAS_PATH_SENSORS
    // The "!" beside a sensor that contradicts the path opens the sensor readout.
    if (data->sensor_mark_callback && data->hits.sensor_mark_valid &&
        widget_takes(data->hits.sensor_mark, 4)) {
        spdlog::debug("[FilamentPath] Sensor conflict mark clicked");
        data->sensor_mark_callback(data->sensor_mark_user_data);
        return;
    }
#endif

    // An off-page chip pages to the units it stands for.
    for (int side = 0; side < 2 && data->offpage_callback; ++side) {
        if (data->hits.offpage_valid[side] && widget_takes(data->hits.offpage[side], 4)) {
            data->offpage_callback(side, data->offpage_user_data);
            return;
        }
    }

    // Check if the selector/hub box was clicked. The renderer records the exact
    // drawn box in data->hits.hub — the single source of
    // truth — so we never re-derive geometry that could drift from what's on
    // screen. hub_valid is set only when a box was actually drawn this pass
    // (LINEAR selector / HUB), so PARALLEL is naturally excluded.
    if (data->hub_callback && data->hits.hub_valid) {
        if (widget_takes(data->hits.hub, 4)) {
            spdlog::debug("[FilamentPath] Selector/hub box clicked");
            data->hub_callback(point, data->hub_user_data);
            return;
        }
    }

    // A head showing a strand no lane owns asks what that filament is: the toolhead callback
    // with no slot.
    if (data->toolhead_callback && helix::ui::fpath::toolhead_strand_fault(*data)) {
        lv_area_t head;
        if (ui_filament_path_canvas_get_toolhead_box(obj, &head)) {
            // Measured this tap, so the box needs no shift for a moved widget.
            if (helix::ui::recorded_box_hit(point, head, {x_off, y_off}, {x_off, y_off},
                                            helix::ui::kToolheadTapMarginPx)) {
                spdlog::debug("[FilamentPath] Faulted toolhead clicked");
                data->toolhead_callback(-1, data->toolhead_user_data);
                return;
            }
        }
    }

    // Check if bypass spool box was clicked (right side) — check before entry area.
    // The renderer records the exact hit region in data->hits.bypass;
    // bypass_valid is set only when the bypass section was
    // actually drawn (show_bypass), keeping the hit-test in lockstep
    // with visibility. The rect's half-extents already encode the original
    // full-extent bounds (sensor_r*3 / sensor_r*4), so read with margin 0.
    if (data->show_bypass && data->bypass_callback && data->hits.bypass_valid) {
        if (helix::ui::recorded_box_hit(point, data->hits.bypass, data->hits.origin, {x_off, y_off},
                                        0)) {
            spdlog::debug("[FilamentPath] Bypass spool box clicked");
            data->bypass_callback(data->bypass_user_data);
            return;
        }
    }

    if (lane_tap >= 0) {
        spdlog::debug("[FilamentPath] Slot {} clicked", lane_tap);
        data->slot_callback(lane_tap, data->slot_user_data);
    }
}

// A hold on a head opens that head's Colors row. A tool changer's heads each stand in their own
// column (the extruder of the lane it feeds); any other path has the one head, the active
// tool's. A hold that opens the colors is not also a tap on the head.
static void filament_path_long_press_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    FilamentPathData* data = get_data(obj);
    lv_indev_t* indev = lv_event_get_indev(e);
    if (!data || !indev)
        return;
    lv_point_t point;
    lv_indev_get_point(indev, &point);

    std::string extruder;
    bool on_head = false;
    if (data->topology == static_cast<int>(helix::PathTopology::PARALLEL)) {
        const helix::ui::ParallelTap tap = parallel_tap_for(obj, data, point);
        if (tap.target == helix::ui::ParallelTapTarget::Toolhead && tap.slot >= 0 &&
            tap.slot < FilamentPathData::kMaxSlots) {
            // A head whose extruder is unknown is not the active tool's.
            extruder = data->head_extruder[tap.slot];
            on_head = !extruder.empty();
        }
    } else if (data->topology == static_cast<int>(helix::PathTopology::MIXED)) {
        // Each direct lane has a head of its own; the hub lanes share one, the active tool's.
        const BaseGeometry g = compute_base_geometry(obj, data);
        const MixedFrame f = compute_mixed_frame(*data, g);
        const int32_t inlet = path_toolhead_inlet(f.toolhead_y, f.tool_scale).dx;
        const helix::ToolheadStyle style =
            helix::SettingsManager::instance().get_effective_toolhead_style();
        const auto on = [&](int32_t head_x) {
            return helix::ui::toolhead_hit(style, point, head_x + inlet, f.toolhead_y, f.tool_scale,
                                           helix::ui::kToolheadTapMarginPx);
        };
        const int slots = LV_MIN(data->slot_count, FilamentPathData::kMaxSlots);
        for (int i = 0; i < slots && !on_head; ++i) {
            if (!data->slot_is_hub_routed[i] && on(f.head_x[i])) {
                // A head whose extruder is unknown is not the active tool's.
                extruder = data->head_extruder[i];
                on_head = !extruder.empty();
                break;
            }
        }
        if (!on_head && f.hub_count > 0 && on(f.shared_head_x))
            on_head = true;
    } else {
        lv_area_t head, coords;
        lv_obj_get_coords(obj, &coords);
        on_head =
            ui_filament_path_canvas_get_toolhead_box(obj, &head) &&
            helix::ui::recorded_box_hit(point, head, {coords.x1, coords.y1}, {coords.x1, coords.y1},
                                        helix::ui::kToolheadTapMarginPx);
    }
    if (on_head && helix::settings::open_head_colors(extruder))
        helix::ui::end_press(e);
}

static void filament_path_delete_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    if (FilamentPathData* registered = s_registry.get(obj)) {
        // Stop any running animations before deleting
        std::unique_ptr<FilamentPathData> data(registered);
        if (data) {
            delete_all_animations(obj);
            // Cancel any pending canvas refresh + free draw buffers.
            layered_teardown(obj, data.get());
        }
        s_registry.take(obj);
        // data automatically freed when unique_ptr goes out of scope
    }
}

// Widget construction (shared by XML create and the programmatic API)

static lv_obj_t* create_widget(lv_obj_t* parent) {
    lv_obj_t* obj = lv_obj_create(parent);
    if (!obj)
        return nullptr;

    auto data_ptr = std::make_unique<FilamentPathData>();
    s_registry.set(obj, data_ptr.get());
    auto* data = data_ptr.release();

    refresh_theme_colors(data);
    load_theme_sizes(data);

    // Configure object
    lv_obj_set_size(obj, kDefaultWidth, kDefaultHeight);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, true);

    lv_obj_add_event_cb(obj, filament_path_draw_cb, LV_EVENT_DRAW_POST, nullptr);
    lv_obj_add_event_cb(obj, filament_path_click_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(obj, filament_path_long_press_cb, LV_EVENT_LONG_PRESSED, nullptr);
    lv_obj_add_event_cb(obj, filament_path_delete_cb, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(obj, layered_size_changed_cb, LV_EVENT_SIZE_CHANGED, nullptr);

    if (!layered_setup_canvases(obj, data)) {
        spdlog::error("[FilamentPath] Canvas setup failed — widget will be blank");
    }
    return obj;
}

// XML Widget Interface

static void* filament_path_xml_create(lv_xml_parser_state_t* state, const char** attrs) {
    LV_UNUSED(attrs);

    void* parent = lv_xml_state_get_parent(state);
    lv_obj_t* obj = create_widget(static_cast<lv_obj_t*>(parent));
    if (!obj)
        return nullptr;

    spdlog::debug("[FilamentPath] Created widget");
    return obj;
}

static void filament_path_motion_observer_cb(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    ui_filament_path_canvas_set_manual_motion(obj, lv_subject_get_int(subject));
}

static void filament_path_xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
    void* item = lv_xml_state_get_item(state);
    lv_obj_t* obj = static_cast<lv_obj_t*>(item);
    if (!obj)
        return;

    lv_xml_obj_apply(state, attrs);

    auto* data = get_data(obj);
    if (!data)
        return;

    bool needs_redraw = false;

    for (int i = 0; attrs[i]; i += 2) {
        const char* name = attrs[i];
        const char* value = attrs[i + 1];

        if (strcmp(name, "topology") == 0) {
            // Anything but linear is a hub.
            data->topology = strcmp(value, "linear") == 0 || strcmp(value, "0") == 0 ? 0 : 1;
            needs_redraw = true;
        } else if (strcmp(name, "slot_count") == 0) {
            data->slot_count = LV_CLAMP(1, atoi(value), FilamentPathData::kMaxSlots);
            needs_redraw = true;
        } else if (strcmp(name, "active_slot") == 0) {
            data->active_slot = atoi(value);
            needs_redraw = true;
        } else if (strcmp(name, "filament_segment") == 0) {
            data->filament_segment = LV_CLAMP(0, atoi(value), helix::kPathSegmentCount - 1);
            needs_redraw = true;
        } else if (strcmp(name, "error_segment") == 0) {
            data->error_segment = LV_CLAMP(0, atoi(value), helix::kPathSegmentCount - 1);
            needs_redraw = true;
        } else if (strcmp(name, "anim_progress") == 0) {
            data->anim.progress = LV_CLAMP(0, atoi(value), 100);
            needs_redraw = true;
        } else if (strcmp(name, "filament_color") == 0) {
            data->filament_color = strtoul(value, nullptr, 0);
            needs_redraw = true;
        } else if (strcmp(name, "bypass_active") == 0) {
            data->bypass_active = (strcmp(value, "true") == 0 || strcmp(value, "1") == 0);
            needs_redraw = true;
        } else if (strcmp(name, "show_bypass") == 0) {
            data->show_bypass = (strcmp(value, "true") == 0 || strcmp(value, "1") == 0);
            needs_redraw = true;
        }
    }

    if (needs_redraw) {
        layered_mark_dirty(obj);
    }

    // The manual Extrude / Retract the filament panel is running streams the
    // same chevrons a load/unload does.
    const char* motion_subject = lv_xml_get_value_of(attrs, "bind_motion");
    if (motion_subject && motion_subject[0] != '\0') {
        lv_subject_t* subject = lv_xml_get_subject(&state->scope, motion_subject);
        if (subject) {
            lv_subject_add_observer_obj(subject, filament_path_motion_observer_cb, obj, nullptr);
        } else {
            spdlog::debug("[FilamentPath] motion subject '{}' is not registered", motion_subject);
        }
    }
}

// Public API

void ui_filament_path_canvas_register(void) {
    lv_xml_register_widget("filament_path_canvas", filament_path_xml_create,
                           filament_path_xml_apply);
    spdlog::debug("[FilamentPath] Registered filament_path_canvas widget with XML system");
}

lv_obj_t* ui_filament_path_canvas_create(lv_obj_t* parent) {
    if (!parent) {
        spdlog::error("[FilamentPath] Cannot create: parent is null");
        return nullptr;
    }

    lv_obj_t* obj = create_widget(parent);
    if (!obj) {
        spdlog::error("[FilamentPath] Failed to create object");
        return nullptr;
    }

    spdlog::debug("[FilamentPath] Created widget programmatically");
    return obj;
}

void ui_filament_path_canvas_set_topology(lv_obj_t* obj, int topology) {
    auto* data = get_data(obj);
    if (!data || data->topology == topology)
        return;
    data->topology = topology;
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: one of the canvas's C-style setters
void ui_filament_path_canvas_set_port_block(lv_obj_t* obj, bool port_block) {
    auto* data = get_data(obj);
    if (!data || data->fixed_selector == port_block)
        return;
    data->fixed_selector = port_block;
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: one of the canvas C-style setters
void ui_filament_path_canvas_set_selector_rail(lv_obj_t* obj, const char* unit_id,
                                               const helix::ui::tray::RailFaceArt* art,
                                               bool has_carriage) {
    auto* data = get_data(obj);
#if defined(HELIX_PLATFORM_ESP32)
    // The firmware image carries no unit art.
    art = nullptr;
#endif
    if (!art)
        unit_id = nullptr;
    if (!data || (data->rail_art == art && data->rail_unit == unit_id &&
                  data->rail_carriage == has_carriage))
        return;
    data->rail_art = art;
    data->rail_unit = unit_id;
    data->rail_carriage = has_carriage;
    data->rail_art_failed = false;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_hub_on_toolhead(lv_obj_t* obj, bool on_toolhead) {
    auto* data = get_data(obj);
    if (!data || data->hub_on_toolhead == on_toolhead)
        return;
    data->hub_on_toolhead = on_toolhead;
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_feeds_toolhead(lv_obj_t* obj, bool feeds) {
    auto* data = get_data(obj);
    if (!data || data->feeds_toolhead == feeds)
        return;
    data->feeds_toolhead = feeds;
    spdlog::debug("[FilamentPath] Feeds toolhead: {}", feeds ? "yes" : "no");
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C getter API, beside its siblings
bool ui_filament_path_canvas_get_feeds_toolhead(lv_obj_t* obj) {
    const auto* data = get_data(obj);
    return !data || data->feeds_toolhead;
}

void ui_filament_path_canvas_set_slot_count(lv_obj_t* obj, int count) {
    auto* data = get_data(obj);
    if (!data)
        return;
    int clamped = LV_CLAMP(1, count, FilamentPathData::kMaxSlots);
    if (data->slot_count == clamped)
        return;
    data->slot_count = clamped;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_slot_overlap(lv_obj_t* obj, int32_t overlap) {
    auto* data = get_data(obj);
    if (!data)
        return;
    int32_t clamped = LV_MAX(overlap, 0);
    if (data->slot_overlap == clamped)
        return;
    data->slot_overlap = clamped;
    spdlog::trace("[FilamentPath] Slot overlap set to {}px", data->slot_overlap);
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_slot_width(lv_obj_t* obj, int32_t width) {
    auto* data = get_data(obj);
    if (!data)
        return;
    int32_t clamped = LV_MAX(width, 20); // Minimum 20px
    if (data->slot_width == clamped)
        return;
    data->slot_width = clamped;
    spdlog::trace("[FilamentPath] Slot width set to {}px", data->slot_width);
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C getter API, beside its siblings
lv_obj_t* ui_filament_path_canvas_get_slot_grid(lv_obj_t* obj) {
    auto* data = get_data(obj);
    return data ? data->slot_grid : nullptr;
}

void ui_filament_path_canvas_set_slot_grid(lv_obj_t* obj, lv_obj_t* slot_grid) {
    auto* data = get_data(obj);
    if (!data)
        return;

    const void* slots[FilamentPathData::kMaxSlots] = {};
    if (slot_grid) {
        const int n = LV_MIN((int)lv_obj_get_child_count(slot_grid), FilamentPathData::kMaxSlots);
        for (int i = 0; i < n; i++)
            slots[i] = lv_obj_get_child(slot_grid, i);
    }

    // The lanes are drawn from these slots' positions, so a different grid, or
    // different slots in it, needs a repaint even when nothing else changed.
    if (data->slot_grid == slot_grid && std::memcmp(data->slot_ids, slots, sizeof(slots)) == 0)
        return;

    data->slot_grid = slot_grid;
    std::memcpy(data->slot_ids, slots, sizeof(slots));
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_active_slot(lv_obj_t* obj, int slot) {
    auto* data = get_data(obj);
    if (!data || data->active_slot == slot)
        return;

    int old_slot = data->active_slot;
    data->active_slot = slot;

    // LINEAR topology: animate output_x sliding to new slot position
    if (data->topology == 0 && slot >= 0 && old_slot >= 0 && slot < data->slot_count &&
        old_slot < data->slot_count) {
        const BaseGeometry g = compute_base_geometry(obj, data);
        int32_t new_x = helix::ui::fpath::linear_exit_x(*data, g, slot);
        int32_t old_x = data->anim.output_x_current;
        if (old_x == 0)
            old_x = helix::ui::fpath::linear_exit_x(*data, g, old_slot);
        start_output_x_animation(obj, data, old_x, new_x);
    }

    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_working_slot(lv_obj_t* obj, int slot) {
    auto* data = get_data(obj);
    if (!data || data->working_slot == slot)
        return;
    data->working_slot = slot;
    // A queue of ejects moves on to the next lane without the action changing.
    if (slot >= 0 && data->anim.operation != AnimDirection::NONE)
        start_flow_animation(obj, data);
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_lane_motion(lv_obj_t* obj, int slot, int motion) {
    auto* data = get_data(obj);
    if (!data)
        return;
    const auto m = static_cast<helix::LaneMotion>(motion);
    const bool moves = slot >= 0 && m != helix::LaneMotion::None;
    set_lane_motion(obj, data, moves ? slot : -1, m == helix::LaneMotion::TowardUnit);
}

void ui_filament_path_canvas_set_filament_segment(lv_obj_t* obj, int segment) {
    auto* data = get_data(obj);
    if (!data)
        return;

    int new_segment = LV_CLAMP(0, segment, helix::kPathSegmentCount - 1);

    // When not in eject mode and the active slot has a prep sensor, clamp the
    // minimum displayed segment to LANE so the retract animation stops at the
    // lane sensor instead of overshooting past the slot/prep sensor. A PARALLEL
    // lane with no load sensor has nothing to retract to past its entry sensor,
    // so its entry reading stands.
    const bool entry_reading_stands =
        data->topology == static_cast<int>(helix::PathTopology::PARALLEL) &&
        data->active_slot >= 0 && data->active_slot < FilamentPathData::kMaxSlots &&
        data->slot_load_sensor[data->active_slot] == helix::ui::LoadSensorPlace::None;
    if (!data->eject_mode && !entry_reading_stands && data->active_slot >= 0 &&
        data->active_slot < FilamentPathData::kMaxSlots &&
        data->slot_has_prep_sensor[data->active_slot] && new_segment > 0 &&
        new_segment < static_cast<int>(helix::PathSegment::LANE)) {
        new_segment = static_cast<int>(helix::PathSegment::LANE);
    }

    int old_segment = data->filament_segment;

    if (new_segment == old_segment)
        return;

    // Start animation from old to new segment
    start_segment_animation(obj, data, old_segment, new_segment);
    data->filament_segment = new_segment;
    spdlog::debug("[FilamentPath] Segment changed: {} -> {} (animating)", old_segment, new_segment);

    // Stop flow animation when filament reaches a terminal position via a
    // single-step transition (normal operation). Big jumps (e.g., 0->7 initial
    // setup) are not real flow operations -- don't stop flow for those.
    if (data->anim.flow_active) {
        int step = std::abs(new_segment - old_segment);
        bool is_terminal = (new_segment == 0 || new_segment == helix::kPathSegmentCount - 1);
        if (is_terminal && step <= 2) {
            stop_flow_animation(obj, data);
        }
    }

    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_error_segment(lv_obj_t* obj, int segment) {
    auto* data = get_data(obj);
    if (!data)
        return;

    int new_error = LV_CLAMP(0, segment, helix::kPathSegmentCount - 1);
    int old_error = data->error_segment;

    if (new_error == old_error)
        return;

    data->error_segment = new_error;
    spdlog::debug("[FilamentPath] Error segment {} -> {}", old_error, new_error);
    sync_pulse(obj, data);
    layered_mark_dirty(obj);
}

#if HELIX_HAS_PATH_SENSORS
namespace helix::ui {

void filament_path_canvas_set_sensor_marks(lv_obj_t* obj, int slot,
                                           const helix::PathSensorMarks& in) {
    auto* data = get_data(obj);
    if (!data)
        return;
    const SlotSensorMarks marks{slot, in.disabled, in.conflict, in.homing};
    if (marks == data->sensor_marks)
        return;
    data->sensor_marks = marks;
    sync_pulse(obj, data);
    layered_mark_dirty(obj);
}

void filament_path_canvas_set_sensor_mark_callback(lv_obj_t* obj, filament_path_buffer_cb_t cb,
                                                   void* user_data) {
    auto* data = get_data(obj);
    if (data) {
        data->sensor_mark_callback = cb;
        data->sensor_mark_user_data = user_data;
    }
}

} // namespace helix::ui
#endif // HELIX_HAS_PATH_SENSORS

void ui_filament_path_canvas_set_anim_progress(lv_obj_t* obj, int progress) {
    auto* data = get_data(obj);
    if (!data)
        return;
    int clamped = LV_CLAMP(0, progress, 100);
    if (data->anim.progress == clamped)
        return;
    data->anim.progress = clamped;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_filament_color(lv_obj_t* obj, uint32_t color) {
    auto* data = get_data(obj);
    if (!data || data->filament_color == color)
        return;
    data->filament_color = color;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_refresh(lv_obj_t* obj) {
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_slot_callback(lv_obj_t* obj, filament_path_slot_cb_t cb,
                                               void* user_data) {
    auto* data = get_data(obj);
    if (data) {
        data->slot_callback = cb;
        data->slot_user_data = user_data;
    }
}

void helix::ui::filament_path_canvas_set_toolhead_callback(lv_obj_t* obj,
                                                           filament_path_slot_cb_t cb,
                                                           void* user_data) {
    auto* data = get_data(obj);
    if (data) {
        data->toolhead_callback = cb;
        data->toolhead_user_data = user_data;
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_hub_actions(lv_obj_t* obj, bool has_actions) {
    auto* data = get_data(obj);
    if (data && data->hub_has_actions != has_actions) {
        data->hub_has_actions = has_actions;
        layered_mark_dirty(obj);
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_offpage_callback(lv_obj_t* obj, offpage_callback_t cb,
                                                  void* user_data) {
    auto* data = get_data(obj);
    if (data) {
        data->offpage_callback = cb;
        data->offpage_user_data = user_data;
    }
}

void ui_filament_path_canvas_set_hub_callback(lv_obj_t* obj, hub_callback_t cb, void* user_data) {
    auto* data = get_data(obj);
    if (data) {
        data->hub_callback = cb;
        data->hub_user_data = user_data;
    }
}

void ui_filament_path_canvas_animate_segment(lv_obj_t* obj, int from_segment, int to_segment) {
    auto* data = get_data(obj);
    if (!data)
        return;

    int from = LV_CLAMP(0, from_segment, helix::kPathSegmentCount - 1);
    int to = LV_CLAMP(0, to_segment, helix::kPathSegmentCount - 1);

    if (from != to) {
        start_segment_animation(obj, data, from, to);
        data->filament_segment = to;
    }
}

bool ui_filament_path_canvas_is_animating(lv_obj_t* obj) {
    auto* data = get_data(obj);
    if (!data)
        return false;

    return data->anim.segment_active || data->anim.error_pulse_active || flow_visible(*data);
}

// NAMESPACE_OK: beside this widget's global C API
void ui_filament_path_canvas_set_manual_motion(lv_obj_t* obj, int motion) {
    auto* data = get_data(obj);
    if (!data)
        return;
    set_manual_motion(obj, data, helix::filament_motion_from_int(motion));
}

// NAMESPACE_OK: beside this widget's global C API
int ui_filament_path_canvas_get_manual_motion(lv_obj_t* obj) {
    auto* data = get_data(obj);
    return data ? static_cast<int>(data->anim.manual_motion) : 0;
}

// NAMESPACE_OK: beside this widget's global C API
void ui_filament_path_canvas_set_action(lv_obj_t* obj, int action) {
    auto* data = get_data(obj);
    if (!data)
        return;
    set_operation(obj, data, static_cast<helix::AmsAction>(action));
}

// NAMESPACE_OK: beside this widget's global C API
bool ui_filament_path_canvas_flow_reversed(lv_obj_t* obj) {
    auto* data = get_data(obj);
    return data && flow_reversed(*data);
}

void ui_filament_path_canvas_stop_animations(lv_obj_t* obj) {
    auto* data = get_data(obj);
    if (!data)
        return;

    stop_segment_animation(obj, data);
    stop_error_pulse(obj, data);
    set_manual_motion(obj, data, helix::FilamentMotion::Idle);
    stop_flow_animation(obj, data);
    stop_heat_pulse(obj, data);
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_slot_filament(lv_obj_t* obj, int slot_index, int segment,
                                               uint32_t color) {
    auto* data = get_data(obj);
    if (!data || slot_index < 0 || slot_index >= FilamentPathData::kMaxSlots)
        return;

    auto& state = data->slot_filament_states[slot_index];
    helix::PathSegment new_segment = static_cast<helix::PathSegment>(segment);

    if (state.segment != new_segment || state.color != color) {
        state.segment = new_segment;
        state.color = color;
        spdlog::trace("[FilamentPath] Slot {} filament: segment={}, color=0x{:06X}", slot_index,
                      segment, color);
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_slot_ink(lv_obj_t* obj, int slot_index, const char* colors_csv,
                                          const char* mode) {
    auto* data = get_data(obj);
    if (!data || slot_index < 0 || slot_index >= FilamentPathData::kMaxSlots)
        return;
    const helix::ui::FilamentInk ink =
        helix::ui::make_ink(colors_csv ? colors_csv : "", mode ? mode : "");
    if (data->slot_ink[slot_index] != ink) {
        data->slot_ink[slot_index] = ink;
        layered_mark_dirty(obj);
    }
}

int ui_filament_path_canvas_get_slot_filament(lv_obj_t* obj, int slot_index) {
    auto* data = get_data(obj);
    if (!data || slot_index < 0 || slot_index >= FilamentPathData::kMaxSlots)
        return static_cast<int>(helix::PathSegment::NONE);
    return static_cast<int>(data->slot_filament_states[slot_index].segment);
}

void ui_filament_path_canvas_set_slot_prep_sensor(lv_obj_t* obj, int slot, bool has_sensor) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots)
        return;
    if (data->slot_has_prep_sensor[slot] != has_sensor) {
        data->slot_has_prep_sensor[slot] = has_sensor;
        spdlog::trace("[FilamentPath] Slot {} prep sensor: {}", slot, has_sensor);
        layered_mark_dirty(obj);
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_lane_entry_rise(lv_obj_t* obj, int slot, int32_t rise) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots)
        return;
    rise = std::max<int32_t>(0, rise);
    if (data->lane_entry_rise[slot] != rise) {
        data->lane_entry_rise[slot] = rise;
        // A lane rising past the canvas's overhang widens it (layered_overhang()).
        lv_obj_refresh_ext_draw_size(obj);
        if (lv_obj_t* parent = lv_obj_get_parent(obj))
            lv_obj_refresh_ext_draw_size(parent);
        layered_mark_dirty(obj);
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_lane_band_drop(lv_obj_t* obj, int slot, int32_t drop) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots)
        return;
    drop = std::max<int32_t>(0, drop);
    if (data->lane_band_drop[slot] != drop) {
        data->lane_band_drop[slot] = drop;
        layered_mark_dirty(obj);
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_slot_load_sensor(lv_obj_t* obj, int slot,
                                                  helix::ui::LoadSensorPlace place) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots ||
        data->slot_load_sensor[slot] == place)
        return;
    data->slot_load_sensor[slot] = place;
    spdlog::trace("[FilamentPath] Slot {} load sensor: {}", slot, static_cast<int>(place));
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_slot_error(lv_obj_t* obj, int slot, bool has_error) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots)
        return;
    if (data->slot_has_error[slot] != has_error) {
        data->slot_has_error[slot] = has_error;
        spdlog::trace("[FilamentPath] Slot {} error: {}", slot, has_error);
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_slot_mapped_tool(lv_obj_t* obj, int slot, int tool) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots)
        return;
    if (data->mapped_tool[slot] != tool) {
        data->mapped_tool[slot] = tool;
        layered_mark_dirty(obj);
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_slot_upstream(lv_obj_t* obj, int slot, const char* caption) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots)
        return;
    char buf[FilamentPathData::kUpstreamCaptionBytes] = {};
    if (caption) {
        snprintf(buf, sizeof(buf), "%s", caption);
    }
    if (strcmp(data->slot_upstream_caption[slot], buf) != 0) {
        memcpy(data->slot_upstream_caption[slot], buf, sizeof(buf));
        layered_mark_dirty(obj);
    }
}

// NAMESPACE_OK: the widget's C getter API, beside its siblings
void ui_filament_path_canvas_get_slot_upstream(lv_obj_t* obj, int slot, char* out,
                                               size_t out_size) {
    if (out_size == 0) {
        return;
    }
    out[0] = '\0';
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots) {
        return;
    }
    snprintf(out, out_size, "%s", data->slot_upstream_caption[slot]);
}

// Declared in ui_filament_path_internal.h inside helix::ui::fpath; the
// ui_filament_path_canvas_* entry points around it are deliberately global.
namespace helix::ui::fpath {

int lane_badges(const FilamentPathData& data, lv_obj_t* out[FilamentPathData::kMaxSlots]) {
    int n = 0;
    if (!data.slot_grid)
        return 0;
    const int slots =
        LV_MIN((int)lv_obj_get_child_count(data.slot_grid), FilamentPathData::kMaxSlots);
    for (int i = 0; i < slots; i++) {
        if (lv_obj_t* badge = ui_ams_slot_get_status_badge(lv_obj_get_child(data.slot_grid, i)))
            out[n++] = badge;
    }
    return n;
}

void format_tool_badge_label(const FilamentPathData* data, int lane, int fallback_tool, char* out,
                             size_t out_size) {
    if (data && lane >= 0 && lane < FilamentPathData::kMaxSlots && data->head_badge[lane][0]) {
        snprintf(out, out_size, "%s", data->head_badge[lane]);
        return;
    }
    snprintf(out, out_size, "%s", helix::ui::tool_label(fallback_tool).c_str());
}

} // namespace helix::ui::fpath

void ui_filament_path_canvas_set_head_extruders(lv_obj_t* obj,
                                                const std::vector<std::string>& extruders) {
    auto* data = get_data(obj);
    if (!data)
        return;
    bool changed = false;
    for (int i = 0; i < FilamentPathData::kMaxSlots; ++i) {
        const std::string& next =
            i < static_cast<int>(extruders.size()) ? extruders[static_cast<size_t>(i)] : "";
        if (data->head_extruder[i] != next) {
            data->head_extruder[i] = next;
            changed = true;
        }
    }
    if (changed) {
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_head_badges(lv_obj_t* obj, const char* const* badges, int count) {
    auto* data = get_data(obj);
    if (!data)
        return;

    bool changed = false;
    for (int i = 0; i < FilamentPathData::kMaxSlots; ++i) {
        char next[FilamentPathData::kHeadBadgeBytes] = {};
        if (badges && i < count && badges[i])
            snprintf(next, sizeof(next), "%s", badges[i]);
        if (strcmp(next, data->head_badge[i]) != 0) {
            memcpy(data->head_badge[i], next, sizeof(next));
            changed = true;
        }
    }
    if (changed) {
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_get_head_extruder(lv_obj_t* obj, int slot, char* out,
                                               size_t out_size) {
    const auto* data = get_data(obj);
    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    if (data && slot >= 0 && slot < FilamentPathData::kMaxSlots)
        snprintf(out, out_size, "%s", data->head_extruder[slot].c_str());
}

void ui_filament_path_canvas_get_head_badge(lv_obj_t* obj, int slot, char* out, size_t out_size) {
    const auto* data = get_data(obj);
    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    if (data && slot >= 0 && slot < FilamentPathData::kMaxSlots)
        snprintf(out, out_size, "%s", data->head_badge[slot]);
}

void ui_filament_path_canvas_set_slot_hub_routed(lv_obj_t* obj, int slot, bool is_hub) {
    auto* data = get_data(obj);
    if (!data || slot < 0 || slot >= FilamentPathData::kMaxSlots)
        return;
    if (data->slot_is_hub_routed[slot] != is_hub) {
        data->slot_is_hub_routed[slot] = is_hub;
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_eject_mode(lv_obj_t* obj, bool eject) {
    auto* data = get_data(obj);
    if (!data)
        return;
    data->eject_mode = eject;
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_toolhead_sensor(lv_obj_t* obj, bool has_sensor, bool triggered) {
    auto* data = get_data(obj);
    if (!data ||
        (data->has_toolhead_sensor == has_sensor && data->toolhead_sensor_triggered == triggered))
        return;
    data->has_toolhead_sensor = has_sensor;
    data->toolhead_sensor_triggered = triggered;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_clear_slot_filaments(lv_obj_t* obj) {
    auto* data = get_data(obj);
    if (!data)
        return;

    bool changed = false;
    for (int i = 0; i < FilamentPathData::kMaxSlots; i++) {
        if (data->slot_filament_states[i].segment != helix::PathSegment::NONE) {
            data->slot_filament_states[i].segment = helix::PathSegment::NONE;
            data->slot_filament_states[i].color = 0x808080;
            changed = true;
        }
    }

    if (changed) {
        spdlog::trace("[FilamentPath] Cleared all slot filament states");
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_show_bypass(lv_obj_t* obj, bool show) {
    auto* data = get_data(obj);
    if (!data)
        return;

    if (data->show_bypass != show) {
        data->show_bypass = show;
        spdlog::debug("[FilamentPath] Show bypass: {}", show ? "yes" : "no");
        layered_mark_dirty(obj);
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_bypass_room(lv_obj_t* obj, bool keep) {
    auto* data = get_data(obj);
    if (!data || data->bypass_room == keep)
        return;
    data->bypass_room = keep;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_bypass_active(lv_obj_t* obj, bool active) {
    auto* data = get_data(obj);
    if (!data)
        return;

    if (data->bypass_active != active) {
        data->bypass_active = active;
        spdlog::debug("[FilamentPath] Bypass mode: {}", active ? "active" : "inactive");
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_bypass_callback(lv_obj_t* obj, filament_path_bypass_cb_t cb,
                                                 void* user_data) {
    auto* data = get_data(obj);
    if (data) {
        data->bypass_callback = cb;
        data->bypass_user_data = user_data;
    }
}

void ui_filament_path_canvas_set_buffer_callback(lv_obj_t* obj, filament_path_buffer_cb_t cb,
                                                 void* user_data) {
    auto* data = get_data(obj);
    if (data) {
        data->buffer_callback = cb;
        data->buffer_user_data = user_data;
    }
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_lane_entry(lv_obj_t* obj, int32_t offset_from_slot_grid) {
    auto* data = get_data(obj);
    if (!data || data->lane_entry_offset == offset_from_slot_grid)
        return;
    data->lane_entry_offset = offset_from_slot_grid;
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_bowden_move_ms(lv_obj_t* obj, int ms) {
    if (auto* data = get_data(obj))
        data->bowden_move_ms = ms;
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_bowden_fill(lv_obj_t* obj, int percent) {
    auto* data = get_data(obj);
    const int fill = percent < 0 ? -1 : LV_MIN(percent, 100);
    if (!data || data->bowden_fill == fill)
        return;
    data->bowden_fill = fill;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_hub_sensor(lv_obj_t* obj, bool has_sensor, bool triggered) {
    auto* data = get_data(obj);
    if (!data || (data->has_hub_sensor == has_sensor && data->hub_sensor_triggered == triggered))
        return;
    data->has_hub_sensor = has_sensor;
    data->hub_sensor_triggered = triggered;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_heat_active(lv_obj_t* obj, bool active) {
    auto* data = get_data(obj);
    if (!data)
        return;

    if (data->anim.heat_active != active) {
        data->anim.heat_active = active;

        if (active) {
            start_heat_pulse(obj, data);
            spdlog::debug("[FilamentPath] Heat glow: active");
        } else {
            stop_heat_pulse(obj, data);
            spdlog::debug("[FilamentPath] Heat glow: inactive");
        }

        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_buffer_fault_state(lv_obj_t* obj, int state) {
    auto* data = get_data(obj);
    if (!data)
        return;

    if (data->buffer_fault_state != state) {
        data->buffer_fault_state = state;
        spdlog::debug("[FilamentPath] Buffer fault state: {}", state);
        layered_mark_dirty(obj);
    }
}

void helix::ui::filament_path_canvas_release_buffer(lv_obj_t* obj) {
    if (auto* data = get_data(obj))
        layered_release_buffer(data);
}

int helix::ui::filament_path_canvas_buffer_fault_state(lv_obj_t* obj) {
    auto* data = get_data(obj);
    return data ? data->buffer_fault_state : 0;
}

void ui_filament_path_canvas_set_buffer_info(lv_obj_t* obj, bool present, int state,
                                             const char* label) {
    auto* data = get_data(obj);
    if (!data)
        return;

    state = LV_CLAMP(0, state, 2);
    if (!label)
        label = "BUF";
    if (data->buffer_present != present || data->buffer_state != state ||
        std::strcmp(data->buffer_label, label) != 0) {
        data->buffer_present = present;
        data->buffer_state = state;
        data->buffer_label = label;
        spdlog::debug("[FilamentPath] Buffer info: present={}, state={}, label={}", present, state,
                      label);
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_buffer_bias(lv_obj_t* obj, float bias) {
    auto* data = get_data(obj);
    if (data && data->buffer_bias != bias) {
        data->buffer_bias = bias;
        layered_mark_dirty(obj);
    }
}

void ui_filament_path_canvas_set_bypass_color(lv_obj_t* obj, uint32_t color) {
    auto* data = get_data(obj);
    if (!data || data->bypass_color == color)
        return;
    data->bypass_color = color;
    layered_mark_dirty(obj);
}

void ui_filament_path_canvas_set_bypass_has_spool(lv_obj_t* obj, bool has_spool) {
    auto* data = get_data(obj);
    if (!data || data->bypass_has_spool == has_spool)
        return;
    data->bypass_has_spool = has_spool;
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_offpage_units(lv_obj_t* obj, int before, bool before_drying,
                                               int after, bool after_drying) {
    auto* data = get_data(obj);
    if (!data)
        return;
    before = LV_MAX(0, before);
    after = LV_MAX(0, after);
    // A drying flag with nothing on that side has nothing to describe.
    before_drying = before_drying && before > 0;
    after_drying = after_drying && after > 0;
    if (data->offpage_before == before && data->offpage_after == after &&
        data->offpage_before_drying == before_drying && data->offpage_after_drying == after_drying)
        return;
    data->offpage_before = before;
    data->offpage_after = after;
    data->offpage_before_drying = before_drying;
    data->offpage_after_drying = after_drying;
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_view_scale(lv_obj_t* obj, const helix::ui::PathViewScale& scale) {
    auto* data = get_data(obj);
    if (!data)
        return;
    const ThemeCache before = data->theme;
    const int32_t hub_h = data->view_hub_h, cap_h = data->view_cap_h;
    const bool in_hub = data->buffer_in_hub;
    load_theme_sizes(data);
    data->view_hub_h = 0;
    data->view_cap_h = 0;
    data->view_unit = 0.0f;
    data->buffer_in_hub = false;
    if (scale.unit > 0.0f) {
        ThemeCache& theme = data->theme;
        theme.tube_gauge = scale.tube_gauge;
        theme.sensor_radius = scale.sensor_r;
        theme.extruder_scale = head_scale_within_height(scale.head_scale, kHeadUnits * scale.unit);
        theme.hub_width = scale.hub_min_w;
        data->view_hub_h = scale.hub_h;
        data->view_cap_h = scale.cap_h;
        data->view_unit = scale.unit;
        data->buffer_in_hub = scale.buffer_in_hub;
    }
    // The same scale again changes nothing, so it paints nothing.
    const ThemeCache& t = data->theme;
    if (t.tube_gauge != before.tube_gauge || t.sensor_radius != before.sensor_radius ||
        t.extruder_scale != before.extruder_scale || t.hub_width != before.hub_width ||
        data->view_hub_h != hub_h || data->view_cap_h != cap_h || data->buffer_in_hub != in_hub)
        layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_edge_reserve(lv_obj_t* obj, int32_t px, int32_t y_top,
                                              int32_t y_bottom) {
    auto* data = get_data(obj);
    px = LV_MAX(0, px);
    if (!data ||
        (data->edge_reserve == px && data->keepout_y0 == y_top && data->keepout_y1 == y_bottom))
        return;
    data->edge_reserve = px;
    data->keepout_y0 = y_top;
    data->keepout_y1 = y_bottom;
    layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C getter API, beside its siblings
bool ui_filament_path_canvas_get_toolhead_box(lv_obj_t* obj, lv_area_t* area_out) {
    auto* data = get_data(obj);
    if (!data || !area_out)
        return false;
    if (!is_linear_hub(*data) || !data->feeds_toolhead)
        return false;
    lv_obj_update_layout(obj);
    const BaseGeometry g = compute_base_geometry(obj, data);
    if (g.width <= 0 || g.height <= 0)
        return false;
    refresh_theme_colors(data);
    const LinearHubFrame f = compute_linear_hub_frame(*data, g);
    const helix::ui::GlyphBounds b = toolhead_glyph_bounds(f.head_x, f.nozzle_y, f.tool_scale);
    *area_out = {b.left, b.top, b.right, b.bottom};
    return true;
}

// NAMESPACE_OK: the widget's C setter API, beside its siblings
void ui_filament_path_canvas_set_art_sensors(lv_obj_t* obj, bool on, bool draws_prep,
                                             const bool* load_fault, int n) {
    auto* data = get_data(obj);
    if (!data)
        return;
    bool changed = data->art_sensors != on || data->art_draws_prep != draws_prep;
    data->art_sensors = on;
    data->art_draws_prep = draws_prep;
    for (int i = 0; i < FilamentPathData::kMaxSlots; ++i) {
        const bool fault = on && load_fault && i < n && load_fault[i];
        changed |= data->lane_load_fault[i] != fault;
        data->lane_load_fault[i] = fault;
    }
    if (changed)
        layered_mark_dirty(obj);
}

// NAMESPACE_OK: the widget's C getter API, beside its siblings
int32_t ui_filament_path_canvas_required_height(lv_obj_t* obj) {
    auto* data = get_data(obj);
    if (!data)
        return 0;
    if (data->topology == static_cast<int>(helix::PathTopology::PARALLEL) ||
        data->topology == static_cast<int>(helix::PathTopology::MIXED))
        return per_lane_required_height(*data, compute_base_geometry(obj, data));
    if (!is_linear_hub(*data) || !data->feeds_toolhead)
        return 0;
    // Sizes are read at creation; the colors do not enter into it.
    return linear_hub_required_height(*data, compute_base_geometry(obj, data));
}

// NAMESPACE_OK: the widget's C getter API, beside its siblings
bool ui_filament_path_canvas_get_lane_rows(lv_obj_t* obj, int slot, int32_t* start_out,
                                           int32_t* band_out) {
    auto* data = get_data(obj);
    if (!data || !is_linear_hub(*data))
        return false;
    lv_obj_update_layout(obj);
    const BaseGeometry g = compute_base_geometry(obj, data);
    if (g.width <= 0 || g.height <= 0)
        return false;
    refresh_theme_colors(data);
    const LinearHubFrame f = compute_linear_hub_frame(*data, g);
    if (start_out)
        *start_out = lane_start_y(*data, f, slot);
    if (band_out)
        *band_out = lane_band_y(*data, f, slot);
    return true;
}

// NAMESPACE_OK: the widget's C getter API, beside its siblings
namespace helix::ui {
namespace {
/// The hub or selector box as drawn, absolute; @p whole draws it as a spool beside the hub
/// leaves it, clipped by none.
bool hub_box_of(lv_obj_t* obj, bool whole, lv_area_t* area_out) {
    auto* data = get_data(obj);
    if (!data || !area_out)
        return false;
    if (!is_linear_hub(*data))
        return false;
    lv_obj_update_layout(obj);
    const BaseGeometry g = compute_base_geometry(obj, data);
    if (g.width <= 0 || g.height <= 0)
        return false;
    refresh_theme_colors(data);
    LinearHubFrame f = compute_linear_hub_frame(*data, g);
    f.bypass_beside_hub = f.bypass_beside_hub || whole;
    *area_out = hub_box_drawn_area(*data, g, f);
    return true;
}
} // namespace
} // namespace helix::ui

// NAMESPACE_OK: the widget's C getter API, beside its siblings
bool ui_filament_path_canvas_get_hub_box(lv_obj_t* obj, lv_area_t* area_out) {
    return helix::ui::hub_box_of(obj, /*whole=*/false, area_out);
}

namespace {
/// Where the bypass tube meets the trunk, absolute: the spool's x, and the row the path draws the
/// tube on (the frame's, which keeps it clear of the head; a share of the height where no
/// linear/hub frame lays the path out). False where the path lays out no bypass: none drawn, or
/// with @p count_room none whose room it keeps either.
bool bypass_merge_at(lv_obj_t* obj, bool count_room, int32_t* cx_out, int32_t* cy_out) {
    const FilamentPathData* data = get_data(obj);
    const bool laid_out = data && (count_room ? lays_out_bypass(*data) : data->show_bypass);
    if (!laid_out || (is_linear_hub(*data) && !data->feeds_toolhead))
        return false;
    lv_obj_update_layout(obj);
    lv_area_t obj_coords;
    lv_obj_get_coords(obj, &obj_coords);
    const int32_t width = lv_area_get_width(&obj_coords);
    const int32_t height = lv_area_get_height(&obj_coords);
    if (width <= 0 || height <= 0)
        return false;
    if (cx_out)
        *cx_out = bypass_spool_x(*data, obj_coords.x1, width);
    if (cy_out) {
        *cy_out =
            is_linear_hub(*data)
                ? compute_linear_hub_frame(*data, compute_base_geometry(obj, data)).bypass_merge_y
                : obj_coords.y1 + (int32_t)(height * kBypassMergeYRatio);
    }
    return true;
}
} // namespace

// NAMESPACE_OK: the widget's C getter API, beside its siblings
bool ui_filament_path_canvas_get_bypass_merge_pos(lv_obj_t* obj, int32_t* cx_out, int32_t* cy_out) {
    return bypass_merge_at(obj, /*count_room=*/false, cx_out, cy_out);
}

int32_t helix::ui::filament_path_tube_width(lv_obj_t* obj) {
    auto* data = get_data(obj);
    return data ? haloed_tube_width(data->theme.tube_gauge) : 0;
}

bool helix::ui::filament_path_get_hub_box_unclipped(lv_obj_t* obj, lv_area_t* area_out) {
    return hub_box_of(obj, /*whole=*/true, area_out);
}

bool helix::ui::filament_path_get_bypass_home(lv_obj_t* obj, int32_t* cx_out, int32_t* cy_out) {
    // A bypass whose room the path keeps has its home whether or not it is drawn.
    if (!bypass_merge_at(obj, /*count_room=*/true, nullptr, cy_out))
        return false;
    if (cx_out) {
        lv_area_t c;
        lv_obj_get_coords(obj, &c);
        *cx_out = c.x1 + (int32_t)(lv_area_get_width(&c) * kBypassXRatio);
    }
    return true;
}

void helix::ui::filament_path_set_bypass_spot(lv_obj_t* obj, int32_t cx, int32_t spool_size,
                                              bool side_entry, int32_t rim_x) {
    auto* data = get_data(obj);
    if (!side_entry)
        rim_x = -1;
    if (!data || (data->bypass_spool_cx == cx && data->bypass_spool_size == spool_size &&
                  data->bypass_side_entry == side_entry && data->bypass_rim_x == rim_x))
        return;
    data->bypass_spool_cx = cx;
    data->bypass_spool_size = spool_size;
    data->bypass_side_entry = side_entry;
    data->bypass_rim_x = rim_x;
    layered_mark_dirty(obj);
}
