// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_detail.h"

#include "ui_ams_detail_labels.h"
#include "ui_ams_detail_tray.h"
#include "ui_ams_device_operations_overlay.h"
#include "ui_ams_edit_follow_up.h"
#include "ui_ams_lane_feed_overlay.h"
#include "ui_ams_lane_pull_out_modal.h"
#include "ui_ams_lane_spool.h"
#include "ui_ams_slot.h"
#include "ui_bypass_spool_widget.h"
#include "ui_effects.h"
#include "ui_error_reporting.h"
#include "ui_filament_path_canvas.h"
#include "ui_filament_slot_picker.h"
#include "ui_toast_manager.h"
#include "ui_unit_art.h"
#include "ui_utils.h"

#include "ams_dryer.h"
#include "ams_gate_selector.h"
#include "ams_lane_nouns.h"
#include "ams_lane_recovery.h"
#include "ams_load_sensor_place.h"
#include "ams_rfid_scan.h"
#include "ams_state.h"
#include "ams_tray_projection.h"
#include "ams_tray_shell_draw.h"
#include "app_globals.h" // get_printer_state: the print lifecycle the clear guard reads
#include "buffer_reading.h"
#include "clog_meter_geometry.h"
#include "display_numbering.h"
#include "filament_op_dispatch.h" // kExternalSpoolSlot: the bypass sentinel
#include "filament_op_execute.h"
#include "filament_op_slot_resolver.h" // clear_spool_blocked_by_print: the print guard
#include "filament_tube_stroker.h"
#include "lane_apply.h"
#include "notice.h"
#include "printer_detector.h"
#include "printer_print_state.h"
#include "printer_state.h" // PrinterState, complete for get_print_lifecycle()
#include "settings_manager.h"
#include "spool_save_queue.h"
#include "src/ui/filament/ui_filament_path_plan.h"
#include "theme_manager.h"
#include "tool_change_request.h"
#include "ui/ams_drawing_utils.h"
#include "unit_art_geometry.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using helix::ui::ams_tray::leader_draw_cb;
using helix::ui::ams_tray::s_tray;
using helix::ui::ams_tray::tray_back_draw_cb;
using helix::ui::ams_tray::tray_front_draw_cb;
namespace tray = helix::ui::tray;
using namespace helix::ui::ams_detail_layout;

namespace helix::ui::ams_detail_layout {

/// Centre of the slot's spool graphic, in slot_container coordinates.
bool spool_centre(lv_obj_t* slot, lv_point_t origin, float& x, float& y, int32_t& size) {
    lv_obj_t* spool = lv_obj_find_by_name(slot, "spool_graphic");
    if (!spool)
        spool = lv_obj_find_by_name(slot, "lane_spool");
    if (!spool)
        return false;
    lv_area_t a;
    lv_obj_get_coords(spool, &a);
    x = (a.x1 + a.x2 + 1) / 2.0f - origin.x;
    y = (a.y1 + a.y2 + 1) / 2.0f - origin.y;
    size = lv_area_get_width(&a);
    return true;
}

void clear_translate(lv_obj_t* obj) {
    lv_obj_set_style_translate_x(obj, 0, LV_PART_MAIN);
    lv_obj_set_style_translate_y(obj, 0, LV_PART_MAIN);
}

// Tool changers have no housing around their spools.
/// The shell for a view; the whole-backend view of a one-unit system counts as that unit.
const tray::UnitShell* view_shell(const helix::AmsSystemInfo& info, int unit_index,
                                  bool has_dryer) {
    if (unit_index < 0 && info.units.size() == 1)
        unit_index = 0;
    return helix::ui::unit_art_shell_for(info, unit_index, has_dryer);
}

const tray::UnitShell* view_shell(int unit_index, bool has_dryer) {
    auto* backend = helix::AmsState::instance().get_backend();
    return backend ? view_shell(backend->get_system_info(), unit_index, has_dryer) : nullptr;
}

namespace {
/// The unit the detail view lays out (ams_detail_create_slots()); -1 for a whole backend.
int s_view_unit = -1;
} // namespace

bool unit_has_physical_tray(int unit_index) {
    auto* backend = helix::AmsState::instance().get_backend();
    if (!backend || backend->has_physical_tray())
        return true;
    // A backend whose own feeders have no housing can still carry a unit that does (an ACE
    // beside a Snapmaker's feeders): a unit identified as a known one has its tray.
    return view_shell(unit_index, false) != nullptr;
}

bool unit_has_physical_tray() {
    return unit_has_physical_tray(s_view_unit);
}

/// The lid the unit's climate data calls for: any reading gets glass. Asked
/// in flat style too, where per-lane readings show without the box.
tray::LidMode unit_lid_mode(int unit_index) {
    auto* backend = helix::AmsState::instance().get_backend();
    helix::AmsUnit unit;
    bool dryer = false;
    if (backend) {
        const helix::AmsSystemInfo info = backend->get_system_info();
        const int u = unit_index >= 0 ? unit_index : 0;
        if (u < static_cast<int>(info.units.size()))
            unit = info.units[u];
        dryer = helix::dryer_info(*backend, u).supported;
    }
    return tray::lid_mode(unit, unit_has_physical_tray(unit_index), dryer);
}

/// Under per-lane lids each lane's humidity sits above its label.
void show_lane_humidity(const helix::ui::WidgetRef slot_widgets[], int n, tray::LidMode lid) {
    for (int i = 0; i < n; ++i) {
        if (slot_widgets[i])
            ui_ams_slot_set_lane_humidity_visible(slot_widgets[i], lid == tray::LidMode::PerLane);
    }
}

// Flat spools are drawn without the box, as on a unit with no housing.
bool draws_tray() {
    return unit_has_physical_tray() && helix::ui::ams_spool_style_3d();
}

/// With no box to stand against, the environment pill stands just past the
/// last lane's spool and badge, as tall as the spools and level with them, where
/// the row would have stood it at most.
void place_env_pill_beside_spools(lv_obj_t* pill, lv_obj_t* container,
                                  const helix::ui::WidgetRef slot_widgets[], int n) {
    s_tray.env_indicator = pill;
    s_tray.env_pill = {};
    if (!pill)
        return;
    int32_t top = INT32_MAX, bottom = INT32_MIN, lanes_right = INT32_MIN;
    for (int i = 0; i < n; ++i) {
        lv_obj_t* spool =
            slot_widgets[i] ? lv_obj_find_by_name(slot_widgets[i], "spool_graphic") : nullptr;
        if (!spool)
            continue;
        lv_area_t a;
        lv_obj_get_coords(spool, &a);
        top = std::min(top, a.y1);
        bottom = std::max(bottom, a.y2);
        lanes_right = std::max(lanes_right, a.x2);
        if (lv_obj_t* badge = ui_ams_slot_get_status_badge(slot_widgets[i])) {
            lv_obj_get_coords(badge, &a);
            lanes_right = std::max(lanes_right, a.x2);
        }
    }
    // The badge layer clips at the container's edge; the row stands the pill past it.
    lv_area_t c;
    lv_obj_get_coords(container, &c);
    const int32_t row_left = c.x2 + 1 + lv_obj_get_style_margin_left(pill, LV_PART_MAIN);
    s_tray.env_pill.valid = true;
    s_tray.env_pill.in_row = true;
    if (top > bottom) {
        s_tray.env_pill.left = row_left;
        s_tray.env_pill.y = c.y1;
    } else {
        lanes_right = std::min(lanes_right, c.x2);
        s_tray.env_pill.left =
            std::min(row_left, lanes_right + 1 + theme_manager_get_spacing("space_xs"));
        s_tray.env_pill.y = top;
        s_tray.env_pill.height = bottom - top + 1;
    }
    record_env_pill_plan(s_tray.env_pill, pill);
}

/// The unit a view shows: the whole-backend view of a one-unit system counts as that unit.
int view_unit(const helix::AmsSystemInfo& info, int unit_index) {
    return unit_index < 0 && info.units.size() == 1 ? 0 : unit_index;
}

void refresh_tray_colors() {
    const auto info = helix::AmsState::instance().system_info();
    // The tray draws nothing while the unit's art stands in for it.
    const int u = info && s_tray.shell && !s_tray.art ? view_unit(*info, s_tray.unit_index) : -1;
    const helix::UnitColors colors =
        u >= 0 && u < static_cast<int>(info->units.size())
            ? helix::ui::unit_art_colors(info->units[static_cast<size_t>(u)])
            : helix::UnitColors{};
    if (colors == s_tray.colors)
        return;
    s_tray.colors = colors;
    if (lv_obj_t* grid = s_tray.slot_grid.get())
        lv_obj_invalidate(grid);
    if (lv_obj_t* front = s_tray.slot_tray.get())
        lv_obj_invalidate(front);
}
const tray::UnitArtGeom* unit_view_art_geom(const helix::AmsSystemInfo& info, int unit_index,
                                            int lanes, bool dryer) {
    const int u = view_unit(info, unit_index);
    const tray::UnitShell* shell = u >= 0 && u < static_cast<int>(info.units.size()) &&
                                           info.units[static_cast<size_t>(u)].slot_count == lanes &&
                                           helix::ui::unit_art_available(info, u, dryer)
                                       ? helix::ui::unit_art_shell_for(info, u, dryer)
                                       : nullptr;
    const tray::UnitArtGeom* found = shell ? tray::unit_art_geometry(shell->id, lanes) : nullptr;
    return found && tray::unit_view_fits(*found) ? found : nullptr;
}

bool unit_view_draws_art(const helix::AmsSystemInfo& info, int unit_index, int lanes) {
    return unit_view_art_geom(info, unit_index, lanes, false) ||
           unit_view_art_geom(info, unit_index, lanes, true);
}

} // namespace helix::ui::ams_detail_layout

AmsDetailWidgets ams_detail_find_widgets(lv_obj_t* root) {
    AmsDetailWidgets w;
    if (!root)
        return w;

    w.root = root;
    w.slot_grid = lv_obj_find_by_name(root, "slot_grid");
    w.slot_tray = lv_obj_find_by_name(root, "slot_tray");
    w.labels_layer = lv_obj_find_by_name(root, "labels_layer");
    w.badge_layer = lv_obj_find_by_name(root, "badge_layer");
    w.env_indicator = lv_obj_find_by_name(root, "env_indicator");

    if (!w.slot_grid) {
        spdlog::warn("[AmsDetail] slot_grid not found in ams_unit_detail");
    }

    return w;
}

/// Dim spool on press, restore on release — visual feedback for slot taps.
/// LVGL canvas widgets don't support transform_scale (raw pixel buffers),
/// so we use opacity for the flash effect.
/// The lane over a drawn unit that @p slot is, or -1.
static int art_lane_of(lv_obj_t* slot) {
    for (int i = 0; s_tray.art && i < s_tray.lane_count; ++i)
        if (s_tray.slot[i].get() == slot)
            return i;
    return -1;
}

// The pressed look a slot shows under a touch, and keeps while its menu is open.
static void show_slot_pressed(lv_obj_t* slot, bool pressed) {
    // Over a drawn unit the whole lane lights: what will open.
    if (const int lane = art_lane_of(slot); lane >= 0 && pressed) {
        s_tray.pressed_lane = lane;
        refresh_unit_view_marks();
    } else if (!pressed && s_tray.pressed_lane >= 0) {
        s_tray.pressed_lane = -1;
        refresh_unit_view_marks();
    }
    if (lv_obj_t* spool = lv_obj_find_by_name(slot, "spool_container")) {
        // The press lands on whichever child was hit, so a pressed-state
        // selector on the spool would miss most taps.
        lv_obj_set_style_opa(spool, pressed ? 140 : LV_OPA_COVER, 0); // DECLARATIVE_OK: any child
    }
}

static void slot_pressed_cb(lv_event_t* e) {
    show_slot_pressed(lv_event_get_current_target_obj(e), true);
}

static void slot_released_cb(lv_event_t* e) {
    lv_obj_t* slot = lv_event_get_current_target_obj(e);
    if (!lv_obj_has_state(slot, LV_STATE_CHECKED)) // its menu holds the look
        show_slot_pressed(slot, false);
}

void helix::ui::ams_detail_mark_slot_menu(lv_obj_t* slot, bool open) {
    if (!slot)
        return;
    if (open)
        lv_obj_add_state(slot, LV_STATE_CHECKED);
    else
        lv_obj_remove_state(slot, LV_STATE_CHECKED);
    show_slot_pressed(slot, open);
}

namespace {
/// A row of lanes wider than its container (AmsSlotLayout::content_width) scrolls sideways in
/// it: the grid and the layers over it take the row's width. A row that fits takes the
/// container's, scrolled back to its start.
void size_lane_row(const AmsDetailWidgets& w, const AmsSlotLayout& layout) {
    lv_obj_t* row = lv_obj_get_parent(w.slot_grid);
    const int32_t width = layout.content_width > 0 ? layout.content_width : LV_PCT(100);
    for (lv_obj_t* part : {w.slot_grid, w.labels_layer, w.slot_tray, w.badge_layer}) {
        // DECLARATIVE_OK: measured layout; the row's width comes from its lane count
        if (part && lv_obj_get_parent(part) == row &&
            lv_obj_get_style_width(part, LV_PART_MAIN) != width)
            lv_obj_set_width(part, width);
    }
    if (layout.content_width <= 0)
        lv_obj_scroll_to_x(row, 0, LV_ANIM_OFF);
}
} // namespace

