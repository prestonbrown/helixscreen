// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_system_path_canvas.h"

#include "ui_filament_path_canvas.h"
#include "ui_filament_path_plan.h"
#include "ui_fonts.h"
#include "ui_settings_toolhead.h"
#include "ui_system_path_plan.h"
#include "ui_toolhead_badge.h"
#include "ui_utils.h"

#include "clog_meter_geometry.h"
#include "display_numbering.h"
#include "filament_tube_stroker.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "helix/ui/text_metrics.h"
#include "hub_buffer_meter.h"
#include "lvgl/lvgl.h"
#include "nozzle_renderer_dispatch.h"
#include "theme_manager.h"
#include "widget_data_registry.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>

using namespace helix::ui::syspath;
namespace fpath = helix::ui::fpath;

// Default dimensions
static constexpr int32_t kDefaultWidth = 300;
static constexpr int32_t kDefaultHeight = 150;

// Registry of widget data
static helix::WidgetDataRegistry<SystemPathData> s_registry;

static SystemPathData* get_data(lv_obj_t* obj) {
    return s_registry.get(obj);
}

const SystemPathData* helix::ui::syspath::system_path_data(lv_obj_t* obj) {
    return get_data(obj);
}

// Theme colors are read on every draw, so a theme or dark-mode switch repaints
// the live canvas in the new colors.
static void load_theme_colors(SystemPathData* data) {
    bool dark_mode = theme_manager_is_dark_mode();

    // Try theme-specific tokens first, fall back to standard tokens if they resolve to black
    data->color_idle =
        theme_manager_get_color(dark_mode ? "filament_idle_dark" : "filament_idle_light");
    if (data->color_idle.red == 0 && data->color_idle.green == 0 && data->color_idle.blue == 0) {
        data->color_idle = theme_manager_get_color("text_muted");
    }

    data->color_hub_bg =
        theme_manager_get_color(dark_mode ? "filament_hub_bg_dark" : "filament_hub_bg_light");
    if (data->color_hub_bg.red == 0 && data->color_hub_bg.green == 0 &&
        data->color_hub_bg.blue == 0) {
        data->color_hub_bg = theme_manager_get_color("card_bg");
    }

    data->color_hub_border = theme_manager_get_color(dark_mode ? "filament_hub_border_dark"
                                                               : "filament_hub_border_light");
    if (data->color_hub_border.red == 0 && data->color_hub_border.green == 0 &&
        data->color_hub_border.blue == 0) {
        data->color_hub_border = theme_manager_get_color("border");
    }

    data->color_text = theme_manager_get_color("text");
    data->color_error = theme_manager_get_color("filament_error");
    data->color_bg = theme_manager_get_color("card_bg");
    data->color_accent = helix::ui::tube_accent();
    data->color_success = theme_manager_get_color("success");
    data->color_warning = theme_manager_get_color("warning");
    data->toolhead_style = helix::SettingsManager::instance().get_effective_toolhead_style();
}

// Sizes and the label font are bound to the breakpoint, not the theme, so they
// are read once per widget.
static void load_theme_sizes(SystemPathData* data) {
    int32_t space_xs = theme_manager_get_spacing("space_xs");
    int32_t space_md = theme_manager_get_spacing("space_md");
    data->tube_gauge = fpath::tube_gauge_for_spacing(space_xs);
    data->sensor_radius = LV_MAX(4, space_xs);
    data->hub_width = LV_MAX(70, space_md * 6);
    data->hub_height = LV_MAX(24, space_md * 2);
    data->border_radius = LV_MAX(4, space_xs);
    data->extruder_scale = LV_MAX(8, space_md);
    data->space_md = space_md;
    data->space_xs = space_xs;

    const char* font_name = lv_xml_get_const(nullptr, "font_small");
    data->label_font = font_name ? lv_xml_get_font(nullptr, font_name) : &noto_sans_12;
    data->label_line_h = data->label_font ? lv_font_get_line_height(data->label_font) : 0;
}

// Drawing Helpers

namespace {
// A buffer shown in a box: where it sits on its travel and whether it is faulted.
struct BoxMeter {
    float position = 0.0f;
    int fault = 0; // severity: -1 untinted, 0 neutral, 1 warning, 2 danger
};
} // namespace

// A box on the path: a hub with its label, and the buffer's meter at its right end when the box
// carries one. A box too narrow for both keeps the meter; one too short for a line of text
// (@p labeled false) draws no label.
static void draw_path_box(lv_layer_t* layer, const SystemPathData* data, int32_t cx, int32_t cy,
                          int32_t width, int32_t height, lv_color_t bg, const char* label,
                          bool labeled, const BoxMeter* meter) {
    const lv_area_t box = {cx - width / 2, cy - height / 2, cx + width / 2, cy + height / 2};
    lv_draw_fill_dsc_t fill_dsc;
    lv_draw_fill_dsc_init(&fill_dsc);
    fill_dsc.color = bg;
    fill_dsc.radius = data->border_radius;
    lv_draw_fill(layer, &fill_dsc, &box);

    lv_draw_border_dsc_t border_dsc;
    lv_draw_border_dsc_init(&border_dsc);
    border_dsc.color = data->color_hub_border;
    border_dsc.width = 2;
    border_dsc.radius = data->border_radius;
    lv_draw_border(layer, &border_dsc, &box);

    const lv_font_t* font = data->label_font;
    const bool has_label = labeled && label && label[0] && font;
    const int32_t label_w =
        has_label ? helix::ui::text_width(label, font, 0) + 2 * data->space_xs : 0;
    lv_area_t label_area = box;
    if (meter) {
        const int32_t slot_w = helix::ui::buffer_meter_slot_width(height);
        const bool side_by_side = has_label && label_w + slot_w <= width;
        lv_area_t slot = box;
        if (side_by_side) {
            slot.x1 = box.x2 - slot_w;
            label_area.x2 = slot.x1;
        }
        helix::ui::draw_buffer_meter(layer, slot, meter->position, meter->fault,
                                     {data->color_bg, data->color_hub_border, data->color_text,
                                      data->color_error, data->color_accent, data->color_warning,
                                      data->color_success});
        if (!side_by_side)
            return;
    }
    if (!has_label)
        return;
    lv_draw_label_dsc_t label_dsc;
    lv_draw_label_dsc_init(&label_dsc);
    label_dsc.color = data->color_text;
    label_dsc.font = font;
    label_dsc.align = LV_TEXT_ALIGN_CENTER;
    label_dsc.text = label;
    label_dsc.text_local = 1;
    const int32_t font_h = lv_font_get_line_height(font);
    const lv_area_t text_area = {label_area.x1, cy - font_h / 2, label_area.x2, cy + font_h / 2};
    lv_draw_label(layer, &label_dsc, &text_area);
}

// A junction's hub box: hub_label() ("H" when the box is narrow), with the buffer's meter when the
// hub carries the buffer.
static void draw_junction_box(lv_layer_t* layer, const SystemPathData* data, int32_t cx, int32_t cy,
                              int32_t w, int32_t h, lv_color_t bg, bool short_label, bool labeled,
                              const BoxMeter* meter) {
    draw_path_box(layer, data, cx, cy, w, h, bg, short_label ? "H" : hub_label(), labeled, meter);
}

// A buffer on a route with no hub to carry it: a box holding only its meter.
static void draw_buffer_box(lv_layer_t* layer, const SystemPathData* data, int32_t cx, int32_t cy,
                            int32_t w, int32_t h, const BoxMeter& meter) {
    draw_path_box(layer, data, cx, cy, w, h, data->color_hub_bg, nullptr, false, &meter);
}

// The single-toolhead layout's buffer, halfway down the trunk.
static void draw_trunk_buffer(lv_layer_t* layer, const SystemPathData* data, const SysLayout& L) {
    const TrunkBuffer b = trunk_buffer(*data, L);
    draw_buffer_box(layer, data, L.center_x, b.y, data->hub_width * 2 / 3, b.h,
                    {data->buffer_position, data->buffer_fault});
}

// Draw
// system_path_draw_cb plans every tube and sensor band (plan_overview), paints
// them with the detail views' painter, then draws the boxes, the box-edge
// bands, the toolheads and their badges on top.

// Status text centered along the bottom edge (multi-tool layout).
static void draw_status_centered(lv_layer_t* layer, SystemPathData* data, const SysLayout& L) {
    if (!data->status_text[0] || !data->label_font)
        return;
    lv_draw_label_dsc_t status_dsc;
    lv_draw_label_dsc_init(&status_dsc);
    status_dsc.color = data->color_text;
    status_dsc.font = data->label_font;
    status_dsc.align = LV_TEXT_ALIGN_CENTER;
    status_dsc.text = data->status_text;

    int32_t font_h = lv_font_get_line_height(data->label_font);
    int32_t status_y = L.y_off + L.height - font_h - 2;
    lv_area_t status_area = {L.x_off + 4, status_y, L.x_off + L.width - 4, status_y + font_h};
    lv_draw_label(layer, &status_dsc, &status_area);
}