namespace {
/// Two spool rows stand the front lanes (ams_slot_back_row()) a back slot's height below the
/// back lanes, each label in its own slot (ui_ams_slot_set_layout_info()) over its @p spool and
/// no wider, clear of the back lanes' tubes running down past it. A tap on a back lane's tube there
/// reaches its own slot: the front slots give up their edges beside their spools, and each back
/// slot takes the strip under it down the front row. The slots are new: one row leaves them as
/// made.
void stagger_spool_rows(helix::ui::WidgetRef slot_widgets[], int count, const AmsSlotLayout& layout,
                        int32_t spool) {
    if (layout.spool_rows < 2 || count <= 0 || !slot_widgets[0])
        return;
    const int32_t inset = std::max<int32_t>(0, (layout.slot_width - spool) / 2);
    for (int i = 0; i < count; ++i) {
        if (lv_obj_t* slot = slot_widgets[i]) {
            // DECLARATIVE_OK: measured layout; the staggered rows come from the lane count
            lv_obj_set_style_pad_left(slot, inset, LV_PART_MAIN);
            lv_obj_set_style_pad_right(slot, inset, LV_PART_MAIN); // DECLARATIVE_OK: as above
        }
    }
    // Measured once, as the slots are made: a back slot that grew afterwards would overlap the
    // front row and leave its tube strip short until the row is laid out again.
    lv_obj_update_layout(lv_obj_get_parent(slot_widgets[0]));
    int32_t back_h = 0;
    for (int i = 0; i < count; ++i) {
        if (slot_widgets[i] && helix::ui::ams_slot_back_row(layout, i))
            back_h = std::max(back_h, lv_obj_get_height(slot_widgets[i]));
    }
    for (int i = 0; i < count; ++i) {
        if (slot_widgets[i] && !helix::ui::ams_slot_back_row(layout, i))
            // DECLARATIVE_OK: as above
            lv_obj_set_style_margin_top(slot_widgets[i], back_h, LV_PART_MAIN);
    }
    lv_obj_update_layout(lv_obj_get_parent(slot_widgets[0]));
    int32_t front_h = 0;
    for (int i = 0; i < count; ++i) {
        if (slot_widgets[i] && !helix::ui::ams_slot_back_row(layout, i))
            front_h = std::max(front_h, lv_obj_get_height(slot_widgets[i]));
    }
    for (int i = 0; i < count; ++i) {
        if (!slot_widgets[i])
            continue;
        helix::ui::AmsSlotHitBand band;
        if (helix::ui::ams_slot_back_row(layout, i)) {
            band.tube_drop = front_h;
            band.tube_half = inset;
        } else {
            band.left_inset = i > 0 ? inset : 0;
            band.right_inset = i < count - 1 ? inset : 0;
        }
        helix::ui::ams_slot_set_hit_band(slot_widgets[i], band);
    }
}
} // namespace

namespace {
/// The lanes @p unit_index's view shows: how many (no more than @p max_slots) and the global
/// index of the first. 0 lanes with no backend or none to show.
int view_lane_count(int unit_index, int max_slots, int& slot_offset, helix::AmsSystemInfo& info) {
    int count = 0;
    slot_offset = 0;
    if (auto* backend = helix::AmsState::instance().get_backend()) {
        info = backend->get_system_info();
        if (unit_index >= 0 && unit_index < static_cast<int>(info.units.size())) {
            count = info.units[unit_index].slot_count;
            slot_offset = info.units[unit_index].first_slot_global_index;
        } else {
            count = info.total_slots;
        }
    }
    if (count > max_slots) {
        spdlog::warn("[AmsDetail] Clamping slot_count {} to max {}", count, max_slots);
        count = max_slots;
    }
    return count;
}

/// The row @p count lanes of @p unit_index take in the slot container, at the size its width
/// and the unit's fit give each spool; @p available_width is that width.
AmsSlotLayout plan_slot_row(const AmsDetailWidgets& w, const helix::AmsSystemInfo& info,
                            int unit_index, int count, int32_t& available_width) {
    // The row's layout comes from the slot container's width alone, so each slot is made for
    // it: a staggered row's labels stand in their slots from the start.
    // A tray-drawn unit whose selector the path draws (either of its drawings, open or
    // enclosed: the lid is settled with the tray) leaves the path that drawing's room.
    const tray::UnitShell* shell = view_shell(info, unit_index, false);
    const bool drawn = unit_view_draws_art(info, unit_index, count);
    set_layout_unit(unit_index, w.slot_grid,
                    !drawn && shell && tray::unit_shell_face_art(*shell, count) != nullptr);
    lv_obj_t* slot_area = lv_obj_get_parent(w.slot_grid);
    lv_obj_update_layout(slot_area);
    available_width = lv_obj_get_content_width(slot_area);
    return helix::ui::ams_detail_slot_layout(available_width, count);
}

/// The room each label of @p unit_index's row keeps for its remaining line, 0 where the row shows
/// none: no lane has one, the unit is drawn as itself, the spools stand in two rows, or lines all
/// that wide would not stand side by side at the lanes' pitch. Taken for the longest reading a
/// spool gives, so a number that changes changes no layout.
int32_t remaining_line_room(const helix::AmsSystemInfo& info, int unit_index, int slot_offset,
                            lv_obj_t* any_slot, int count, const AmsSlotLayout& layout) {
    if (layout.spool_rows > 1 || !any_slot)
        return 0;
    int32_t room = 0;
    for (int i = 0; i < count; ++i) {
        const helix::SlotInfo* slot = info.get_slot_global(slot_offset + i);
        const std::string text = slot ? slot->remaining_lane_text() : std::string();
        if (text.empty())
            continue;
        const char* longest = text.back() == 'm' ? "000m" : "0000 g";
        room = std::max({room, helix::ui::ams_slot_remaining_width(any_slot, text.c_str()),
                         helix::ui::ams_slot_remaining_width(any_slot, longest)});
    }
    const int32_t pitch = layout.slot_width - layout.overlap;
    if (room == 0 || room > pitch - theme_manager_get_spacing("space_xs") ||
        unit_view_draws_art(info, unit_index, count))
        return 0;
    return room;
}

/// Lays the row's @p count slots out to @p layout: each one's place in the row, spools, label
/// rows, widths, tap bands and the row's place in its container. @p remaining_w is the room its
/// labels keep for their remaining lines (remaining_line_room()). Fills in @p layout's label rows.
void size_slot_row(AmsDetailWidgets& w, helix::ui::WidgetRef slot_widgets[], int count,
                   int32_t available_width, int32_t remaining_w, AmsSlotLayout& layout) {
    s_tray.remaining_w = remaining_w;
    for (int i = 0; i < count; ++i) {
        if (!slot_widgets[i])
            continue;
        helix::ui::ams_slot_show_remaining(slot_widgets[i], remaining_w > 0);
        ui_ams_slot_set_layout_info(slot_widgets[i], i, count, 0, layout.spool_rows);
    }
    helix::ui::ams_detail_sync_slot_states(slot_widgets, count);

    lv_obj_set_style_pad_column(w.slot_grid, layout.overlap > 0 ? -layout.overlap : 0,
                                LV_PART_MAIN);

    // A drawn unit's labels stand above it, each centered over its own spool with a short
    // tick down to it: one row when every label fits a lane's pitch, else two alternating.
    if (helix::ui::ams_slot_spool_size() > 0) {
        const int32_t spool = helix::ui::ams_detail_spool_size(available_width, count);
        for (int i = 0; i < count; ++i) {
            if (slot_widgets[i])
                ui_ams_slot_set_spool_size(slot_widgets[i], spool);
        }
    }
    if (draws_tray() && helix::ui::ams_slot_spool_size() > 0) {
        // The labels read what they will read over the unit (its short form among them) while
        // their rows are counted: a slot not yet spread reads its card's text.
        for (int i = 0; i < count; ++i) {
            if (slot_widgets[i])
                ui_ams_slot_set_layout_info(slot_widgets[i], i, count, 1);
        }
        // A unit with every lane empty keeps one row's height, so it stands the same size as
        // a filled one and does not grow when its lanes empty.
        layout.label_rows =
            std::max(count > 0 ? 1 : 0, over_lane_label_rows(slot_widgets, count, layout,
                                                             lv_obj_get_parent(w.slot_grid)));
        for (int i = 0; i < count; ++i) {
            if (!slot_widgets[i])
                continue;
            // Counting the label rows gives the remaining lines up where they would cost one.
            helix::ui::ams_slot_show_remaining(slot_widgets[i], s_tray.remaining_w > 0);
            ui_ams_slot_set_layout_info(slot_widgets[i], i, count, layout.label_rows);
        }
    }

    // Center the row (and the box around it) in the slot container
    lv_obj_set_style_pad_left(w.slot_grid, layout.centering_offset, LV_PART_MAIN);
    size_lane_row(w, layout);

    for (int i = 0; i < count; ++i) {
        if (slot_widgets[i]) {
            lv_obj_set_width(slot_widgets[i], layout.slot_width);
            helix::ui::ams_slot_set_hit_band(slot_widgets[i],
                                             helix::ui::ams_slot_hit_band(layout, i, count));
        }
    }
    stagger_spool_rows(slot_widgets, count, layout,
                       helix::ui::ams_detail_spool_size(available_width, count));
}
} // namespace

AmsDetailSlotResult ams_detail_create_slots(AmsDetailWidgets& w,
                                            helix::ui::WidgetRef slot_widgets[], int max_slots,
                                            int unit_index, lv_event_cb_t click_cb,
                                            void* user_data) {
    AmsDetailSlotResult result;
    s_view_unit = unit_index;

    if (!w.slot_grid)
        return result;

    int slot_offset = 0;
    helix::AmsSystemInfo info;
    const int count = view_lane_count(unit_index, max_slots, slot_offset, info);
    if (count <= 0)
        return result;

    int32_t available_width = 0;
    result.layout = plan_slot_row(w, info, unit_index, count, available_width);

    // ams_slot_view.xml wires these to each slot's press, release and lost press.
    lv_xml_register_event_cb(nullptr, "on_ams_detail_slot_pressed", slot_pressed_cb);
    lv_xml_register_event_cb(nullptr, "on_ams_detail_slot_released", slot_released_cb);

    for (int i = 0; i < count; ++i) {
        lv_obj_t* slot = static_cast<lv_obj_t*>(lv_xml_create(w.slot_grid, "ams_slot", nullptr));
        if (!slot) {
            spdlog::error("[AmsDetail] Failed to create ams_slot for index {}", i);
            continue;
        }

        int global_index = i + slot_offset;
        ui_ams_slot_set_index(slot, global_index);
        slot_widgets[i] = slot;
        lv_obj_set_user_data(slot, reinterpret_cast<void*>(static_cast<intptr_t>(global_index)));
        lv_obj_add_event_cb(slot, click_cb, LV_EVENT_CLICKED, user_data);
    }

    result.slot_count = count;
    size_slot_row(
        w, slot_widgets, count, available_width,
        remaining_line_room(info, unit_index, slot_offset, slot_widgets[0], count, result.layout),
        result.layout);

    spdlog::debug("[AmsDetail] Created {} slots (offset={}, width={}, overlap={}, center_pad={}, "
                  "scrolling width={})",
                  count, slot_offset, result.layout.slot_width, result.layout.overlap,
                  result.layout.centering_offset, result.layout.content_width);

    return result;
}

AmsDetailSlotResult helix::ui::ams_detail_resize_slots(AmsDetailWidgets& w,
                                                       helix::ui::WidgetRef slot_widgets[],
                                                       int slot_count, int unit_index) {
    AmsDetailSlotResult result;
    if (!w.slot_grid || slot_count <= 0 || unit_index != s_view_unit)
        return result;
    int slot_offset = 0;
    helix::AmsSystemInfo info;
    if (view_lane_count(unit_index, INT32_MAX, slot_offset, info) != slot_count)
        return result;
    for (int i = 0; i < slot_count; ++i) {
        if (!slot_widgets[i] || lv_obj_get_parent(slot_widgets[i]) != w.slot_grid)
            return result;
    }
    int32_t available_width = 0;
    result.layout = plan_slot_row(w, info, unit_index, slot_count, available_width);
    // Two spool rows stagger slots made for them (stagger_spool_rows()): such a row is made new.
    if (result.layout.spool_rows > 1)
        return {};

    result.slot_count = slot_count;
    size_slot_row(w, slot_widgets, slot_count, available_width,
                  remaining_line_room(info, unit_index, slot_offset, slot_widgets[0], slot_count,
                                      result.layout),
                  result.layout);

    spdlog::debug("[AmsDetail] Resized {} slots (width={}, overlap={}, center_pad={})", slot_count,
                  result.layout.slot_width, result.layout.overlap, result.layout.centering_offset);
    return result;
}

void helix::ui::ams_detail_sync_slot_states(helix::ui::WidgetRef slot_widgets[], int slot_count) {
    const auto info = helix::AmsState::instance().system_info();
    if (!info) {
        return;
    }
    ams_detail_sync_slot_states(slot_widgets, slot_count, *info);
}