// Status text right-aligned beside the nozzle (single-tool layout).
static void draw_status_beside_nozzle(lv_layer_t* layer, SystemPathData* data, const SysLayout& L) {
    if (!data->status_text[0] || !data->label_font)
        return;
    lv_draw_label_dsc_t status_dsc;
    lv_draw_label_dsc_init(&status_dsc);
    status_dsc.color = data->color_text;
    status_dsc.font = data->label_font;
    status_dsc.align = LV_TEXT_ALIGN_RIGHT;
    status_dsc.text = data->status_text;

    int32_t font_h = lv_font_get_line_height(data->label_font);
    int32_t label_right = L.center_x - data->extruder_scale * 3;
    int32_t label_left = L.x_off + 4;
    lv_area_t status_area = {label_left, L.nozzle_y - font_h / 2, label_right,
                             L.nozzle_y + font_h / 2};
    lv_draw_label(layer, &status_dsc, &status_area);
}

// Multi-tool boxes: each junction's hub, and the buffer on a lone route.
static void draw_mini_hubs(lv_layer_t* layer, const SystemPathData* data,
                           const OverviewBoxes& boxes) {
    for (const HubInfo& hi : boxes.hubs) {
        const bool has_buffer = hi.buffer_unit >= 0 && hi.buffer_unit < SystemPathData::kMaxUnits;
        const BoxMeter meter = has_buffer ? BoxMeter{data->unit_buffer_position[hi.buffer_unit],
                                                     data->unit_buffer_fault[hi.buffer_unit]}
                                          : BoxMeter{};
        if (hi.valid) {
            draw_junction_box(layer, data, hi.hub_x, hi.mini_hub_y, hi.mini_hub_w, hi.mini_hub_h,
                              hi.hub_bg_color, hi.short_label, hi.labeled,
                              hi.buffer_in_hub && has_buffer ? &meter : nullptr);
        }
        if (hi.buffer_h > 0 && has_buffer)
            draw_buffer_box(layer, data, hi.hub_x, hi.buffer_y, hi.buffer_w, hi.buffer_h, meter);
    }
}

// Tool nozzles along the bottom row, then each one's badge under it.
static void draw_tool_row(lv_layer_t* layer, SystemPathData* data, const SysLayout& L) {
    const int32_t small_scale = L.tool_scale;
    const lv_color_t active = lv_color_hex(data->active_color);
    const int tools = LV_MIN(data->total_tools, SystemPathData::kMaxTools);
    for (int t = 0; t < tools; ++t) {
        int32_t tool_x = calc_tool_x(t, data->total_tools, L.x_off, L.width);
        bool is_active_tool = (t == data->active_tool) && data->filament_loaded;
        const int32_t head_x =
            tool_x + helix::ui::toolhead_inlet(data->toolhead_style, L.tools_y, small_scale).dx;
        draw_nozzle_for_style(layer, head_x, L.tools_y,
                              is_active_tool ? std::optional(active) : std::nullopt, small_scale,
                              LV_OPA_COVER, data->tool_extruders[t]);
    }
    const helix::ui::ToolBadgeLook look = helix::ui::tool_badge_look();
    for (int t = 0; t < tools; ++t) {
        int32_t tool_x = calc_tool_x(t, data->total_tools, L.x_off, L.width);
        helix::ui::draw_toolhead_badge(
            layer, look,
            helix::ui::toolhead_bounds(
                data->toolhead_style,
                tool_x + helix::ui::toolhead_inlet(data->toolhead_style, L.tools_y, small_scale).dx,
                L.tools_y, small_scale),
            data->tool_labels[t], helix::ui::kToolRowBadgeCorner);
    }
}

// The single nozzle, badged with its virtual tool.
static void draw_single_nozzle(lv_layer_t* layer, SystemPathData* data, const SysLayout& L) {
    const bool unit_active = data->active_unit >= 0 && data->filament_loaded;
    const bool bp_active = data->bypass_active && data->filament_loaded;
    const lv_color_t noz_color =
        bp_active ? lv_color_hex(data->bypass_color) : lv_color_hex(data->active_color);
    const int32_t head_x =
        L.center_x + helix::ui::toolhead_inlet(data->toolhead_style, L.nozzle_y, L.head_scale).dx;
    draw_nozzle_for_style(layer, head_x, L.nozzle_y,
                          (unit_active || bp_active) ? std::optional(noz_color) : std::nullopt,
                          L.head_scale);

    // Only when multiple slots feed one toolhead
    if (data->total_tools <= 1 && data->current_tool >= 0) {
        helix::ui::draw_toolhead_badge(
            layer, helix::ui::tool_badge_look(),
            helix::ui::toolhead_bounds(data->toolhead_style, head_x, L.nozzle_y, L.head_scale),
            data->current_tool_label);
    }
}