void helix::ui::ams_detail_sync_slot_states(helix::ui::WidgetRef slot_widgets[], int slot_count,
                                            const helix::AmsSystemInfo& info) {
    for (int i = 0; i < slot_count; ++i) {
        lv_obj_t* slot = slot_widgets[i];
        if (!slot) {
            continue;
        }
        // A bay of a box that is not on the bus keeps its place in the row but
        // takes the disabled state, like its unit's card: dimmed, and a tap
        // reaches nothing.
        const int global_index =
            static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot)));
        if (info.slot_absent(global_index)) {
            lv_obj_add_state(slot, LV_STATE_DISABLED);
        } else {
            lv_obj_remove_state(slot, LV_STATE_DISABLED);
        }
    }
    // The unit's colors can change with no lane changing: the art and the tray follow every
    // refresh.
    refresh_unit_view_art();
    refresh_tray_colors();
    refresh_unit_view_marks();
}

void ams_detail_destroy_slots(AmsDetailWidgets& w, helix::ui::WidgetRef slot_widgets[],
                              int& slot_count) {
    (void)w; // Reserved for future use (e.g. labels_layer cleanup)
    // A slot deleted under a finger is never told the press ended.
    s_tray.pressed_lane = -1;

    if (slot_count <= 0)
        return;

    // Reparent all slots into a hidden condemned container, then delete it
    // in one deferred pass. A per-slot safe_delete() loop would hit two problems:
    //   1. Repeated defocus_tree() calls corrupt the LVGL group linked list.
    //   2. A synchronous lv_obj_delete() inside UpdateQueue::process_pending()
    //      can corrupt LVGL's event linked list.
    lv_obj_t* condemned = lv_obj_create(lv_screen_active());
    lv_obj_set_hidden(condemned, true);
    lv_obj_set_scrollable(condemned, false);
    lv_obj_set_size(condemned, 0, 0);

    for (int i = 0; i < slot_count; ++i) {
        if (slot_widgets[i]) {
            // Null out pointers to reparented badges/labels BEFORE deferred
            // deletion.  These widgets live on badge_layer/labels_layer which
            // will be cleaned synchronously in ams_detail_update_badges/labels,
            // but the slot's DELETE event (and unregister_slot_data) won't fire
            // until the condemned container is actually deleted.  Without this,
            // deferred observer callbacks find dangling pointers (#604).
            ui_ams_slot_detach_layers(slot_widgets[i]);
            lv_obj_set_parent(slot_widgets[i], condemned);
        }
        slot_widgets[i] = nullptr;
    }
    slot_count = 0;

    helix::ui::defocus_tree(condemned);
    helix::ui::safe_delete_deferred(condemned);
}

int helix::ui::ams_detail_bowden_fill(helix::AmsAction action, int progress) {
    const bool moving =
        action == helix::AmsAction::LOADING || action == helix::AmsAction::UNLOADING;
    return moving && progress >= 0 ? std::min(progress, 100) : -1;
}

bool helix::ui::ams_detail_error_in_view(const helix::AmsSystemInfo& info, int unit_index,
                                         helix::PathSegment error) {
    if (unit_index < 0 || unit_index >= static_cast<int>(info.units.size()))
        return true;
    const auto& unit = info.units[unit_index];
    auto in_unit = [&](int global) {
        return global >= unit.first_slot_global_index &&
               global < unit.first_slot_global_index + unit.slot_count;
    };
    if (info.current_slot >= 0)
        return in_unit(info.current_slot);
    if (info.units.size() == 1)
        return true;
    // No lane is loaded. A hub fault is the unit's whose hub reads the strand; a toolhead fault
    // shows wherever the toolhead is drawn.
    if (error == helix::PathSegment::HUB && unit.has_hub_sensor && unit.hub_sensor_triggered)
        return true;
    if (error == helix::PathSegment::TOOLHEAD)
        return true;
    // Otherwise the error is this unit's if one of its slots reports one.
    for (int s = 0; s < unit.slot_count; ++s) {
        const helix::SlotInfo* slot = info.get_slot_global(unit.first_slot_global_index + s);
        if (slot && slot->error.has_value())
            return true;
    }
    return false;
}

bool helix::ui::unit_reports_climate(int unit_index) {
    return unit_lid_mode(unit_index) != tray::LidMode::None;
}

bool helix::ui::ams_detail_tray_geometry(tray::TrayBox& box, tray::LidMode& lid, float& lid_height,
                                         float& lane_half_width) {
    if (!s_tray.valid)
        return false;
    box = s_tray.box;
    lid = s_tray.lid;
    lid_height = s_tray.lid_h;
    lane_half_width = s_tray.lane_half;
    return true;
}

namespace {

/// Where a unit's baked art stands in the unit view, relative to the slot container.
struct UnitViewArt {
    lv_area_t drawn{};                          // what the drawing covers
    lv_area_t lane[kAmsDetailMaxSlots] = {};    // each lane's spool, its flanges' bounds
    lv_point_t outlet[kAmsDetailMaxSlots] = {}; // each lane's outlet: its column is the lane's
    lv_area_t mark[kAmsDetailMaxSlots] = {};    // the part at each outlet its badge stands clear of
    bool marked[kAmsDetailMaxSlots] = {};       // whether the drawing marks one
};

/// A lane's spin, sent to the drawing that stands in for its spool.
void unit_view_lane_spin(void* lane, const helix::ui::SpoolSpin& spin) {
    if (lv_obj_t* art = s_tray.art_obj.get())
        helix::ui::unit_art_set_lane_spin(art, (int)reinterpret_cast<intptr_t>(lane), spin);
}

/// Each lane's own spool shows, or (@p art_draws_spools) gives way to the unit's drawing,
/// which turns in its place; and with no drawing, the drawing hides.
void show_unit_view_art_spools(lv_obj_t* container, const helix::ui::WidgetRef slot_widgets[],
                               int n, bool art_draws_spools) {
    for (int i = 0; i < n; ++i) {
        lv_obj_t* slot = slot_widgets[i];
        if (!slot)
            continue;
        if (lv_obj_t* spool = lv_obj_find_by_name(slot, "lane_spool")) {
            // DECLARATIVE_OK: the art draws this lane's spool; the slot stays its tap target
            lv_obj_set_style_opa(spool, art_draws_spools ? LV_OPA_TRANSP : LV_OPA_COVER,
                                 LV_PART_MAIN);
            helix::ui::ams_lane_spool_set_listener(
                spool, art_draws_spools ? unit_view_lane_changed : nullptr, nullptr);
            if (!art_draws_spools)
                helix::ui::ams_lane_spool_set_spin_sink(spool, nullptr, nullptr);
        }
        if (!art_draws_spools)
            ui_ams_slot_set_badge_marks(slot, false, false, helix::SlotError::Severity::INFO);
    }
    if (!art_draws_spools) {
        if (lv_obj_t* art = lv_obj_find_by_name(container, "unit_view_art"))
            lv_obj_set_hidden(art, true); // DECLARATIVE_OK: measured layout
    }
}

/// Shows @p unit_index's baked art in place of the drawn tray when it has art and lane
/// geometry for its lane count that the slots fit (tray::unit_view_fits), scaled so its lanes
/// stand on the slots' spools, which stay as tap targets with their own graphic hidden. False,
/// with the art hidden and the spools shown, otherwise.
bool place_unit_view_art(lv_obj_t* container, const helix::ui::WidgetRef slot_widgets[], int n,
                         int unit_index, const float cx[], float cy, UnitViewArt& out) {
    const auto info = helix::AmsState::instance().system_info();
    const int u = info ? view_unit(*info, unit_index) : -1;
    const bool dryer = helix::ui::unit_reports_climate(unit_index);
    const tray::UnitArtGeom* geom =
        info ? unit_view_art_geom(*info, unit_index, n, dryer) : nullptr;
    show_unit_view_art_spools(container, slot_widgets, n, geom != nullptr);
    if (!geom)
        return false;
    lv_obj_t* art = lv_obj_find_by_name(container, "unit_view_art");
    if (!art) {
        art = helix::ui::unit_art_create(container, helix::ui::UnitArtTier::Full);
        lv_obj_set_name(art, "unit_view_art");
        lv_obj_move_to_index(art, 0);
        // Placed by the slots it stands under, it must not size the row it stands in.
        lv_obj_set_floating(art, true);
    }
    // Sized so the first and last lanes' spools stand over the first and last slots.
    auto lane_mid_x = [&](int i) { return (geom->lane[i].box_x0 + geom->lane[i].box_x1) / 2; };
    float lane_cy = 0;
    for (int i = 0; i < n; ++i)
        lane_cy += (geom->lane[i].box_y0 + geom->lane[i].box_y1) / 2;
    lane_cy /= (float)n;
    float width = n > 1 ? (cx[n - 1] - cx[0]) / (lane_mid_x(n - 1) - lane_mid_x(0))
                        : 2 * tray::kSpoolFlangeRadius * (float)s_tray.spool_size /
                              (geom->lane[0].box_y1 - geom->lane[0].box_y0);
    // A drawing whose spools stand closer than the slots never grows past its container: it
    // stands centered on the lanes instead, and the lane picker covers lanes that come out
    // narrower than a finger.
    const float drawn_share = geom->drawn[2] - geom->drawn[0];
    const float room = (float)lv_obj_get_content_width(container);
    const bool capped = drawn_share > 0.0f && room > 0.0f && width * drawn_share > room;
    if (capped)
        width = room / drawn_share;
    const int32_t w = (int32_t)std::lround(width);
    const int32_t h = (int32_t)std::lround(width / geom->aspect);
    const float lanes_mid = (lane_mid_x(0) + lane_mid_x(n - 1)) / 2;
    const int32_t x = capped ? (int32_t)std::lround((cx[0] + cx[n - 1]) / 2 - lanes_mid * width)
                             : (int32_t)std::lround(cx[0] - lane_mid_x(0) * width);
    const int32_t y = (int32_t)std::lround(cy - lane_cy * width);
    lv_obj_set_size(art, w, h);
    lv_obj_set_pos(art, x, y);
    helix::ui::unit_art_set_unit(art, *info, u, dryer);
    if (!helix::ui::unit_art_drawn_area(art, out.drawn))
        return false;
    s_tray.art_drawn_h = lv_area_get_height(&out.drawn);
    // The drawing's foot stands on the container's bottom edge, where the path below takes
    // the lanes on.
    lv_obj_update_layout(container);
    const int32_t y_on_floor = lv_obj_get_height(container) - 1 - out.drawn.y2;
    lv_obj_set_pos(art, x, y_on_floor);
    lv_area_move(&out.drawn, x, y_on_floor);
    const int32_t dy = y_on_floor;
    for (int i = 0; i < n; ++i) {
        if (!helix::ui::unit_art_lane_place(art, i, out.lane[i], out.outlet[i]))
            return false;
        lv_area_move(&out.lane[i], x, dy);
        out.outlet[i].x += x;
        out.outlet[i].y += dy;
        out.marked[i] = helix::ui::unit_art_lane_mark(art, i, out.mark[i]);
        if (out.marked[i])
            lv_area_move(&out.mark[i], x, dy);
    }
    s_tray.art_obj = art;
    // The drawing turns each lane's spool in place of the transparent one over it.
    for (int i = 0; i < n; ++i) {
        lv_obj_t* spool =
            slot_widgets[i] ? lv_obj_find_by_name(slot_widgets[i], "lane_spool") : nullptr;
        if (spool)
            helix::ui::ams_lane_spool_set_spin_sink(
                spool, unit_view_lane_spin, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
    }
    return true;
}

/// Lanes narrower than this are not each a tap target: a tap on the unit asks which lane
/// instead. It is a pitch between neighbouring lanes' columns, which share every pixel of the
/// row between them, unlike helix::ui::kPathFingerPx, the hit box a lone small widget grows to.
constexpr int32_t kMinLaneTapPx = 28;

/// The drawn unit was tapped where its lanes are too narrow to tell apart: a picker lists the
/// unit's lanes, and the chosen one opens as a tap on its own slot would.
void pick_lane_cb(lv_event_t* e) {
    lv_obj_t* art = lv_event_get_current_target_obj(e);
    std::vector<helix::AvailableSlot> lanes;
    const std::vector<helix::AvailableSlot> all =
        helix::AmsState::instance().collect_available_slots();
    // Slot indices restart in every backend: this unit's lanes are backend 0's.
    const int backend = 0;
    for (int i = 0; i < s_tray.lane_count; ++i) {
        lv_obj_t* slot = s_tray.slot[i].get();
        const int global = slot ? (int)reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot)) : -1;
        for (const helix::AvailableSlot& a : all)
            if (a.backend_index == backend && a.slot_index == global)
                lanes.push_back(a);
    }
    if (lanes.empty())
        return;
    // Never destroyed: its destructor deletes LVGL objects, after lv_deinit() at exit.
    static helix::ui::FilamentSlotPicker* picker = new helix::ui::FilamentSlotPicker();
    helix::ui::FilamentSlotPicker::Options options;
    // No heading: each row names its lane in the backend's own word.
    options.highlight_trigger = false;
    options.cancel_choice = lv_tr("Cancel");
    picker->show(
        lv_screen_active(), art, lanes, {},
        [](const helix::ui::FilamentSlotPicker::Selection& sel) {
            for (int i = 0; i < s_tray.lane_count; ++i) {
                lv_obj_t* slot = s_tray.slot[i].get();
                if (slot &&
                    (int)reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot)) == sel.slot_index) {
                    lv_obj_send_event(slot, LV_EVENT_CLICKED, nullptr);
                    return;
                }
            }
        },
        options);
}