// The "+N units" chip over the tubes of the units scrolled off one edge: a pill
// in the off-page chip's style on the detail page, laid over where their tubes
// enter so they read as coming from off-screen.
static void draw_parked_chips(lv_layer_t* layer, SystemPathData* data, const SysLayout& L,
                              const OverviewBoxes& boxes, const lv_area_t& obj_coords) {
    for (int side = 0; side < 2; ++side) {
        data->parked_chip_drawn[side] = false;
        const ParkedChip& p = boxes.parked[side];
        const lv_font_t* font = data->label_font;
        if (!p.present || p.units <= 0 || !font)
            continue;
        // "+9 units" where it fits clear of the visible cards' stems, "+9" where it
        // does not; flush to the edge it stands for.
        const int32_t pad = data->space_xs * 2;
        const int32_t h = data->label_line_h + 2 * data->space_xs;
        const int32_t lo = LV_MAX(L.x_off, p.room_lo);
        const int32_t hi = LV_MIN(L.x_off + L.width - 1, p.room_hi);
        const int32_t room = hi - lo + 1;
        const int32_t span = p.stem_hi - p.stem_lo + 2 * pad;
        const auto width_of = [&](const std::string& t) {
            return LV_MAX(helix::ui::text_width(t.c_str(), font, 0) + 2 * pad, span);
        };
        const std::string text = fpath::offpage_chip_text(
            p.units, [&](const std::string& t) { return width_of(t) <= room; });
        const int32_t w = width_of(text);
        const int32_t x1 = side > 0 ? LV_MAX(lo, hi - w + 1) : lo;
        const int32_t y1 = LV_MAX(obj_coords.y1, L.entry_y - data->space_xs);
        const lv_area_t chip = {x1, y1, x1 + w - 1, y1 + h - 1};
        fpath::draw_count_pill(layer, chip,
                               {data->color_hub_bg, data->color_hub_border, data->color_text, font,
                                data->label_line_h},
                               text.c_str(), LV_TEXT_ALIGN_CENTER, chip.x1, chip.x2);

        data->parked_chip_area[side] = {chip.x1 - obj_coords.x1, chip.y1 - obj_coords.y1,
                                        chip.x2 - obj_coords.x1, chip.y2 - obj_coords.y1};
        data->parked_chip_drawn[side] = true;
    }
}

// A tap on a "+N units" chip, or within a finger's reach of it, pages the card
// row toward the units it stands for.
static void system_path_click_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    SystemPathData* data = get_data(obj);
    lv_indev_t* indev = lv_indev_active();
    if (!data || !data->parked_chip_cb || !indev)
        return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    for (int side = 0; side < 2; ++side) {
        // The chip's area is kept relative to the widget, so it moves with it.
        if (data->parked_chip_drawn[side] &&
            helix::ui::recorded_box_hit(p, data->parked_chip_area[side], {0, 0},
                                        {coords.x1, coords.y1}, data->space_md,
                                        helix::ui::kPathFingerPx)) {
            data->parked_chip_cb(side, data->parked_chip_user_data);
            return;
        }
    }
}

// A hold on a head opens that head's Colors row. The tool row's heads each name their extruder;
// the single nozzle is the active tool's. A hold that opens the colors is not also a tap.
static void system_path_long_press_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    SystemPathData* data = get_data(obj);
    lv_indev_t* indev = lv_event_get_indev(e);
    if (!data || !indev || data->unit_count <= 0)
        return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    const SysLayout L = compute_sys_layout(*data, coords);

    std::string extruder;
    bool on_head = false;
    if (L.multi_tool) {
        const int tools = LV_MIN(data->total_tools, SystemPathData::kMaxTools);
        for (int t = 0; t < tools && !on_head; ++t) {
            const int32_t head_x =
                calc_tool_x(t, data->total_tools, L.x_off, L.width) +
                helix::ui::toolhead_inlet(data->toolhead_style, L.tools_y, L.tool_scale).dx;
            if (helix::ui::toolhead_hit(data->toolhead_style, p, head_x, L.tools_y, L.tool_scale,
                                        helix::ui::kToolheadTapMarginPx)) {
                // A head whose extruder is unknown is not the active tool's.
                extruder = data->tool_extruders[t];
                on_head = !extruder.empty();
                break;
            }
        }
    } else {
        const int32_t head_x =
            L.center_x +
            helix::ui::toolhead_inlet(data->toolhead_style, L.nozzle_y, L.head_scale).dx;
        on_head = helix::ui::toolhead_hit(data->toolhead_style, p, head_x, L.nozzle_y, L.head_scale,
                                          helix::ui::kToolheadTapMarginPx);
    }
    if (on_head && helix::settings::open_head_colors(extruder))
        helix::ui::end_press(e);
}