/// Where a drawn unit's lanes are narrower than a finger, the drawing takes the tap and asks
/// which lane (pick_lane_cb); otherwise each lane's slot is its own target.
void set_lane_picking(const helix::ui::WidgetRef slot_widgets[], int n, const UnitViewArt* art) {
    int32_t pitch = INT32_MAX;
    for (int i = 1; art && i < n; ++i)
        pitch = std::min<int32_t>(pitch, std::abs(art->outlet[i].x - art->outlet[i - 1].x));
    const bool pick = art && n > 1 && pitch < kMinLaneTapPx;
    spdlog::debug("[AmsDetail] Lane taps: {} lanes at a {} px pitch, {}", n,
                  pitch == INT32_MAX ? 0 : pitch, pick ? "picked from a list" : "each its own");
    for (int i = 0; i < n; ++i)
        if (slot_widgets[i])
            lv_obj_set_clickable(slot_widgets[i], !pick);
    // The slots' row lies over the drawing and would take the tap itself.
    if (n > 0 && slot_widgets[0])
        lv_obj_set_clickable(lv_obj_get_parent(slot_widgets[0]), !pick);
    lv_obj_t* drawing = s_tray.art_obj.get();
    if (!drawing)
        return;
    // DECLARATIVE_OK: the drawing is created in C++; it takes the tap only where lanes are narrow
    lv_obj_remove_event_cb(drawing, pick_lane_cb);
    lv_obj_remove_event_cb(drawing, helix::ui::ams_detail_view_long_pressed_cb);
    lv_obj_set_clickable(drawing, pick);
    if (pick) {
        lv_obj_add_event_cb(drawing, pick_lane_cb, LV_EVENT_CLICKED, nullptr);
        // A hold opens the unit's colors here too, as it does on the slots' row.
        lv_obj_add_event_cb(drawing, helix::ui::ams_detail_view_long_pressed_cb,
                            LV_EVENT_LONG_PRESSED, nullptr);
    }
}

} // namespace

namespace {

/// Hooks the tray's draw callbacks onto @p w's widgets. This runs on every panel rebuild, so
/// remove-then-add is what keeps it idempotent: lv_obj_remove_event_cb() strips every prior
/// registration of that callback function, leaving exactly one after the add. Neither caller
/// invokes this from inside a draw dispatch of these objects, so mutating their event lists
/// here is safe.
void attach_tray_draw_cbs(const AmsDetailWidgets& w) {
    lv_obj_remove_event_cb(w.slot_grid, tray_back_draw_cb);
    lv_obj_add_event_cb(w.slot_grid, tray_back_draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_remove_event_cb(w.slot_tray, tray_front_draw_cb);
    lv_obj_add_event_cb(w.slot_tray, tray_front_draw_cb, LV_EVENT_DRAW_POST, nullptr);
    if (w.labels_layer) {
        lv_obj_remove_event_cb(w.labels_layer, leader_draw_cb);
        lv_obj_add_event_cb(w.labels_layer, leader_draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    }
    // The pill's readings arrive after it is placed and change its size: it is placed again.
    if (w.env_indicator) {
        lv_obj_remove_event_cb(w.env_indicator, env_pill_resized_cb);
        lv_obj_add_event_cb(w.env_indicator, env_pill_resized_cb, LV_EVENT_SIZE_CHANGED, nullptr);
    }
}

/// The spools as laid out, measured from rest (the art view shifts each spool's holder onto its
/// lane's outlet): each front-plane centre's x in @p cx (S/2 left of the drawn one), their mean
/// centre y and their size. False when a slot has no spool to measure.
bool measure_spools(const helix::ui::WidgetRef slot_widgets[], int n, lv_obj_t* container,
                    lv_point_t origin, float* cx, float& cy_mean, int32_t& spool_size) {
    for (int i = 0; i < n; ++i) {
        if (lv_obj_t* holder =
                slot_widgets[i] ? ui_ams_slot_get_spool_container(slot_widgets[i]) : nullptr)
            lv_obj_set_style_translate_x(holder, 0, LV_PART_MAIN);
    }
    lv_obj_update_layout(container);
    float cy_sum = 0;
    spool_size = 0;
    for (int i = 0; i < n; ++i) {
        float y = 0;
        if (!slot_widgets[i] || !spool_centre(slot_widgets[i], origin, cx[i], y, spool_size))
            return false;
        cy_sum += y;
    }
    cy_mean = cy_sum / n;
    return true;
}

/// Where the lanes feed heads of their own, the heads below carry the tool tags, and a tag over
/// a spool needs room to read as its own: twice its width of the row (@p spacing). Closer, the
/// tags crowd each other and the labels, and give way to the heads'.
void fit_tool_tags(const helix::ui::WidgetRef slot_widgets[], int n, int unit_index,
                   float spacing) {
    auto* backend = helix::AmsState::instance().get_backend();
    const helix::PathTopology topo =
        backend
            ? (unit_index >= 0 ? backend->get_unit_topology(unit_index) : backend->get_topology())
            : helix::PathTopology::HUB;
    const bool heads_carry_tags =
        topo == helix::PathTopology::PARALLEL || topo == helix::PathTopology::MIXED;
    for (int i = 0; i < n; ++i) {
        lv_obj_t* tag = ui_ams_slot_get_tool_badge(slot_widgets[i]);
        if (!tag)
            continue;
        lv_obj_update_layout(tag);
        const bool fits =
            !heads_carry_tags || n < 2 || 2.0f * (float)lv_obj_get_width(tag) <= spacing;
        // DECLARATIVE_OK: measured layout; the tags step aside where the lanes crowd them
        lv_obj_set_style_opa(tag, fits ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
    }
}

/// The generic tray's front wall: the slot grid's height over this, never under 20 px.
constexpr float kGenericFrontWallMin = 20.0f;
constexpr float kGenericFrontWallDivisor = 6.0f;

/// The tray box under spools @p size px, laid out at @p cx (front-plane centres) and
/// @p cy_mean, in @p shell's housing (null: the generic box, or a @p loose unit's plain open
/// tray). Fills in the lanes' x and their lids' half width in s_tray; @p spacing is the lanes'
/// pitch.
tray::TrayBox tray_box_for(const tray::UnitShell* shell, bool loose, float size, const float* cx,
                           int n, float cy_mean, lv_obj_t* slot_grid, float& spacing, float& half) {
    const float flange_ry = tray::kSpoolFlangeRadius * size;
    tray::TrayBox box{};
    box.depth = tray::box_depth(size);
    box.rise = tray::box_rise(box.depth);
    const float shell_scale = size / tray::kShellReferenceSpool;
    // The tray under loose spools has a back wall as low as its front, so its ends are level.
    box.back_extra = shell   ? shell->back_extra_px * shell_scale
                     : loose ? 0.0f
                             : (float)theme_manager_get_spacing("space_md");
    const float skew = tray::kDepthSkew * box.depth;
    for (int i = 0; i < n; ++i)
        s_tray.lane_x[i] = cx[i] - skew / 2;
    spacing = n > 1 ? s_tray.lane_x[1] - s_tray.lane_x[0] : tray::spool_pitch(size);
    half = tray::lane_lid_half_width(spacing, box);
    // The spools stand on the floor: their mid-depth centre is RISE/2 above the
    // front-plane centre, whose flange bottom sits the floor gap above FB.
    box.fb = cy_mean + flange_ry + tray::spool_floor_gap(shell, shell_scale) + box.rise / 2;
    lv_obj_update_layout(slot_grid);
    // The tray under loose spools stands half the generic box's height.
    const float generic_h =
        std::max(kGenericFrontWallMin, lv_obj_get_height(slot_grid) / kGenericFrontWallDivisor);
    const float front_h = shell   ? shell->front_wall_px * shell_scale
                          : loose ? generic_h / 2.0f
                                  : generic_h;
    box.ft = box.fb - front_h;
    // A unit with a box per lane ends its base with the outer boxes; every other
    // unit clears its end spools' flanges.
    const float cap = shell && shell->lid_color ? std::max(half, tray::end_cap_width(shell, size))
                                                : tray::end_cap_width(shell, size);
    box.fl = s_tray.lane_x[0] - cap;
    box.fr = s_tray.lane_x[n - 1] + cap;
    return box;
}

/// The lid's height over @p box: the generic lid's, or the crest of @p shell's domes.
float lid_height_for(const tray::UnitShell* shell, const tray::TrayBox& box, float size) {
    if (!shell)
        return tray::lid_height(box, tray::kSpoolFlangeRadius * size);
    float crest = 0;
    for (int i = 0; i < shell->dome_n; ++i)
        crest = std::max(crest, shell->dome[i].height_px);
    return crest * (size / tray::kShellReferenceSpool) - box.back_extra / 2.0f;
}

/// Over a drawn unit: each spool's holder moves onto its lane's outlet column (the path reads
/// each lane's column there), so no tube runs over the unit, and each slot's tap band leans with
/// its drawn lane.
void apply_art_view(const helix::ui::WidgetRef slot_widgets[], int n, lv_point_t origin,
                    const UnitViewArt& art) {
    for (int i = 0; i < n; ++i) {
        if (lv_obj_t* holder = ui_ams_slot_get_spool_container(slot_widgets[i])) {
            lv_area_t ha;
            lv_obj_get_coords(holder, &ha);
            // DECLARATIVE_OK: measured layout; the path reads each lane's column here
            lv_obj_set_style_translate_x(holder, origin.x + art.outlet[i].x - (ha.x1 + ha.x2) / 2,
                                         LV_PART_MAIN);
        }
    }
    helix::ui::AmsLaneLine lines[kAmsDetailMaxSlots];
    for (int i = 0; i < n; ++i) {
        lines[i] = {origin.x + (art.lane[i].x1 + art.lane[i].x2) / 2,
                    origin.y + (art.lane[i].y1 + art.lane[i].y2) / 2, origin.x + art.outlet[i].x,
                    origin.y + art.outlet[i].y};
    }
    for (int i = 0; i < n; ++i) {
        lv_area_t sa;
        lv_obj_get_coords(slot_widgets[i], &sa);
        helix::ui::ams_slot_set_hit_band(
            slot_widgets[i], helix::ui::ams_slot_lane_hit_band(lines, i, n, sa.x1, sa.y1, sa.x2));
        // Over the drawing a press lights the lane itself (slot_pressed_cb), not the slot's
        // box, which is wider than the lane.
        // DECLARATIVE_OK: measured layout; the drawn lane stands in for the slot's box
        lv_obj_set_style_bg_opa(slot_widgets[i], LV_OPA_TRANSP, LV_PART_MAIN | LV_STATE_PRESSED);
    }
}

/// Moves each slot's own labels (material, name, lane humidity) so the material label's bottom
/// stands at @p label_bottom: the lanes whose labels are not on the labels layer.
void place_slot_labels(const helix::ui::WidgetRef slot_widgets[], int n, int32_t label_bottom) {
    for (int i = 0; i < n; ++i) {
        lv_obj_t* label = lv_obj_find_by_name(slot_widgets[i], "material_label");
        if (!label)
            continue;
        lv_obj_set_style_translate_y(label, 0, LV_PART_MAIN);
        lv_obj_update_layout(label);
        lv_area_t la;
        lv_obj_get_coords(label, &la);
        const int32_t dy = label_bottom - la.y2;
        lv_obj_set_style_translate_y(label, dy, LV_PART_MAIN);
        if (lv_obj_t* name = lv_obj_find_by_name(slot_widgets[i], "name_label"))
            lv_obj_set_style_translate_y(name, dy, LV_PART_MAIN);
        if (lv_obj_t* row = ui_ams_slot_get_lane_humidity(slot_widgets[i]))
            lv_obj_set_style_translate_y(row, dy, LV_PART_MAIN);
    }
}

/// Lays the labels layer's labels out over the unit, their bottoms at @p label_bottom, each over
/// its lane (@p art's, else its spool at @p cx), their ticks down to the spool's top
/// (@p spool_top). Returns how far they rise past the container's top at @p origin, 0 when
/// they clear it.
int32_t place_layer_labels(lv_obj_t* labels_layer, int n, lv_point_t origin, int32_t label_bottom,
                           const UnitViewArt* art, const float* cx, float spool_top) {
    lv_obj_set_style_translate_y(labels_layer, 0, LV_PART_MAIN);
    s_tray.labels_layer = labels_layer;
    s_tray.label_bottom = label_bottom;
    const float spool_top_y = spool_top - 2;
    for (int i = 0; i < n; ++i) {
        s_tray.label_x[i] = art ? (art->lane[i].x1 + art->lane[i].x2 + 1) / 2.0f : cx[i];
        s_tray.tick_end_y[i] = art ? (float)art->lane[i].y1 - 2 : spool_top_y;
    }
    const int32_t highest = place_unit_labels();
    return highest != INT32_MAX && highest < origin.y ? origin.y - highest : 0;
}

/// Each lane's number badge: on art that marks the part at each outlet (a sensor block), just
/// right of that mark and level with it, shrinking to stay clear of the next lane's mark and
/// the drawing's end; on other art alone on the unit's front face, centered over its outlet
/// just above the foot, in one row, a number wider than the outlets' pitch shrinking to fit it;
/// otherwise just right of its tube, inside its bay. Returns the rightmost badge's end, which
/// the environment pill clears.
float place_lane_badges(lv_obj_t* badge_layer, const helix::ui::WidgetRef slot_widgets[], int n,
                        lv_point_t origin, const UnitViewArt* art, const tray::TrayBox& box,
                        const float* cx, float spacing) {
    // Narrower than the pitch, so neighbors never touch; and kArtBadgePitchShare of it,
    // leaving the drawn outlet tabs between lanes in view, but not below kArtBadgeMinFit for
    // that, where the number stops reading. Outlets packed closer than a readable number (a
    // collet row, top fittings) take a small dot in the number's state colors instead, in the
    // same row; the lane picker shows the numbers.
    constexpr float kArtBadgePitchShare = 0.55f;
    constexpr float kArtBadgeMinFit = 0.7f;
    constexpr float kArtBadgeDot = 8.0f;
    // A badge on art stands its height's half plus this share of it, scaled, above the outlet.
    constexpr float kArtBadgeLift = 0.75f;
    lv_area_t layer;
    lv_obj_get_coords(badge_layer, &layer);
    const float inset = (float)theme_manager_get_spacing("space_xxs");
    float pitch = INFINITY;
    for (int i = 1; art && i < n; ++i)
        pitch = std::min(pitch, (float)std::abs(art->outlet[i].x - art->outlet[i - 1].x));
    // On art the badge grows with the drawing, by the view scale that sizes it; elsewhere it
    // keeps the theme's size.
    const LaneBadgeLook look = art ? lane_badge_look(badge_layer) : LaneBadgeLook{};
    float badge_end = 0;
    for (int i = 0; i < n; ++i) {
        lv_obj_t* badge = ui_ams_slot_get_status_badge(slot_widgets[i]);
        if (!badge)
            continue;
        // A badge left in its slot is laid out by the slot, at the theme's size.
        if (lv_obj_get_parent(badge) != badge_layer) {
            ui_ams_slot_set_badge_size(slot_widgets[i], 0, nullptr);
            continue;
        }
        ui_ams_slot_set_badge_size(slot_widgets[i], look.d, look.font);
        lv_obj_update_layout(badge);
        const float bw = (float)lv_obj_get_width(badge);
        const float bh = (float)lv_obj_get_height(badge);
        // Where the drawing marks the part at the outlet (a sensor block), the badge stands just
        // right of it, clear of it and of the next lane's mark or the drawing's end. Lanes too
        // tight beside the mark for even the dot keep the badge over the outlet instead, sized by
        // the outlets' pitch, so every lane still shows one.
        bool beside = art && art->marked[i] && bw > 0;
        tray::BadgeBesideMark next_to{};
        if (beside) {
            const lv_area_t& m = art->mark[i];
            const float right = i + 1 < n && art->marked[i + 1] ? (float)art->mark[i + 1].x1
                                                                : (float)art->drawn.x2 + 1;
            const float mid = (float)(m.y1 + m.y2 + 1) / 2.0f;
            next_to = tray::badge_beside_mark((float)m.x2 + 1, mid, bw, bh, inset, right);
            if (next_to.scale < kArtBadgeMinFit)
                next_to = tray::badge_beside_mark((float)m.x2 + 1, mid, bw, bh, inset, right,
                                                  kArtBadgeDot / std::max(bw, bh),
                                                  kArtBadgeDot * bw / std::max(bw, bh));
            beside = next_to.fits;
        }
        const bool dot = beside ? next_to.scale < kArtBadgeMinFit
                                : art && bw > 0 && (pitch - inset) / bw < kArtBadgeMinFit;
        const float fit =
            beside            ? next_to.scale
            : !art || bw <= 0 ? 1.0f
            : dot             ? std::min(kArtBadgeDot, pitch - inset) / std::max(bw, bh)
                              : std::min({1.0f, (pitch - inset) / bw,
                                          std::max(kArtBadgeMinFit, kArtBadgePitchShare * pitch / bw)});
        if (lv_obj_t* number = lv_obj_find_by_name(badge, "slot_badge_label")) {
            // DECLARATIVE_OK: measured layout; a dot carries no number
            lv_obj_set_style_opa(number, dot ? LV_OPA_TRANSP : LV_OPA_COVER, LV_PART_MAIN);
        }
        // DECLARATIVE_OK: measured layout; the number shrinks to the drawn outlets' pitch
        lv_obj_set_style_transform_pivot_x(badge, (int32_t)(bw / 2), LV_PART_MAIN);
        lv_obj_set_style_transform_pivot_y(badge, (int32_t)(bh / 2), LV_PART_MAIN);
        lv_obj_set_style_transform_scale(badge, (int32_t)std::lround(fit * LV_SCALE_NONE),
                                         LV_PART_MAIN);
        const tray::PointF p =
            beside ? next_to.origin
            : art  ? tray::PointF{(float)art->outlet[i].x - bw / 2,
                                 (float)art->outlet[i].y - (0.5f + kArtBadgeLift * fit) * bh}
                   : tray::lane_badge_origin(box, cx[i], std::min(spacing / 2.0f, bw + 2 * inset),
                                             bw, bh, inset);
        badge_end = std::max(badge_end, p.x + bw + inset);
        // The badge's own translate offsets it from its position.
        lv_obj_set_pos(badge,
                       origin.x + (int32_t)std::lround(p.x) - layer.x1 -
                           lv_obj_get_style_translate_x(badge, LV_PART_MAIN),
                       origin.y + (int32_t)std::lround(p.y) - layer.y1 -
                           lv_obj_get_style_translate_y(badge, LV_PART_MAIN));
    }
    return badge_end;
}

/// Records where the environment pill stands against the unit and places it: on art in the
/// labels' row over the unit, right-justified, where that holds it whole, else at the drawing's
/// right end level with its foot, inside what shows of the view either way; in a housing low and
/// tucked over the end of the body, where it covers neither a spool nor the lid's outline; in
/// the generic box as tall as the box, right of the lanes' badges (@p badge_end).
void place_env_pill(lv_obj_t* pill, lv_point_t origin, const UnitViewArt* art, bool shell,
                    const tray::TrayBox& box, float top, float badge_end) {
    s_tray.env_indicator = pill;
    EnvPillPlan& plan = s_tray.env_pill;
    plan = {};
    plan.valid = pill != nullptr;
    const int32_t tuck = theme_manager_get_spacing("space_sm");
    if (art) {
        plan.left = origin.x +
                    std::max<int32_t>(art->drawn.x2 - tuck, (int32_t)std::lround(badge_end) + tuck);
        plan.y = origin.y + art->drawn.y2 + tuck;
        plan.from_bottom = true;
        plan.in_view = true;
        plan.over_unit = true;
    } else if (shell) {
        plan.left =
            origin.x + (int32_t)std::lround(tray::pill_left_x(box, badge_end + tuck)) - tuck;
        plan.y = origin.y + (int32_t)std::lround(box.fb) + tuck;
        plan.from_bottom = true;
        plan.in_row = true;
    } else {
        const int32_t pill_top = origin.y + (int32_t)std::lround(top);
        const int32_t pill_bottom = origin.y + (int32_t)std::lround(box.fb);
        plan.left = origin.x + (int32_t)std::lround(tray::pill_left_x(box, badge_end));
        plan.y = pill_top;
        plan.height = std::max<int32_t>(1, pill_bottom - pill_top + 1);
        plan.in_row = true;
    }
    record_env_pill_plan(plan, pill);
}

/// ams_detail_update_tray(), once. Labels that would rise past the container's top push the
/// row down instead: the slots take the shortfall as top padding and, when @p may_push_labels,
/// the tray is laid out once more with the labels in their room.
void lay_out_tray(AmsDetailWidgets& w, const helix::ui::WidgetRef slot_widgets[], int slot_count,
                  int unit_index, bool may_push_labels) {
    if (!w.slot_tray || !w.slot_grid)
        return;
    s_tray.valid = false;
    s_tray.leader_count = 0;
    // The compact badge form belongs to the labels' layout, which lays it out again below.
    for (int i = 0; i < slot_count; ++i)
        ui_ams_slot_set_tool_compact(slot_widgets[i].get(), false);
    if (unit_index != s_tray.unit_index)
        s_tray.pressed_lane = -1;
    lv_obj_t* container = lv_obj_get_parent(w.slot_grid);

    if (!draws_tray()) {
        // The tray is a draw-hook canvas; this renderer decides per unit
        // whether it has anything to draw.
        lv_obj_set_hidden(w.slot_tray, true); // DECLARATIVE_OK: draw-hook canvas
        if (!container || !slot_widgets || slot_count <= 0)
            return;
        const int n = std::min(slot_count, kAmsDetailMaxSlots);
        // A unit drawn before this one leaves its drawing in the container.
        s_tray.art = false;
        show_unit_view_art_spools(container, slot_widgets, n, false);
        show_lane_humidity(slot_widgets, n, unit_lid_mode(unit_index));
        lv_obj_update_layout(container);
        place_env_pill_beside_spools(w.env_indicator, container, slot_widgets, n);
        return;
    }
    lv_obj_set_hidden(w.slot_tray, false); // DECLARATIVE_OK: as above
    attach_tray_draw_cbs(w);
    if (!container || !slot_widgets || slot_count <= 0)
        return;
    const int n = std::min(slot_count, kAmsDetailMaxSlots);

    const tray::LidMode climate_lid = unit_lid_mode(unit_index);
    const tray::UnitShell* found = view_shell(unit_index, climate_lid != tray::LidMode::None);
    // A unit that stands in front of loose spools leaves them the plain, open tray.
    const bool loose = found && found->plain_tray;
    const tray::UnitShell* shell = loose ? nullptr : found;
    const tray::LidMode lid = shell   ? tray::lid_mode(*shell)
                              : loose ? tray::LidMode::None
                                      : climate_lid;
    show_lane_humidity(slot_widgets, n, lid);
    lv_obj_update_layout(container);
    lv_area_t c;
    lv_obj_get_coords(container, &c);
    const lv_point_t origin = {c.x1, c.y1};

    float cx[kAmsDetailMaxSlots], cy_mean = 0;
    int32_t spool_size = 0;
    if (!measure_spools(slot_widgets, n, container, origin, cx, cy_mean, spool_size))
        return;
    const float size = (float)spool_size;
    float spacing = 0, half = 0;
    tray::TrayBox box =
        tray_box_for(shell, loose, size, cx, n, cy_mean, w.slot_grid, spacing, half);
    fit_tool_tags(slot_widgets, n, unit_index, spacing);

    s_tray.lid = lid;
    s_tray.lid_h = lid_height_for(shell, box, size);
    s_tray.shell = shell;
    s_tray.spool_size = size;
    note_drawn_spool_size((int32_t)size);
    s_tray.lane_half = half;
    s_tray.lane_count = n;
    s_tray.box = box;
    s_tray.container = container;
    s_tray.slot_grid = w.slot_grid;
    s_tray.slot_tray = w.slot_tray;
    s_tray.badge_layer = w.badge_layer;
    s_tray.env_indicator = w.env_indicator;
    s_tray.valid = true;

    UnitViewArt drawn;
    s_tray.unit_index = unit_index;
    for (int i = 0; i < n; ++i)
        s_tray.slot[i] = slot_widgets[i].get();
    s_tray.art = place_unit_view_art(container, slot_widgets, n, unit_index, cx, cy_mean, drawn);
    refresh_tray_colors();
    const UnitViewArt* art = s_tray.art ? &drawn : nullptr;
    if (art) {
        // The path's lanes start at the drawing's foot.
        box.fb = (float)art->drawn.y2;
        s_tray.box.fb = box.fb;
        apply_art_view(slot_widgets, n, origin, *art);
    }
    set_lane_picking(slot_widgets, n, art);

    // Labels sit space_md above the unit's top, lane humidity above them.
    // Without a lid the spools rise above the back wall; the labels clear both.
    const float spool_top = cy_mean - tray::kSpoolFlangeRadius * size;
    const float top = art ? (float)art->drawn.y1
                      : lid != tray::LidMode::None
                          ? tray::unit_top_y(box, s_tray.lid_h, true)
                          : std::min(tray::unit_top_y(box, 0, false), spool_top);
    const int32_t label_bottom =
        origin.y + (int32_t)std::lround(top) - theme_manager_get_spacing("space_md");
    if (!w.labels_layer || lv_obj_get_child_count(w.labels_layer) == 0) {
        place_slot_labels(slot_widgets, n, label_bottom);
    } else {
        const int32_t shortfall =
            place_layer_labels(w.labels_layer, n, origin, label_bottom, art, cx, spool_top);
        if (may_push_labels && shortfall > 0) {
            for (int i = 0; i < n; ++i) {
                // DECLARATIVE_OK: measured layout; room above the drawn unit for its labels
                lv_obj_set_style_pad_top(slot_widgets[i],
                                         lv_obj_get_style_pad_top(slot_widgets[i], LV_PART_MAIN) +
                                             shortfall,
                                         LV_PART_MAIN);
            }
            lay_out_tray(w, slot_widgets, slot_count, unit_index, false);
            return;
        }
    }
    place_tool_badges();
    // A lane that fills or empties lays the labels out again (unit_view_lane_changed).
    for (int i = 0; i < n; ++i) {
        if (lv_obj_t* spool = lv_obj_find_by_name(slot_widgets[i], "lane_spool"))
            helix::ui::ams_lane_spool_set_listener(spool, unit_view_lane_changed, nullptr);
    }
    // An empty lane's badge shows a "+" only where no drawing marks its bay.
    if (w.badge_layer)
        s_tray.badge_plus = !art;
    refresh_unit_view_marks();
    const float badge_end = w.badge_layer ? place_lane_badges(w.badge_layer, slot_widgets, n,
                                                              origin, art, box, cx, spacing)
                                          : 0.0f;
    place_env_pill(w.env_indicator, origin, art, shell != nullptr, box, top, badge_end);

    lv_obj_invalidate(container);
    spdlog::debug("[AmsDetail] Tray: box x {:.1f}..{:.1f} y {:.1f}..{:.1f}, depth {:.1f}, lid {}",
                  box.fl, box.fr, box.ft, box.fb, box.depth, static_cast<int>(s_tray.lid));
}

} // namespace

void ams_detail_update_tray(AmsDetailWidgets& w, const helix::ui::WidgetRef slot_widgets[],
                            int slot_count, int unit_index) {
    lay_out_tray(w, slot_widgets, slot_count, unit_index, true);
}

bool helix::ui::ams_detail_lay_out_unit(AmsDetailWidgets& w,
                                        const helix::ui::WidgetRef slot_widgets[], int slot_count,
                                        int unit_index, lv_obj_t* canvas, int& passes,
                                        const std::function<void()>& relayout) {
    bool relaid = false;
    {
        // The drawing is flattened once, when the outermost pass ends, at the size the passes
        // settle at: each flat image decodes every layer, seconds on a slow board.
        const helix::ui::UnitArtFlattenHold hold;
        ams_detail_update_tray(w, slot_widgets, slot_count, unit_index);
        if (helix::ui::ams_detail_sync_lane_entry(canvas, w.slot_grid) &&
            passes < helix::ui::kAmsDetailMaxRelayoutPasses) {
            ++passes;
            relayout();
            --passes;
            relaid = true;
        }
    }
    // The pill stands clear of the drawing's outline, read from its flat image.
    update_env_pill();
    return relaid;
}

bool ams_detail_setup_path_canvas(lv_obj_t* canvas, lv_obj_t* slot_grid, int unit_index) {
    if (!canvas)
        return false;

    auto* backend = helix::AmsState::instance().get_backend();
    const auto info = helix::AmsState::instance().system_info();
    if (!backend || !info)
        return false;

    return ams_detail_setup_path_canvas(canvas, slot_grid, unit_index, backend, *info);
}

// NAMESPACE_OK: an overload of the global three-argument ams_detail_setup_path_canvas
bool ams_detail_setup_path_canvas(lv_obj_t* canvas, lv_obj_t* slot_grid, int unit_index,
                                  const helix::AmsBackend* backend,
                                  const helix::AmsSystemInfo& info) {
    if (!canvas || !backend)
        return false;

    // A unit-scoped view asks its own unit; the all-units view any unit.
    if (unit_index >= 0 && unit_index < static_cast<int>(info.units.size())) {
        const auto& unit = info.units[unit_index];
        ui_filament_path_canvas_set_hub_sensor(canvas, unit.has_hub_sensor,
                                               unit.hub_sensor_triggered);
    } else {
        ui_filament_path_canvas_set_hub_sensor(
            canvas,
            std::any_of(info.units.begin(), info.units.end(),
                        [](const helix::AmsUnit& u) { return u.has_hub_sensor; }),
            std::any_of(info.units.begin(), info.units.end(),
                        [](const helix::AmsUnit& u) { return u.hub_sensor_triggered; }));
    }

    // Hide the bypass path for backends that don't support it (e.g. tool
    // changers) — and on AFC while bypass is disengaged, since AFC reports a
    // virtual bypass whether or not one is wired (#1229).
    ui_filament_path_canvas_set_show_bypass(canvas,
                                            helix::ui::bypass_node_visible_for(backend, info));
    // A unit with a bypass keeps its room shown or not, so engaging it moves nothing.
    ui_filament_path_canvas_set_bypass_room(canvas, helix::bypass_available_for(info));
    // Only a selector's hub has actions behind a tap; the others are a plain box.
    ui_filament_path_canvas_set_hub_actions(canvas, backend->supports_gate_select());

    // Determine slot count and offset for this unit
    int slot_count = info.total_slots;
    int slot_offset = 0;
    if (unit_index >= 0 && unit_index < static_cast<int>(info.units.size())) {
        slot_count = info.units[unit_index].slot_count;
        slot_offset = info.units[unit_index].first_slot_global_index;
    }

    ui_filament_path_canvas_set_slot_count(canvas, slot_count);
    helix::PathTopology topo =
        (unit_index >= 0) ? backend->get_unit_topology(unit_index) : backend->get_topology();
    // A passthrough selector with an on-head combiner draws as the merge fan
    // with the hub at the toolhead: the slots ARE the selector's per-lane
    // outputs, and each tube runs the full height to the combiner.
    if (backend->hub_on_toolhead())
        topo = helix::PathTopology::HUB;
    // A unit's enclosed and open drawings merge their lanes alike, so no climate lookup.
    const tray::UnitShell* drawn_unit = view_shell(info, unit_index, false);
    const bool carriage = drawn_unit && drawn_unit->carriage_n > 0;
    topo = helix::ui::fpath::combined_topology(
        drawn_unit ? drawn_unit->combiner : tray::Combiner::Absent, carriage, topo);
    ui_filament_path_canvas_set_topology(canvas, static_cast<int>(topo));
    ui_filament_path_canvas_set_hub_on_toolhead(canvas, backend->hub_on_toolhead());
    ui_filament_path_canvas_set_port_block(canvas, drawn_unit && drawn_unit->port_block);
    // Only the gate counts the art exists for draw it.
    const tray::RailFaceArt* rail = drawn_unit && helix::ui::fpath::unit_art_drawn(topo, carriage)
                                        ? tray::unit_shell_face_art(*drawn_unit, slot_count)
                                        : nullptr;
    ui_filament_path_canvas_set_selector_rail(canvas, rail ? drawn_unit->id : nullptr, rail,
                                              carriage);
    // A unit the overview joins to no nozzle (an unwired hub) ends at its hub
    // here too: the overview's own rule decides both. A hub mounted on the head feeds
    // it by construction, and the all-units view always reaches a toolhead.
    const bool linear_hub = topo == helix::PathTopology::HUB || topo == helix::PathTopology::LINEAR;
    const bool feeds_toolhead = !linear_hub || unit_index < 0 || backend->hub_on_toolhead() ||
                                helix::ui::unit_feeds_toolhead(info, backend, unit_index);
    ui_filament_path_canvas_set_feeds_toolhead(canvas, feeds_toolhead);

    // A unit-scoped view asks its own unit; the all-units view asks whether any has one.
    bool has_toolhead_sensor = false;
    bool toolhead_reads = false;
    if (unit_index >= 0 && unit_index < static_cast<int>(info.units.size())) {
        has_toolhead_sensor = info.units[unit_index].has_toolhead_sensor;
        toolhead_reads = info.units[unit_index].toolhead_sensor_triggered;
    } else {
        has_toolhead_sensor =
            std::any_of(info.units.begin(), info.units.end(),
                        [](const helix::AmsUnit& u) { return u.has_toolhead_sensor; });
        toolhead_reads =
            std::any_of(info.units.begin(), info.units.end(),
                        [](const helix::AmsUnit& u) { return u.toolhead_sensor_triggered; });
    }
    ui_filament_path_canvas_set_toolhead_sensor(canvas, has_toolhead_sensor, toolhead_reads);

    // Pass slot_grid reference so draw callback can read actual slot positions
    // at render time — avoids setup-vs-draw timing mismatches across breakpoints.
    bool relayout = false;
    if (slot_grid) {
        ui_filament_path_canvas_set_slot_grid(canvas, slot_grid);
        relayout = helix::ui::ams_detail_sync_lane_entry(canvas, slot_grid);

        // Still set slot_width/overlap as fallback for get_slot_x() computed positions
        lv_obj_t* slot_area = lv_obj_get_parent(slot_grid);
        lv_obj_update_layout(slot_area);
        int32_t available_width = lv_obj_get_content_width(slot_area);
        auto layout = helix::ui::ams_detail_slot_layout(available_width, slot_count);
        ui_filament_path_canvas_set_slot_width(canvas, layout.slot_width);
        ui_filament_path_canvas_set_slot_overlap(canvas, layout.overlap);
    }

    // Map active slot to local index for unit-scoped views. A unit the current lane is not in
    // still owns its trunk when one of its lanes is through the hub, seated in its own tool.
    int active_slot = info.path_active_slot();
    helix::PathSegment segment = backend->get_filament_segment();
    if (unit_index >= 0) {
        int local_active = active_slot - slot_offset;
        active_slot = (local_active >= 0 && local_active < slot_count) ? local_active : -1;
        const helix::ui::UnitLane own =
            active_slot < 0 && unit_index < static_cast<int>(info.units.size())
                ? helix::ui::unit_furthest_lane(*backend, info.units[unit_index])
                : helix::ui::UnitLane{};
        if (own.segment > helix::PathSegment::HUB) {
            active_slot = own.global - slot_offset;
            segment = own.segment;
        }
    }
    ui_filament_path_canvas_set_active_slot(canvas, active_slot);
    // A lane an operation works without seating it (one being ejected) streams on its own run.
    {
        const int local = info.operation_working_slot - slot_offset;
        const bool own = local >= 0 && local < slot_count && local != active_slot;
        ui_filament_path_canvas_set_working_slot(canvas, own ? local : -1);
    }
    // A lane the unit moves filament along on its own (staging, an eject) streams on its run.
    {
        int moving = -1;
        helix::LaneMotion motion = helix::LaneMotion::None;
        for (int i = 0; i < slot_count && moving < 0; ++i) {
            const helix::LaneMotion m = backend->get_slot_info(slot_offset + i).motion;
            if (m != helix::LaneMotion::None) {
                moving = i;
                motion = m;
            }
        }
        ui_filament_path_canvas_set_lane_motion(canvas, moving, static_cast<int>(motion));
    }

    int global_active = (unit_index >= 0) ? active_slot + slot_offset : active_slot;
    if (global_active >= 0) {
        helix::SlotInfo slot_info = backend->get_slot_info(global_active);
        ui_filament_path_canvas_set_filament_color(canvas, slot_info.color_rgb);
    }

    // Clear eject mode once the eject operation has completed (action returned
    // to IDLE and filament is no longer in the lane).
    helix::AmsAction action = backend->get_current_action();
    if (action == helix::AmsAction::IDLE) {
        ui_filament_path_canvas_set_eject_mode(canvas, false);
    }
    // Before the segment: the slide it starts flows the operation's way.
    ui_filament_path_canvas_set_action(canvas, static_cast<int>(action));

#if HELIX_HAS_PATH_SENSORS
    // The path's sensors on the active lane: never draw the tip past one that reads empty, and
    // mark the bands they speak for.
    {
        const helix::AmsState& ams = helix::AmsState::instance();
        const int judged = ams.path_truth_slot();
        const int local = unit_index >= 0 ? judged - slot_offset : judged;
        if (judged >= 0 && local == active_slot && local >= 0 && local < slot_count) {
            segment = ams.path_truth().drawn;
            const helix::PathSensorMarks marks =
                helix::path_sensor_marks(ams.path_truth_route(), ams.path_truth());
            helix::ui::filament_path_canvas_set_sensor_marks(canvas, local, marks);
        } else {
            helix::ui::filament_path_canvas_set_sensor_marks(canvas, -1, {});
        }
    }
#endif
    ui_filament_path_canvas_set_filament_segment(canvas, static_cast<int>(segment));

    {
        const helix::IGateSelector* const gates = backend->as<helix::IGateSelector>();
        ui_filament_path_canvas_set_bowden_fill(
            canvas,
            helix::ui::ams_detail_bowden_fill(action, gates ? gates->get_bowden_progress() : -1));
        ui_filament_path_canvas_set_bowden_move_ms(canvas, info.bowden_move_ms);
    }

    // The system's error, only when it belongs to this view's unit.
    helix::PathSegment error_seg = backend->infer_error_segment();
    if (!helix::ui::ams_detail_error_in_view(info, unit_index, error_seg))
        error_seg = helix::PathSegment::NONE;
    ui_filament_path_canvas_set_error_segment(canvas, static_cast<int>(error_seg));

    // Set per-slot prep and load sensor capability flags
    for (int i = 0; i < slot_count; ++i) {
        ui_filament_path_canvas_set_slot_prep_sensor(
            canvas, i, backend->slot_has_prep_sensor(slot_offset + i));
        const helix::ILoadSensorPlace* const place = backend->as<helix::ILoadSensorPlace>();
        using helix::ui::LoadSensorPlace;
        ui_filament_path_canvas_set_slot_load_sensor(
            canvas, i,
            !backend->slot_has_load_sensor(slot_offset + i)       ? LoadSensorPlace::None
            : place && place->load_sensor_at_hub(slot_offset + i) ? LoadSensorPlace::HubInlet
                                                                  : LoadSensorPlace::LaneExit);
        const auto& err = backend->get_slot_info(slot_offset + i).error;
        ui_filament_path_canvas_set_slot_error(
            canvas, i, err.has_value() && err->severity == helix::SlotError::ERROR);
    }

    // Plumb per-slot metadata (mapped_tool, hub routing) to the path canvas.
    if (unit_index >= 0 && unit_index < static_cast<int>(info.units.size())) {
        const auto& unit = info.units[unit_index];
        for (int i = 0; i < slot_count; ++i) {
            int gi = slot_offset + i;
            helix::SlotInfo slot = backend->get_slot_info(gi);
            ui_filament_path_canvas_set_slot_mapped_tool(canvas, i, slot.mapped_tool);
            if (i < static_cast<int>(unit.lane_is_hub_routed.size())) {
                ui_filament_path_canvas_set_slot_hub_routed(canvas, i, unit.lane_is_hub_routed[i]);
            }
        }
    }

    // Each lane's toolhead badge names the head it feeds, as every other
    // surface naming that head does: in a unit's view and the whole-system one.
    {
        std::vector<std::string> head_badges(static_cast<size_t>(slot_count));
        for (int i = 0; i < slot_count; ++i) {
            head_badges[static_cast<size_t>(i)] =
                helix::ui::active_slot_head_badge_label(*backend, info, slot_offset + i);
        }
        std::vector<const char*> badge_text;
        badge_text.reserve(head_badges.size());
        for (const std::string& badge : head_badges) {
            badge_text.push_back(badge.c_str());
        }
        ui_filament_path_canvas_set_head_badges(canvas, badge_text.data(), slot_count);
        // Each lane's head is drawn in the colors saved for its own extruder.
        std::vector<std::string> head_extruders(static_cast<size_t>(slot_count));
        for (int i = 0; i < slot_count; ++i)
            head_extruders[static_cast<size_t>(i)] =
                helix::ui::active_slot_head_extruder(*backend, info, slot_offset + i);
        ui_filament_path_canvas_set_head_extruders(canvas, head_extruders);
    }

    // Set per-slot filament states (using local indices for unit-scoped views).
    // Every slot is set, empty ones too, so an update that changes nothing
    // repaints nothing.
    for (int i = 0; i < slot_count; ++i) {
        int global_idx = i + slot_offset;
        helix::PathSegment slot_seg = backend->get_slot_filament_segment(global_idx);
        uint32_t color = 0x808080;
        helix::SlotInfo slot_info;
        if (slot_seg != helix::PathSegment::NONE) {
            slot_info = backend->get_slot_info(global_idx);
            color = slot_info.color_rgb;
        }
        ui_filament_path_canvas_set_slot_filament(canvas, i, static_cast<int>(slot_seg), color);
        ui_filament_path_canvas_set_slot_ink(canvas, i, slot_info.multi_color_hexes.c_str(),
                                             slot_info.color_mode.c_str());
        const std::string caption = helix::ui::upstream_lane_caption(info, *backend, global_idx);
        ui_filament_path_canvas_set_slot_upstream(canvas, i,
                                                  caption.empty() ? nullptr : caption.c_str());
    }

    // The buffer box: a unit buffer's health, a system buffer's motion, or a
    // filament pressure sensor, tinted by the buffer bands.
    const helix::ui::BufferBoxState box = helix::ui::ams_detail_buffer_box(info, unit_index);
    ui_filament_path_canvas_set_buffer_fault_state(canvas, box.fault);
    ui_filament_path_canvas_set_buffer_info(canvas, box.present, box.state, box.label);
    ui_filament_path_canvas_set_buffer_bias(canvas, box.bias);

    // Set external spool color and assignment state. Only while bypass is
    // actually engaged: an assigned external spool is not in the filament path
    // until it is selected, and drawing it anyway put a loaded lane's material
    // on the bypass node (#1229 defect 5).
    auto ext_spool = helix::AmsState::instance().get_external_spool_info();
    const bool show_bypass_spool = ext_spool.has_value() && feeds_toolhead &&
                                   helix::ui::bypass_node_visible_for(backend, info);
    ui_filament_path_canvas_set_bypass_has_spool(canvas, show_bypass_spool);
    if (show_bypass_spool) {
        ui_filament_path_canvas_set_bypass_color(canvas, ext_spool->color_rgb);
    }

    lv_area_t toolhead{}, canvas_area{};
    const bool has_toolhead = ui_filament_path_canvas_get_toolhead_box(canvas, &toolhead);
    lv_obj_get_coords(canvas, &canvas_area);
    spdlog::debug("[AmsDetail] Path canvas configured: slots={}, unit={}, canvas y {}..{}, "
                  "toolhead y {}..{}",
                  slot_count, unit_index, canvas_area.y1, canvas_area.y2,
                  has_toolhead ? toolhead.y1 : -1, has_toolhead ? toolhead.y2 : -1);
    return relayout;
}

void ams_detail_pre_show_env_indicator(AmsDetailWidgets& w, int unit_index) {
    if (!w.env_indicator)
        return;

    const int u = (unit_index >= 0) ? unit_index : 0; // -1 == whole/single-unit → unit 0
    helix::AmsState::instance().set_detail_env_unit(u);
    lv_obj_set_user_data(w.env_indicator, reinterpret_cast<void*>(static_cast<intptr_t>(u)));

    // Shown ahead of its first reading, so the row that sizes the slots keeps its width;
    // ams_env_ind_detail_visible takes over from the next reading on.
    auto* backend = helix::AmsState::instance().get_backend();
    // The pill floats over the unit view. Beside a drawn unit it stands at the drawing's foot
    // (ams_detail_update_tray()) and the row keeps no room for it, so the unit centers over the
    // path's hub; a unit the view draws no art for at its lane count (a wide selector rail)
    // keeps the pill's width in the row, room beside the spools.
    const auto info = helix::AmsState::instance().system_info();
    bool art = false;
    for (size_t i = 0; info && i < info->units.size(); ++i)
        art |= info->units[i].unit_index == u &&
               unit_view_draws_art(*info, (int)i, info->units[i].slot_count);
    if (backend && backend->has_environment_sensors()) {
        lv_obj_set_hidden(w.env_indicator, false); // DECLARATIVE_OK: layout
        spdlog::debug("[AmsDetail] Pre-showed env indicator for unit {}", u);
    } else {
        lv_obj_set_hidden(w.env_indicator, true); // DECLARATIVE_OK: as above
    }
    reserve_env_pill_room(w.env_indicator, !art);
}

// Shared Context-Menu Dispatch

namespace helix {
namespace ui {

void ams_detail_view_long_pressed_cb(lv_event_t* e) {
    lv_indev_t* indev = lv_event_get_indev(e);
    if (!indev)
        return;
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    const int unit = ams_detail_drawn_unit_at(lv_event_get_target_obj(e), point);
    // A hold that opens the colors is not also a tap on the lane under it.
    if (unit >= 0 && open_unit_colors(unit))
        end_press(e);
}

int ams_detail_drawn_unit_at(lv_obj_t* pressed, lv_point_t point) {
    lv_obj_t* art = s_tray.art ? s_tray.art_obj.get() : nullptr;
    lv_area_t drawn;
    if (!art || lv_obj_is_hidden(art) || !unit_art_drawn_area(art, drawn))
        return -1;
    // The drawing stands in the same container as the slots' row: a press elsewhere is
    // another view's.
    lv_obj_t* view = lv_obj_get_parent(art);
    lv_obj_t* in = pressed;
    while (in && in != view)
        in = lv_obj_get_parent(in);
    if (!in)
        return -1;
    lv_area_t box;
    lv_obj_get_coords(art, &box);
    lv_area_move(&drawn, box.x1, box.y1);
    if (point.x < drawn.x1 || point.x > drawn.x2 || point.y < drawn.y1 || point.y > drawn.y2)
        return -1;
    const auto info = AmsState::instance().system_info();
    return info ? view_unit(*info, s_tray.unit_index) : -1;
}

BufferBoxState ams_detail_buffer_box(const AmsSystemInfo& info, int unit_index) {
    BufferBoxState box;
    // A unit's buffer describes one unit: the one asked for, else the one the
    // system reading came from. Without one, a buffer serving the whole system.
    const auto motion_state = [](BufferMotion m) {
        return m == BufferMotion::Compressed ? 1 : m == BufferMotion::Expanded ? 2 : 0;
    };
    const AmsUnit* unit = info.get_unit(buffer_view_unit(info, unit_index));
    if (unit && unit->buffer_health) {
        const BufferHealth& h = *unit->buffer_health;
        box.present = true;
        box.state = motion_state(h.motion);
        box.fault = static_cast<int>(buffer_fault_status(h));
    }
    if (!box.present && info.system_buffer_motion) {
        box.present = true;
        box.state = motion_state(*info.system_buffer_motion);
    }

    const BufferReading reading = buffer_reading(info, unit_index);
    if (reading.source == BufferSource::Fps) {
        box.present = true;
        box.label = "FPS"; // i18n: do not translate - hardware abbreviation
    }
    if (reading.is_fill()) {
        // One-sided pressure: only the rails tint, and there is no bias to
        // interpolate a color from.
        box.fault = std::max(box.fault, static_cast<int>(reading.status));
        if (box.fault == 0) {
            box.fault = -1; // regulating: nothing to color
        }
        box.bias = buffer_position(reading);
    } else if (reading.has_slider) {
        box.bias = reading.bias;
        box.fault = std::max(box.fault, static_cast<int>(reading.status));
    } else if (reading.source == BufferSource::Fps && box.fault == 0) {
        box.fault = -1; // no set point: nothing to judge the pressure against
    }
    return box;
}

UnitLane unit_furthest_lane(const AmsBackend& backend, const AmsUnit& unit) {
    UnitLane lane;
    for (int s = 0; s < unit.slot_count; ++s) {
        const int global = unit.first_slot_global_index + s;
        const PathSegment seg = backend.get_slot_filament_segment(global);
        if (seg > lane.segment)
            lane = {global, seg, backend.get_slot_info(global).color_rgb};
    }
    return lane;
}

std::string clear_slot_refusal(int slot) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (slot == kExternalSpoolSlot || !backend) {
        return {};
    }
    // The menu greys its Clear button for this case, but a caller can hold a
    // menu built before the print started, so the guard here is the authority:
    // the lane a job is drawing from is the lane whose material and colour the
    // print's own surfaces are displaying (prestonbrown/helixscreen#1661).
    if (clear_spool_blocked_by_print(get_printer_state().print_state().get_print_lifecycle(),
                                     backend->slot_is_actively_loaded(slot))) {
        return clear_spool_blocked_hint(helix::lane_noun_for(*backend, slot), slot);
    }
    return backend->clear_spool_refusal(slot);
}

AmsError start_slot_clear(int slot, SlotClear& clear) {
    clear.slot = slot;
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return AmsError(AmsResult::NO_AMS_DETECTED, "no AMS backend",
                        lv_tr("Multi-Filament System not available"));
    }
    if (const std::string refusal = clear_slot_refusal(slot); !refusal.empty()) {
        spdlog::info("[AMS] Clear of slot {} refused: {}", slot, refusal);
        return AmsError(AmsResult::WRONG_STATE, "clear refused", refusal, "", slot);
    }

    // Clear spool assignment: reset material/color/spool data, keep slot status.
    // Routed through AmsState::commit_slot_edit so the Spoolman server's
    // active spool and the identity cache clear too: a spool left active
    // server-side is re-asserted into the UI on the next start. The
    // PRE-WIPE info is passed as `original` because the commit's unlink
    // arm keys off original.spoolman_id.
    clear.original = backend->get_slot_info(slot);
    clear.cleared = clear.original;
    helix::ams::blank_slot_filament(
        clear.cleared,
        helix::ams::KeptOnClear{.material = false, .color = false, .temperatures = false});
    return AmsState::instance().commit_slot_edit(slot, clear.original, clear.cleared);
}

namespace {
void notify_slot_cleared(int slot) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    NOTIFY_INFO(lv_tr("{} spool cleared"),
                active_tool_lane_label(helix::lane_noun_for(*backend, slot), slot));
}
} // namespace

void finish_slot_clear(const SlotClear& clear) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }
    helix::ui::offer_edit_follow_up(clear.slot, clear.original, clear.cleared);
    // The commit clears what an edit can state - and, unlinked, a
    // colour pick, a typed weight or a colour name never engages as a
    // clear, so the statement leaves the lane's standing user record
    // holding them. Dropping that record whole is what makes the live
    // lane read what a restart would show (prestonbrown/helixscreen#1661).
    // A partial commit has already written HelixScreen's own layer and
    // its message says so, so the record drops for it too.
    // clear_slot_override() carries no server unlink and no ToolState
    // clear, which is why it rides behind the commit, never instead
    // of it. Backends whose firmware keeps its own per-slot profile
    // clear that here too.
    backend->clear_slot_override(clear.slot);
    notify_slot_cleared(clear.slot);
}