static void system_path_draw_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    SystemPathData* data = get_data(obj);
    if (!data)
        return;

    if (data->unit_count <= 0) {
        spdlog::trace("[SystemPath] No units to draw");
        return;
    }
    load_theme_colors(data);

    lv_area_t obj_coords;
    lv_obj_get_coords(obj, &obj_coords);
    const SysLayout L = compute_sys_layout(*data, obj_coords);

    PathPlan& plan = fpath::plan_scratch();
    OverviewBoxes boxes;
    plan_overview(*data, L, plan, boxes);
    const fpath::TubePalette pal = overview_palette(*data);
    // Heads first: each tube is painted over its head, down to the inlet.
    if (L.multi_tool)
        draw_tool_row(layer, data, L);
    else
        draw_single_nozzle(layer, data, L);
    fpath::paint_tubes(layer, plan, pal);

    draw_parked_chips(layer, data, L, boxes, obj_coords);
    if (L.multi_tool) {
        draw_mini_hubs(layer, data, boxes);
        fpath::paint_box_bands(layer, plan, pal);
        draw_status_centered(layer, data, L);
    } else {
        if (boxes.combiner) {
            const BoxMeter meter{data->buffer_position, data->buffer_fault};
            const int32_t w =
                LV_MAX(data->hub_width, junction_label_w(*data, L.hub_h, boxes.combiner_buffer));
            draw_junction_box(layer, data, L.center_x, L.hub_y, w, L.hub_h, boxes.combiner_bg,
                              false, boxes.combiner_labeled,
                              boxes.combiner_buffer ? &meter : nullptr);
        }
        if (data->has_buffer && !boxes.combiner_buffer)
            draw_trunk_buffer(layer, data, L);
        fpath::paint_box_bands(layer, plan, pal);
        draw_status_beside_nozzle(layer, data, L);
    }

    spdlog::trace("[SystemPath] Draw: units={}, active={}, loaded={}, tools={}, active_tool={}, "
                  "current_tool={}, bypass={}(active={}), routes={}, bands={}",
                  data->unit_count, data->active_unit, data->filament_loaded, data->total_tools,
                  data->active_tool, data->current_tool, data->has_bypass, data->bypass_active,
                  plan.route_count, plan.band_count);
}

// Event Handlers

// Bypass spool clicks are handled by the BypassSpoolWidgets overlay the panel
// places on top of this canvas — see ui_bypass_spool_widget.h.

static void system_path_delete_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    if (SystemPathData* registered = s_registry.take(obj)) {
        std::unique_ptr<SystemPathData> data(registered);
        // data automatically freed when unique_ptr goes out of scope
    }
}

// XML Widget Interface

static void* system_path_xml_create(lv_xml_parser_state_t* state, const char** attrs) {
    LV_UNUSED(attrs);

    void* parent = lv_xml_state_get_parent(state);
    lv_obj_t* obj = lv_obj_create(static_cast<lv_obj_t*>(parent));
    if (!obj)
        return nullptr;

    auto data_ptr = std::make_unique<SystemPathData>();
    s_registry.set(obj, data_ptr.get());
    auto* data = data_ptr.release();

    load_theme_colors(data);
    load_theme_sizes(data);

    // Configure object
    lv_obj_set_size(obj, kDefaultWidth, kDefaultHeight);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, true);

    lv_obj_add_event_cb(obj, system_path_draw_cb, LV_EVENT_DRAW_POST, nullptr);
    lv_obj_add_event_cb(obj, system_path_delete_cb, LV_EVENT_DELETE, nullptr);
    // The canvas takes taps only for its "+N units" chips; bypass taps land on the
    // BypassSpoolWidgets overlay the panel places on top.
    lv_obj_add_event_cb(obj, system_path_click_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(obj, system_path_long_press_cb, LV_EVENT_LONG_PRESSED, nullptr);

    spdlog::debug("[SystemPath] Created widget via XML");
    return obj;
}

static void system_path_xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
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

        if (strcmp(name, "unit_count") == 0) {
            data->unit_count = LV_CLAMP(0, atoi(value), SystemPathData::kMaxUnits);
            needs_redraw = true;
        } else if (strcmp(name, "active_unit") == 0) {
            data->active_unit = atoi(value);
            needs_redraw = true;
        } else if (strcmp(name, "active_color") == 0) {
            data->active_color = strtoul(value, nullptr, 0);
            needs_redraw = true;
        } else if (strcmp(name, "filament_loaded") == 0) {
            data->filament_loaded = (strcmp(value, "true") == 0 || strcmp(value, "1") == 0);
            needs_redraw = true;
        }
    }

    if (needs_redraw) {
        lv_obj_invalidate(obj);
    }
}

// Public API