bool clear_slot_spool(int slot, bool record_only) {
    if (const std::string refusal = clear_slot_refusal(slot); !refusal.empty()) {
        NOTIFY_WARNING("{}", refusal);
        return false;
    }
    // The external spool is not one of the backend's lanes: apply_user_edit()
    // refuses its index, and a printer with no filament system has one too, so
    // it clears through its own store.
    if (slot == kExternalSpoolSlot) {
        AmsState::instance().clear_external_spool(
            [](helix::ams::PendingOutcome outcome, const std::string& reason) {
                if (outcome == helix::ams::PendingOutcome::Echoed) {
                    NOTIFY_INFO(lv_tr("External spool cleared"));
                } else {
                    NOTIFY_WARNING("{}", helix::ui::not_saved_message(outcome, reason));
                }
            });
        return true;
    }
    SlotClear clear;
    const AmsError error =
        record_only ? AmsState::instance().drop_slot_record(slot) : start_slot_clear(slot, clear);
    const bool cleared = error.success() || error.partially_applied;
    if (cleared && record_only) {
        notify_slot_cleared(slot);
    } else if (cleared) {
        finish_slot_clear(clear);
    }
    if (!error.success()) {
        notify_ams_error(error, lv_tr("Clear failed"));
    }
    return cleared;
}

bool ams_dispatch_backend_action(AmsContextMenu::MenuAction action, int slot, lv_obj_t* path_canvas,
                                 std::function<void(int slot)> load_back) {
    using MenuAction = AmsContextMenu::MenuAction;

    switch (action) {
    case MenuAction::EJECT:
    case MenuAction::RECOVER_POSITION:
    case MenuAction::CHECK_GATE:
    case MenuAction::PRELOAD:
    case MenuAction::FEED_FILAMENT:
    case MenuAction::LOAD_MEASURED:
    case MenuAction::CLEAR_SPOOL:
    case MenuAction::MOUNT:
    case MenuAction::PARK:
    case MenuAction::CLEAR_FAULT:
    case MenuAction::MARK_AVAILABLE:
    case MenuAction::SCAN_RFID:
        break;
    default:
        return false; // caller's own switch owns it
    }

    // This function is public and takes a raw slot index, so the bypass sentinel
    // reaches it. The external spool is not one of the backend's lanes: it carries
    // no number to name, apply_user_edit() refuses the index, and a printer with no
    // filament system has one too, so it clears through its own store first.
    if (action == MenuAction::CLEAR_SPOOL && slot == kExternalSpoolSlot) {
        (void)clear_slot_spool(slot);
        return true;
    }

    auto* backend = helix::AmsState::instance().get_backend();
    if (!backend) {
        NOTIFY_WARNING(lv_tr("Multi-Filament System not available"));
        return true;
    }

    switch (action) {
    case MenuAction::EJECT: {
        // Flip the canvas before the call: a backend that dispatches
        // asynchronously animates while in flight, and the error arm below
        // undoes it for the refusals that return synchronously.
        if (path_canvas) {
            ui_filament_path_canvas_set_eject_mode(path_canvas, true);
        }
        AmsError error = backend->eject_lane(slot);
        if (error.result != AmsResult::SUCCESS) {
            notify_ams_error(error, lv_tr("Eject failed"));
            if (path_canvas) {
                ui_filament_path_canvas_set_eject_mode(path_canvas, false);
            }
            break;
        }
        (void)AmsLanePullOutModal::offer_after_unload(*backend, slot, std::move(load_back));
        break;
    }

    case MenuAction::RECOVER_POSITION: {
        ILaneRecovery* const recovery = backend->as<ILaneRecovery>();
        AmsError error =
            recovery ? recovery->recover_lane_position(slot)
                     : AmsErrorHelper::not_supported("Lane position recovery not supported");
        if (error.result != AmsResult::SUCCESS) {
            notify_ams_error(error, lv_tr("Recovery failed"));
        }
        break;
    }

    case MenuAction::CLEAR_FAULT: {
        AmsError error = backend->clear_fault(slot);
        if (error.result != AmsResult::SUCCESS) {
            notify_ams_error(error, lv_tr("Clear failed"));
        }
        break;
    }

    case MenuAction::MOUNT: {
        // The toolhead tap's own verdict: refusals and the paused-job
        // confirmation are the same as from any other tool control.
        if (const auto head = backend->head_for_slot(slot)) {
            offer_tool_change(get_printer_state(), *head);
        }
        break;
    }

    case MenuAction::PARK:
        request_tool_park(get_printer_state());
        break;

    case MenuAction::CHECK_GATE: {
        IGateSelector* const gates = backend->as<IGateSelector>();
        AmsError error = gates ? gates->check_gate(slot)
                               : AmsErrorHelper::not_supported("Gate check not supported");
        if (error.result != AmsResult::SUCCESS) {
            notify_ams_error(error, lv_tr("Check slot failed"));
        }
        break;
    }

    case MenuAction::MARK_AVAILABLE: {
        IGateSelector* const gates = backend->as<IGateSelector>();
        AmsError error = gates ? gates->mark_gate_available(slot)
                               : AmsErrorHelper::not_supported("Mark available not supported");
        if (error.result != AmsResult::SUCCESS) {
            notify_ams_error(error, lv_tr("Mark available failed"));
        }
        break;
    }

    case MenuAction::SCAN_RFID: {
        IRfidScan* const rfid = backend->as<IRfidScan>();
        AmsError error =
            rfid ? rfid->scan_rfid_tag(slot) : AmsErrorHelper::not_supported("RFID scan");
        if (error.result != AmsResult::SUCCESS) {
            notify_ams_error(error, lv_tr("Tag scan failed"));
        }
        break;
    }

    case MenuAction::PRELOAD: {
        IGateSelector* const gates = backend->as<IGateSelector>();
        AmsError error = gates ? gates->preload_lane(slot)
                               : AmsErrorHelper::not_supported("Lane preload not supported");
        if (error.result != AmsResult::SUCCESS) {
            notify_ams_error(error, lv_tr("Preload failed"));
        }
        break;
    }

    case MenuAction::FEED_FILAMENT:
        AmsLaneFeedOverlay::show_for(slot, std::move(load_back));
        break;

    case MenuAction::LOAD_MEASURED: {
        auto measured = [slot]() {
            AmsBackend* live = AmsState::instance().get_backend();
            if (!live) {
                return;
            }
            AmsError error = live->load_filament_measured(slot);
            if (error.result != AmsResult::SUCCESS) {
                notify_ams_error(error, lv_tr("Load failed"));
            }
        };
        if (!helix::ui::ask_load_material(backend, slot, measured)) {
            measured();
        }
        break;
    }

    case MenuAction::CLEAR_SPOOL:
        (void)clear_slot_spool(slot);
        break;

    default:
        break; // unreachable: filtered by the guard switch above
    }

    return true;
}