void ui_system_path_canvas_register(void) {
    lv_xml_register_widget("system_path_canvas", system_path_xml_create, system_path_xml_apply);
    spdlog::info("[SystemPath] Registered system_path_canvas widget with XML system");
}

lv_obj_t* ui_system_path_canvas_create(lv_obj_t* parent) {
    if (!parent) {
        spdlog::error("[SystemPath] Cannot create: parent is null");
        return nullptr;
    }

    lv_obj_t* obj = lv_obj_create(parent);
    if (!obj) {
        spdlog::error("[SystemPath] Failed to create object");
        return nullptr;
    }

    auto data_ptr = std::make_unique<SystemPathData>();
    s_registry.set(obj, data_ptr.get());
    auto* data = data_ptr.release();

    load_theme_colors(data);
    load_theme_sizes(data);

    // Configure object
    lv_obj_set_size(obj, kDefaultWidth, kDefaultHeight);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, true);

    lv_obj_add_event_cb(obj, system_path_draw_cb, LV_EVENT_DRAW_POST, nullptr);
    lv_obj_add_event_cb(obj, system_path_delete_cb, LV_EVENT_DELETE, nullptr);
    // The canvas takes taps only for its "+N units" chips; bypass taps land on the
    // BypassSpoolWidgets overlay the panel places on top.
    lv_obj_add_event_cb(obj, system_path_click_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(obj, system_path_long_press_cb, LV_EVENT_LONG_PRESSED, nullptr);

    spdlog::debug("[SystemPath] Created widget programmatically");
    return obj;
}