namespace {

/// What a lane showed when its "same spool?" notice went up, keyed by slot.
/// Clear acts only while the lane still shows it: a later read or edit has
/// already answered the question the notice asked.
struct InsertOfferSnapshot {
    std::string material;
    uint32_t color_rgb = kAmsDefaultSlotColor;
    LinkedSpool link;

    static InsertOfferSnapshot of(const SlotInfo& info) {
        return {info.material, info.color_rgb, spool_link_of(info)};
    }
    bool operator==(const InsertOfferSnapshot& o) const {
        return material == o.material && color_rgb == o.color_rgb && link == o.link;
    }
};

struct InsertOffer {
    InsertOfferSnapshot shown;
    std::chrono::steady_clock::time_point asked_at;
    std::string firmware_material; ///< Empty for an insert
    std::function<void()> same_spool;
};

/// A flapping gate sensor reports an insert on every rising edge, so the same
/// lane, still showing the same details, is asked about at most once per this
/// window. Without it, each flap re-raises a notice the user just dismissed.
constexpr auto kInsertOfferQuiet = std::chrono::minutes(5);

std::unordered_map<int, InsertOffer>& insert_offers() {
    static std::unordered_map<int, InsertOffer> offers;
    return offers;
}

std::unordered_set<int>& insert_prompt_claims() {
    static std::unordered_set<int> claims;
    return claims;
}

void clear_if_lane_unchanged(int slot) {
    auto& offers = insert_offers();
    const auto it = offers.find(slot);
    if (it == offers.end()) {
        return;
    }
    const InsertOfferSnapshot shown = it->second.shown;
    const bool record_only = !it->second.firmware_material.empty();
    offers.erase(it);
    auto* backend = helix::AmsState::instance().get_backend();
    if (!backend || !(InsertOfferSnapshot::of(backend->get_slot_info(slot)) == shown)) {
        spdlog::debug("[AMS] Slot {} changed since the same-spool notice; Clear ignored", slot);
        return;
    }
    if (record_only) {
        (void)clear_slot_spool(slot, record_only);
        return;
    }
    ams_dispatch_backend_action(AmsContextMenu::MenuAction::CLEAR_SPOOL, slot, nullptr);
}

/// The notice's X: the lane still holds the spool its record describes.
void keep_lane_record(int slot) {
    auto& offers = insert_offers();
    const auto it = offers.find(slot);
    // An insert's answer is remembered by the offer itself, for its quiet time.
    if (it == offers.end() || it->second.firmware_material.empty()) {
        return;
    }
    const auto same_spool = std::move(it->second.same_spool);
    offers.erase(it);
    if (same_spool) {
        same_spool();
    }
}

void on_insert_offer_clear(void* user_data) {
    clear_if_lane_unchanged(static_cast<int>(reinterpret_cast<intptr_t>(user_data)));
}

void on_insert_offer_closed(void* user_data) {
    keep_lane_record(static_cast<int>(reinterpret_cast<intptr_t>(user_data)));
}

} // namespace

void reset_insert_offers_for_test() {
    insert_offers().clear();
    insert_prompt_claims().clear();
}

void claim_insert_prompt(int slot) {
    insert_prompt_claims().insert(slot);
}

void release_insert_prompt(int slot) {
    insert_prompt_claims().erase(slot);
}

void release_all_insert_prompts() {
    insert_prompt_claims().clear();
}

bool insert_prompt_claimed(int slot) {
    return insert_prompt_claims().count(slot) != 0;
}

void offer_clear_after_unverified_insert(int slot, const std::string& firmware_material,
                                         std::function<void()> same_spool) {
    if (insert_prompt_claimed(slot)) {
        spdlog::debug("[AMS] Slot {} insert belongs to the slot editor; no same-spool notice",
                      slot);
        return;
    }
    // Only the plain insert question has a switch: a changed material is a warning.
    if (firmware_material.empty() && !SettingsManager::instance().get_ams_ask_same_spool()) {
        return;
    }
    auto* backend = helix::AmsState::instance().get_backend();
    if (!backend ||
        clear_spool_blocked_by_print(get_printer_state().print_state().get_print_lifecycle(),
                                     backend->slot_is_actively_loaded(slot)) ||
        !backend->clear_spool_refusal(slot).empty()) {
        return;
    }
    // A lane with no details has nothing the new spool could contradict.
    const SlotInfo info = backend->get_slot_info(slot);
    if (!info.has_filament_info() && !has_tracked_spool(info)) {
        return;
    }
    const auto snapshot = InsertOfferSnapshot::of(info);
    const auto now = std::chrono::steady_clock::now();
    auto& offers = insert_offers();
    const auto it = offers.find(slot);
    // An insert has its question already while one about a changed material is open.
    if (it != offers.end() && it->second.shown == snapshot &&
        (firmware_material.empty() || it->second.firmware_material == firmware_material) &&
        now - it->second.asked_at < kInsertOfferQuiet) {
        spdlog::debug("[AMS] Slot {} same-spool notice already asked; not re-raised", slot);
        return;
    }
    // The slot rides in user_data by value: the toast can outlive any object
    // that could own it, and the dispatch re-checks every guard at tap time.
    void* const lane = reinterpret_cast<void*>(static_cast<intptr_t>(slot));
    if (it != offers.end() && it->second.firmware_material.empty() && !firmware_material.empty()) {
        // An identical notice only restarts the open one, which would keep the
        // insert's dismiss timer.
        ToastManager::instance().hide(on_insert_offer_clear, lane);
    }
    offers[slot] = {snapshot, now, firmware_material, std::move(same_spool)};
    const std::string message =
        fmt::format(lv_tr("Same spool in {}? Tap Clear if it is a new one."),
                    active_tool_lane_label(helix::lane_noun_for(*backend, slot), slot));
    // A changed material can be days old when someone reaches the screen, so
    // that question waits; an insert has its user standing at the printer.
    ToastManager::instance().show_with_action(
        ToastSeverity::INFO, message.c_str(), lv_tr("Clear"), on_insert_offer_clear, lane,
        firmware_material.empty() ? 10000 : 0, on_insert_offer_closed);
}

namespace {
const UiRequestRegistration s_insert_offer_registration{
    UiRequestKind::OfferClearAfterUnverifiedInsert, [](const UiRequest& request) {
        offer_clear_after_unverified_insert(request.slot, request.text, request.declined);
    }};
} // namespace

} // namespace ui
} // namespace helix