void ui_system_path_canvas_set_unit_count(lv_obj_t* obj, int count) {
    auto* data = get_data(obj);
    if (!data)
        return;
    int clamped = LV_CLAMP(0, count, SystemPathData::kMaxUnits);
    if (data->unit_count == clamped)
        return;
    data->unit_count = clamped;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_unit_x(lv_obj_t* obj, int unit_index, int32_t center_x) {
    auto* data = get_data(obj);
    if (!data || unit_index < 0 || unit_index >= SystemPathData::kMaxUnits)
        return;
    if (data->unit_x_positions[unit_index] == center_x)
        return;
    data->unit_x_positions[unit_index] = center_x;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_active_unit(lv_obj_t* obj, int unit_index) {
    auto* data = get_data(obj);
    if (!data || data->active_unit == unit_index)
        return;
    data->active_unit = unit_index;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_active_color(lv_obj_t* obj, uint32_t color) {
    auto* data = get_data(obj);
    if (!data || data->active_color == color)
        return;
    data->active_color = color;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_filament_loaded(lv_obj_t* obj, bool loaded) {
    auto* data = get_data(obj);
    if (!data || data->filament_loaded == loaded)
        return;
    data->filament_loaded = loaded;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_status_text(lv_obj_t* obj, const char* text) {
    auto* data = get_data(obj);
    if (!data)
        return;
    const char* new_text = text ? text : "";
    if (strcmp(data->status_text, new_text) == 0)
        return;
    snprintf(data->status_text, sizeof(data->status_text), "%s", new_text);
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_bypass(lv_obj_t* obj, bool has_bypass, bool bypass_active,
                                      uint32_t bypass_color) {
    auto* data = get_data(obj);
    if (!data)
        return;
    if (data->has_bypass == has_bypass && data->bypass_active == bypass_active &&
        data->bypass_color == bypass_color)
        return;
    data->has_bypass = has_bypass;
    data->bypass_active = bypass_active;
    data->bypass_color = bypass_color;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_unit_hub_sensor(lv_obj_t* obj, int unit_index, bool has_sensor,
                                               bool triggered) {
    auto* data = get_data(obj);
    if (!data || unit_index < 0 || unit_index >= SystemPathData::kMaxUnits)
        return;
    if (data->unit_has_hub_sensor[unit_index] == has_sensor &&
        data->unit_hub_triggered[unit_index] == triggered)
        return;
    data->unit_has_hub_sensor[unit_index] = has_sensor;
    data->unit_hub_triggered[unit_index] = triggered;
    lv_obj_invalidate(obj);
}

namespace helix::ui {
void ui_system_path_canvas_set_buffer(lv_obj_t* obj, bool present, int fault, float position) {
    auto* data = get_data(obj);
    if (!data)
        return;
    if (data->has_buffer == present && data->buffer_fault == fault &&
        data->buffer_position == position)
        return;
    data->has_buffer = present;
    data->buffer_fault = fault;
    data->buffer_position = position;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_unit_hub(lv_obj_t* obj, int unit_index, int hub_group, bool present,
                                        int fault, float position) {
    auto* data = get_data(obj);
    if (!data || unit_index < 0 || unit_index >= SystemPathData::kMaxUnits)
        return;
    if (data->unit_hub_group[unit_index] == hub_group &&
        data->unit_has_buffer[unit_index] == present &&
        data->unit_buffer_fault[unit_index] == fault &&
        data->unit_buffer_position[unit_index] == position)
        return;
    data->unit_hub_group[unit_index] = hub_group;
    data->unit_has_buffer[unit_index] = present;
    data->unit_buffer_fault[unit_index] = fault;
    data->unit_buffer_position[unit_index] = position;
    lv_obj_invalidate(obj);
}
} // namespace helix::ui

// NAMESPACE_OK: one of the overview canvas's C setters, beside its siblings
void ui_system_path_canvas_set_toolhead_sensor(lv_obj_t* obj, bool has_toolhead_sensor,
                                               bool triggered) {
    auto* data = get_data(obj);
    if (!data || (data->has_toolhead_sensor == has_toolhead_sensor &&
                  data->toolhead_sensor_triggered == triggered))
        return;
    data->has_toolhead_sensor = has_toolhead_sensor;
    data->toolhead_sensor_triggered = triggered;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_filament_segment(lv_obj_t* obj, int segment) {
    auto* data = get_data(obj);
    const auto seg = static_cast<helix::PathSegment>(segment);
    if (!data || data->filament_segment == seg)
        return;
    data->filament_segment = seg;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_error_segment(lv_obj_t* obj, int segment) {
    auto* data = get_data(obj);
    const auto seg = static_cast<helix::PathSegment>(segment);
    if (!data || data->error_segment == seg)
        return;
    data->error_segment = seg;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_unit_lane(lv_obj_t* obj, int unit_index, int segment,
                                         uint32_t color) {
    auto* data = get_data(obj);
    if (!data || unit_index < 0 || unit_index >= SystemPathData::kMaxUnits)
        return;
    const auto seg = static_cast<helix::PathSegment>(segment);
    if (data->unit_lane_segment[unit_index] == seg && data->unit_lane_color[unit_index] == color)
        return;
    data->unit_lane_segment[unit_index] = seg;
    data->unit_lane_color[unit_index] = color;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_unit_tools(lv_obj_t* obj, int unit_index, int tool_count,
                                          int first_tool) {
    auto* data = get_data(obj);
    if (!data || unit_index < 0 || unit_index >= SystemPathData::kMaxUnits)
        return;
    if (data->unit_tool_count[unit_index] == tool_count &&
        data->unit_first_tool[unit_index] == first_tool)
        return;
    data->unit_tool_count[unit_index] = tool_count;
    data->unit_first_tool[unit_index] = first_tool;
    lv_obj_invalidate(obj);
}

namespace helix::ui {
void ui_system_path_canvas_set_tool_lane(lv_obj_t* obj, int tool_index, int segment,
                                         uint32_t color) {
    auto* data = get_data(obj);
    if (!data || tool_index < 0 || tool_index >= SystemPathData::kMaxTools)
        return;
    const auto seg = static_cast<helix::PathSegment>(segment);
    if (data->tool_lane_segment[tool_index] == seg && data->tool_lane_color[tool_index] == color)
        return;
    data->tool_lane_segment[tool_index] = seg;
    data->tool_lane_color[tool_index] = color;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_unit_absent(lv_obj_t* obj, int unit_index, bool absent) {
    auto* data = get_data(obj);
    if (!data || unit_index < 0 || unit_index >= SystemPathData::kMaxUnits)
        return;
    if (data->unit_absent[unit_index] == absent)
        return;
    data->unit_absent[unit_index] = absent;
    lv_obj_invalidate(obj);
}
} // namespace helix::ui

void ui_system_path_canvas_set_unit_topology(lv_obj_t* obj, int unit_index, int topology) {
    auto* data = get_data(obj);
    if (!data || unit_index < 0 || unit_index >= SystemPathData::kMaxUnits)
        return;
    if (data->unit_topology[unit_index] == topology)
        return;
    data->unit_topology[unit_index] = topology;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_total_tools(lv_obj_t* obj, int total_tools) {
    auto* data = get_data(obj);
    if (!data)
        return;
    int clamped = LV_CLAMP(0, total_tools, SystemPathData::kMaxTools);
    if (data->total_tools == clamped)
        return;
    data->total_tools = clamped;
    if (!data->has_tool_badges) {
        for (int i = 0; i < data->total_tools; ++i) {
            snprintf(data->tool_labels[i], sizeof(data->tool_labels[i]), "%s",
                     helix::ui::active_toolhead_badge_label_for_tool(i).c_str());
        }
    }
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_active_tool(lv_obj_t* obj, int tool_index) {
    auto* data = get_data(obj);
    if (!data || data->active_tool == tool_index)
        return;
    data->active_tool = tool_index;
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_current_tool(lv_obj_t* obj, int tool_index) {
    auto* data = get_data(obj);
    if (!data || data->current_tool == tool_index)
        return;
    data->current_tool = tool_index;
    if (tool_index >= 0) {
        // Single-nozzle mode shows the loaded lane's G-code tool: with one
        // extruder no other head can be meant (#1229), so the lane's alias is the
        // only informative number. Multi-nozzle badges go through tool_labels[].
        snprintf(data->current_tool_label, sizeof(data->current_tool_label), "%s",
                 helix::ui::tool_label(tool_index).c_str());
    } else {
        data->current_tool_label[0] = '\0';
    }
    lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_tool_badges(lv_obj_t* obj, const char* const* badges, int count) {
    auto* data = get_data(obj);
    if (!data)
        return;
    const int n = LV_MIN(count, SystemPathData::kMaxTools);
    bool changed = (data->has_tool_badges != (n > 0));
    for (int i = 0; i < SystemPathData::kMaxTools; ++i) {
        char next[sizeof(data->tool_labels[0])] = {};
        if (badges && i < n && badges[i])
            snprintf(next, sizeof(next), "%s", badges[i]);
        else
            snprintf(next, sizeof(next), "%s",
                     helix::ui::active_toolhead_badge_label_for_tool(i).c_str());
        if (strcmp(next, data->tool_labels[i]) != 0) {
            memcpy(data->tool_labels[i], next, sizeof(next));
            changed = true;
        }
    }
    data->has_tool_badges = (n > 0);
    if (changed)
        lv_obj_invalidate(obj);
}

void ui_system_path_canvas_set_tool_extruders(lv_obj_t* obj,
                                              const std::vector<std::string>& extruders) {
    auto* data = get_data(obj);
    if (!data)
        return;
    bool changed = false;
    for (int i = 0; i < SystemPathData::kMaxTools; ++i) {
        const std::string& next =
            i < static_cast<int>(extruders.size()) ? extruders[static_cast<size_t>(i)] : "";
        if (data->tool_extruders[i] != next) {
            data->tool_extruders[i] = next;
            changed = true;
        }
    }
    if (changed)
        lv_obj_invalidate(obj);
}

void ui_system_path_canvas_get_tool_badge(lv_obj_t* obj, int tool, char* out, size_t out_size) {
    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    const auto* data = get_data(obj);
    if (data && tool >= 0 && tool < SystemPathData::kMaxTools)
        snprintf(out, out_size, "%s", data->tool_labels[tool]);
}

void ui_system_path_canvas_set_bypass_has_spool(lv_obj_t* obj, bool has_spool) {
    auto* data = get_data(obj);
    if (data && data->bypass_has_spool != has_spool) {
        data->bypass_has_spool = has_spool;
        lv_obj_invalidate(obj);
    }
}

bool ui_system_path_canvas_get_bypass_merge_pos(lv_obj_t* obj, int32_t* cx_out, int32_t* cy_out) {
    auto* data = get_data(obj);
    if (!data || !data->has_bypass) {
        return false;
    }
    // Note: this intentionally serves both single-tool AND multi-tool (toolhead
    // row) layouts. compute_bypass_geometry() places the spool clear of the
    // rightmost toolhead, so the panel-side overlay no longer collides when many
    // tools span the canvas (e.g. HTLF + toolchanger, 7 tools). In multi-tool
    // mode the draw callback omits the bypass merge tube entirely (each tool has
    // its own path), so the overlay deliberately shows a floating, tube-less
    // bypass spool — this getter still returns its anchor for that overlay.
    lv_obj_update_layout(obj);
    lv_area_t obj_coords;
    lv_obj_get_coords(obj, &obj_coords);
    if (lv_area_get_width(&obj_coords) <= 0 || lv_area_get_height(&obj_coords) <= 0) {
        return false;
    }
    BypassGeometry bg = compute_bypass_geometry(*data, obj_coords);
    if (cx_out) {
        *cx_out = bg.bypass_x;
    }
    if (cy_out) {
        *cy_out = bg.merge_y;
    }
    return true;
}

namespace helix::ui {
void ui_system_path_canvas_set_parked_chip_callback(lv_obj_t* obj,
                                                    void (*cb)(int side, void* user_data),
                                                    void* user_data) {
    if (auto* data = get_data(obj)) {
        data->parked_chip_cb = cb;
        data->parked_chip_user_data = user_data;
    }
}
} // namespace helix::ui

void ui_system_path_canvas_refresh(lv_obj_t* obj) {
    lv_obj_invalidate(obj);
}
