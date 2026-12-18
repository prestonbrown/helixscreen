// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_bypass_spool_widget.h"

#include "ui_ams_lane_spool.h"
#include "ui_spool_canvas.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_bypass_policy.h"
#include "ams_state.h"
#include "filament_tube_stroker.h"
#include "settings_manager.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <cstring>
#include <string>

namespace helix::ui {

bool bypass_node_visible_for(const AmsBackend* backend) {
    if (backend == nullptr) {
        return false;
    }
    return bypass_node_visible_for(backend, backend->get_system_info());
}

bool bypass_node_visible_for(const AmsBackend* backend, const AmsSystemInfo& info) {
    if (backend == nullptr) {
        return false;
    }
    return bypass_node_visible(helix::bypass_available_for(info), backend->is_bypass_active(),
                               backend->bypass_is_virtual(),
                               SettingsManager::instance().get_ams_always_show_bypass_spool());
}

bool bypass_filament_at_toolhead(const AmsSystemInfo& info) {
    return info.supports_bypass && info.current_slot == -2 && info.filament_loaded;
}

void bypass_spool_sync_from_state(BypassSpoolWidgets& w) {
    if (!w.valid()) {
        return;
    }
    bypass_spool_sync_from_state(w, bypass_node_visible_for(AmsState::instance().get_backend()));
}

void bypass_spool_sync_from_state(BypassSpoolWidgets& w, bool show) {
    if (!w.valid()) {
        return;
    }
    auto& ams = AmsState::instance();
    // On AFC the node is removed entirely while bypass is disengaged (#1229).
    bypass_spool_set_visible(w, show);
    if (!show) {
        return;
    }
    if (auto ext = ams.get_external_spool_info()) {
        bypass_spool_set_filament(w, *ext);
        bypass_spool_set_has_spool(w, true);
        bypass_spool_set_material(w, ext->material.c_str());
    } else {
        bypass_spool_set_color(w, kBypassNoSpoolRgb);
        bypass_spool_set_has_spool(w, false);
        bypass_spool_set_material(w, "");
    }
    // The glow a lane spool wears when it is the active node - bypass IS a node
    // on the path, and while it is engaged it is the one feeding the toolhead.
    bypass_spool_set_active(w, lv_subject_get_int(ams.get_bypass_active_subject()) != 0);
}

void bypass_spool_set_visible(BypassSpoolWidgets& w, bool visible) {
    // The labels are siblings of the card, not children, so each has to be
    // hidden individually or a stray "Bypass" caption survives the card.
    //
    // Asymmetric on purpose: hiding covers material_label too, but showing does
    // NOT unhide it — bypass_spool_set_material() owns that one and keeps it
    // hidden while the material string is empty. Force-showing it here would
    // resurrect an empty label the moment the node came back.
    lv_obj_t* const always[] = {w.box, w.bypass_label};
    for (lv_obj_t* part : always) {
        if (part == nullptr) {
            continue;
        }
        if (visible) {
            lv_obj_set_hidden(part, false);
        } else {
            lv_obj_set_hidden(part, true);
        }
    }

    if (!visible && w.material_label != nullptr) {
        lv_obj_set_hidden(w.material_label, true);
    }
    if (!visible && w.leader != nullptr) {
        lv_obj_set_hidden(w.leader, true);
    }
}

namespace {
constexpr int32_t kBoxPad = 4;
constexpr int32_t kLabelGap = 4;
constexpr int32_t kLabelHeight = 16;
// The room the tube's turn takes between the spool and the merge line, and between the
// line and the "Bypass" label under it.
constexpr int32_t kTubeDrop = 10;
constexpr int32_t kTubeClear = 8;
// The part names bypass_spool_area() finds the overlay by among its parent's children;
// bypass_spool_box.xml names the card.
constexpr const char* kBoxName = "bypass_spool_box";
constexpr const char* kMaterialLabelName = "bypass_material_label";

/// The leader's dots, down its own column, sized for the spool in its user data.
void leader_draw_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    const float x = (float)(lv_area_get_width(&a) / 2);
    const tray::PointF pts[2] = {{x, 0.0f}, {x, (float)(lv_area_get_height(&a) - 1)}};
    draw_leader(layer, {a.x1, a.y1}, pts, 2, (int32_t)(intptr_t)lv_obj_get_user_data(obj));
}

/// Runs the leader from under the material name down to the spool's drawn top, as a lane's
/// label's leader runs to its spool; hidden with the name or where they touch.
void place_leader(BypassSpoolWidgets& w) {
    if (!w.leader || !w.box)
        return;
    const bool named =
        w.material_label && !lv_obj_is_hidden(w.box) && !lv_obj_is_hidden(w.material_label);
    int32_t top = 0, bottom = -1;
    // Down the spool's middle column.
    const int32_t mid = w.spool_size / 2;
    const int32_t cx = lv_obj_get_style_x(w.box, LV_PART_MAIN) + kBoxPad + mid;
    if (named) {
        lv_obj_update_layout(w.material_label);
        top = lv_obj_get_style_y(w.material_label, LV_PART_MAIN) +
              lv_obj_get_height(w.material_label);
        const int32_t rim =
            spool_canvas_silhouette_edge(w.spool_canvas, SilhouetteSide::Top, mid - 1, mid + 1);
        bottom = lv_obj_get_style_y(w.box, LV_PART_MAIN) + kBoxPad + std::max<int32_t>(0, rim) - 2;
    }
    if (bottom - top < 2) {
        lv_obj_set_hidden(w.leader, true); // DECLARATIVE_OK: follows the measured name and spool
        return;
    }
    // DECLARATIVE_OK: measured layout; the leader spans the gap between two placed parts
    lv_obj_set_pos(w.leader, cx - 1, top);
    lv_obj_set_size(w.leader, 3, bottom - top + 1);
    lv_obj_set_user_data(w.leader, (void*)(intptr_t)w.spool_size);
    lv_obj_set_hidden(w.leader, false); // DECLARATIVE_OK: as above
}
} // namespace

int32_t bypass_spool_bottom_above_merge() {
    return kTubeDrop + kBoxPad;
}

int32_t bypass_spool_label_room() {
    return kLabelHeight + kLabelGap;
}

int32_t bypass_spool_box_size() {
    return bypass_spool_box_size(ams_slot_spool_size());
}

int32_t bypass_spool_box_size(int32_t spool_size) {
    return spool_size + kBoxPad * 2;
}

BypassSpoolSpot
bypass_spool_spot(int32_t lane_spool, int32_t min_spool, const BypassSpoolRoom& room,
                  const std::function<int32_t(int32_t top, int32_t bottom)>& unit_right) {
    for (int32_t spool = std::max(lane_spool, min_spool); spool >= min_spool; --spool) {
        const int32_t box = bypass_spool_box_size(spool);
        const int32_t label_top = room.box_bottom - box - bypass_spool_label_room();
        if (label_top < room.top)
            continue;
        const int32_t unit = unit_right(label_top, room.box_bottom - 1);
        const int32_t clear_left = unit == INT32_MIN ? INT32_MIN / 2 : unit + room.gap;
        if (room.right - clear_left < box)
            continue;
        const int32_t cx =
            std::clamp(room.home_cx, clear_left + box / 2, room.right - (box - box / 2));
        return {spool, box, cx};
    }
    BypassSpoolSpot home{min_spool, bypass_spool_box_size(min_spool), room.home_cx};
    home.clear = false;
    return home;
}

BypassSpoolSpot bypass_spool_spot_below(int32_t lane_spool, int32_t min_spool,
                                        const BypassSpoolBelowRoom& room,
                                        const std::function<int32_t(int32_t x)>& unit_bottom) {
    for (int32_t spool = lane_spool; spool > min_spool; --spool) {
        const int32_t box = bypass_spool_box_size(spool);
        const int32_t x1 = room.right - box;
        if (x1 < room.left)
            continue;
        const int32_t unit = unit_bottom(x1 - room.gap);
        const int32_t lowest_top =
            unit == INT32_MIN ? INT32_MIN / 2 : unit + room.gap + bypass_spool_label_room();
        // The tube enters the side clear of the card's rounded corners.
        const int32_t lo = std::max(lowest_top, room.merge_y - box + room.side_entry_clear);
        const int32_t hi = std::min(room.bottom - box, room.merge_y - room.side_entry_clear);
        if (lo > hi)
            continue;
        const int32_t top = std::clamp(room.merge_y - box / 2, lo, hi);
        return {spool, box, x1 + box / 2, top, true};
    }
    // Lower: the card just under the unit with nothing above it, across the merge line, its
    // labels at its left, clear of the hub's column.
    const int32_t box = bypass_spool_box_size(min_spool);
    const int32_t x1 = room.right - box;
    if (x1 - room.gap - room.labels_w >= room.left) {
        const int32_t unit = unit_bottom(x1 - room.gap - room.labels_w);
        // The card and the labels beside it, bottom-aligned with it, stand under the unit.
        const int32_t lowest_top =
            unit == INT32_MIN ? INT32_MIN / 2
                              : unit + room.gap + std::max<int32_t>(0, room.labels_h - box);
        // The labels' top stands clear under the tube that enters the card's side.
        const int32_t labels_clear = room.merge_y + kTubeClear + room.labels_h - box;
        const int32_t lo =
            std::max({lowest_top, labels_clear, room.merge_y - box + room.side_entry_clear});
        const int32_t hi = std::min(room.floor - box, room.merge_y - room.side_entry_clear);
        if (lo <= hi)
            return {min_spool, box, x1 + box / 2, lo, true, true};
    }
    BypassSpoolSpot none{min_spool, bypass_spool_box_size(min_spool), room.right, 0, false};
    none.clear = false;
    return none;
}

BypassSpoolSpot bypass_spool_better(const BypassSpoolSpot& beside, const BypassSpoolSpot& below,
                                    int32_t lane_spool) {
    if (beside.clear != below.clear)
        return beside.clear ? beside : below;
    if (beside.spool >= lane_spool || !below.side_entry || below.spool <= beside.spool)
        return beside;
    return below;
}

int32_t bypass_spool_card_bottom_on(int32_t merge_y) {
    return merge_y - kTubeDrop;
}

namespace {
/// The top of a spool box @p box_size tall standing on the merge line at @p cy.
int32_t box_top_on(int32_t cy, int32_t box_size) {
    return bypass_spool_card_bottom_on(cy) - box_size;
}
} // namespace

bool bypass_spool_area(lv_obj_t* parent, BypassSpoolArea which, lv_area_t* out) {
    if (!parent || !out)
        return false;
    lv_obj_t* box = nullptr;
    lv_obj_t* material = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
        lv_obj_t* child = lv_obj_get_child(parent, (int32_t)i);
        const char* name = lv_obj_get_name(child);
        if (!name)
            continue;
        if (std::strcmp(name, kBoxName) == 0)
            box = child;
        else if (std::strcmp(name, kMaterialLabelName) == 0)
            material = child;
    }
    const bool reserved = which == BypassSpoolArea::Reserved;
    if (!box || (!reserved && lv_obj_is_hidden(box)))
        return false;
    lv_obj_update_layout(parent);
    lv_obj_get_coords(box, out);
    // The room keeps the material label's row above the card, shown or not.
    if (reserved)
        out->y1 -= kLabelHeight + kLabelGap;
    if (material && !lv_obj_is_hidden(material)) {
        lv_area_t m;
        lv_obj_get_coords(material, &m);
        out->x1 = LV_MIN(out->x1, m.x1);
        out->y1 = LV_MIN(out->y1, m.y1);
        out->x2 = LV_MAX(out->x2, m.x2);
        if (!reserved)
            out->y2 = LV_MAX(out->y2, m.y2);
    }
    return true;
}

BypassSpoolWidgets bypass_spool_create(lv_obj_t* parent, lv_event_cb_t on_click, void* user_data) {
    BypassSpoolWidgets w;
    if (!parent) {
        return w;
    }

    const int32_t spool_size = ams_slot_spool_size();
    w.spool_size = spool_size;
    w.box_size = bypass_spool_box_size(spool_size);
    const std::string box_size = std::to_string(w.box_size);
    const char* box_attrs[] = {"size", box_size.c_str(), nullptr};
    w.box = static_cast<lv_obj_t*>(lv_xml_create(parent, "bypass_spool_box", box_attrs));
    if (!w.box) {
        w = {};
        return w;
    }

    // The glow a lane spool wears while it feeds, created first so it draws behind the spool;
    // the card lets it reach past its edges.
    pass_child_overhang(w.box);
    w.glow = spool_glow_create(w.box);
    if (w.glow) {
        // DECLARATIVE_OK: placed and sized with the spool canvas it lights
        lv_obj_set_size(w.glow, spool_size, spool_size);
        lv_obj_set_pos(w.glow, kBoxPad, kBoxPad);
        lv_obj_set_hidden(w.glow, true); // DECLARATIVE_OK: lit by bypass_spool_set_active()
    }
    w.spool_canvas = ui_spool_canvas_create(w.box, spool_size);
    if (!w.spool_canvas) {
        lv_obj_delete(w.box);
        w = {};
        return w;
    }
    // DECLARATIVE_OK: the spool's inset is the card padding bypass_spool_box_size() adds
    lv_obj_set_pos(w.spool_canvas, kBoxPad, kBoxPad);

    if (on_click) {
        lv_obj_set_clickable(w.box, true);
        // DECLARATIVE_OK: each caller's handler takes its own panel as user_data
        lv_obj_add_event_cb(w.box, on_click, LV_EVENT_CLICKED, user_data);
    }

    const char* bypass_attrs[] = {"text", lv_tr("Bypass"), nullptr};
    w.bypass_label =
        static_cast<lv_obj_t*>(lv_xml_create(parent, "bypass_spool_label", bypass_attrs));
    if (w.bypass_label) {
        lv_obj_update_layout(w.bypass_label);
        w.cached_bypass_label_w = lv_obj_get_width(w.bypass_label);
    }

    const char* material_attrs[] = {"label_name", kMaterialLabelName, "hidden", "true", nullptr};
    w.material_label =
        static_cast<lv_obj_t*>(lv_xml_create(parent, "bypass_spool_label", material_attrs));

    w.leader = static_cast<lv_obj_t*>(lv_xml_create(parent, "bypass_spool_leader", nullptr));
    if (w.leader) {
        // DECLARATIVE_OK: draw hook; nothing in XML draws the lanes' dotted leader
        lv_obj_add_event_cb(w.leader, leader_draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    }

    return w;
}

void bypass_spool_destroy(BypassSpoolWidgets& w) {
    if (w.box) {
        lv_obj_delete(w.box);
    }
    if (w.bypass_label) {
        lv_obj_delete(w.bypass_label);
    }
    if (w.material_label) {
        lv_obj_delete(w.material_label);
    }
    if (w.leader) {
        lv_obj_delete(w.leader);
    }
    w = {};
}

void bypass_spool_set_size(BypassSpoolWidgets& w, int32_t spool_size) {
    if (!w.box || !w.spool_canvas || spool_size <= 0 || spool_size == w.spool_size) {
        return;
    }
    w.spool_size = spool_size;
    w.box_size = bypass_spool_box_size(spool_size);
    lv_obj_set_size(w.box, w.box_size, w.box_size);
    ui_spool_canvas_set_size(w.spool_canvas, spool_size);
    if (w.glow) {
        lv_obj_set_size(w.glow, spool_size, spool_size); // DECLARATIVE_OK: as at create
        spool_glow_show(w.glow, w.spool_canvas, spool_size, w.active_applied && w.cached_active,
                        tube_accent());
    }
}

void bypass_spool_set_color(BypassSpoolWidgets& w, uint32_t color_rgb) {
    if (!w.spool_canvas || (w.color_painted && w.cached_color_rgb == color_rgb)) {
        return;
    }
    w.color_painted = true;
    w.cached_color_rgb = color_rgb;
    ui_spool_canvas_set_color(w.spool_canvas, lv_color_hex(color_rgb));
    ui_spool_canvas_redraw(w.spool_canvas);
}

void bypass_spool_set_filament(BypassSpoolWidgets& w, const SlotInfo& slot) {
    if (!w.spool_canvas) {
        return;
    }
    // The canvas dedups on its own render key. The plain-colour cache records
    // the colour but not as painted, so a later plain colour always repaints
    // over the split and finish.
    w.color_painted = false;
    w.cached_color_rgb = slot.color_rgb;
    spool_canvas_set_filament(w.spool_canvas, slot);
}

void bypass_spool_set_has_spool(BypassSpoolWidgets& w, bool has_spool) {
    if (!w.spool_canvas || w.cached_has_spool == has_spool) {
        return;
    }
    w.cached_has_spool = has_spool;
    // The bypass spool is hand-fed and has no weight behind it, so it draws full
    // whenever one is present — same answer as any other unweighed spool.
    ui_spool_canvas_set_fill_level(w.spool_canvas, has_spool ? 1.0f : 0.0f);
    ui_spool_canvas_redraw(w.spool_canvas);
}

void bypass_spool_set_active(BypassSpoolWidgets& w, bool active) {
    if (!w.box || (w.active_applied && w.cached_active == active)) {
        return;
    }
    w.active_applied = true;
    w.cached_active = active;
    spool_glow_show(w.glow, w.spool_canvas, w.spool_size, active, tube_accent());
    // A bypass that is not the path in use ghosts, card and captions alike, the
    // way a lane spool that is assigned but not loaded does.
    for (lv_obj_t* o : {w.box, w.bypass_label, w.material_label, w.leader}) {
        if (o) {
            // DECLARATIVE_OK: the ghost look is the components' user_1 style
            lv_obj_set_state(o, LV_STATE_USER_1, !active);
        }
    }
}

void bypass_spool_set_material(BypassSpoolWidgets& w, const char* material) {
    if (!w.material_label) {
        return;
    }
    const char* m = material ? material : "";
    if (std::strncmp(w.cached_material, m, sizeof(w.cached_material)) == 0) {
        return;
    }
    std::strncpy(w.cached_material, m, sizeof(w.cached_material) - 1);
    w.cached_material[sizeof(w.cached_material) - 1] = '\0';

    // DECLARATIVE_OK: the material is printer text; as a prop a leading '#' reads as a const
    lv_label_set_text(w.material_label, w.cached_material);
    if (w.cached_material[0] == '\0') {
        lv_obj_set_hidden(w.material_label, true);
    } else {
        lv_obj_set_hidden(w.material_label, false);
    }
    place_leader(w);
}

namespace {
void place_card(BypassSpoolWidgets& w, int32_t cx, int32_t box_top, int32_t label_y) {
    if (!w.valid()) {
        return;
    }
    lv_obj_set_pos(w.box, cx - w.box_size / 2, box_top);
    if (w.bypass_label) {
        lv_obj_set_pos(w.bypass_label, cx - w.cached_bypass_label_w / 2, label_y);
    }
    if (w.material_label) {
        // Material text changes — must measure each call.
        lv_obj_update_layout(w.material_label);
        int32_t mat_w = lv_obj_get_width(w.material_label);
        lv_obj_set_pos(w.material_label, cx - mat_w / 2, box_top - kLabelHeight - kLabelGap);
    }
    place_leader(w);
}
} // namespace

void bypass_spool_set_position(BypassSpoolWidgets& w, int32_t cx, int32_t cy) {
    place_card(w, cx, box_top_on(cy, w.box_size), cy + kTubeClear);
}

void bypass_spool_set_card_position(BypassSpoolWidgets& w, int32_t cx, int32_t top,
                                    bool labels_beside) {
    if (!labels_beside) {
        place_card(w, cx, top, top + w.box_size + kTubeClear);
        return;
    }
    if (!w.valid())
        return;
    // At the card's left, bottom-aligned with it, under the tube that enters its side near the
    // top: the material name over "Bypass".
    const int32_t x2 = cx - w.box_size / 2 - kLabelGap;
    const int32_t bottom = top + w.box_size;
    lv_obj_set_pos(w.box, cx - w.box_size / 2, top);
    if (w.bypass_label)
        lv_obj_set_pos(w.bypass_label, x2 - w.cached_bypass_label_w, bottom - kLabelHeight);
    if (w.material_label) {
        lv_obj_update_layout(w.material_label);
        lv_obj_set_pos(w.material_label, x2 - lv_obj_get_width(w.material_label),
                       bottom - 2 * kLabelHeight - kLabelGap);
    }
    place_leader(w);
}

int32_t bypass_spool_labels_height(const BypassSpoolWidgets& w) {
    const bool named = w.material_label && !lv_obj_is_hidden(w.material_label);
    return named ? 2 * kLabelHeight + kLabelGap : kLabelHeight;
}

int32_t bypass_spool_tube_clear() {
    return kTubeClear;
}

int32_t bypass_spool_labels_width(const BypassSpoolWidgets& w) {
    int32_t width = w.cached_bypass_label_w;
    if (w.material_label && !lv_obj_is_hidden(w.material_label)) {
        lv_obj_update_layout(w.material_label);
        width = std::max(width, lv_obj_get_width(w.material_label));
    }
    return width + kLabelGap;
}

int32_t bypass_spool_label_below_room(const BypassSpoolWidgets& w) {
    int32_t h = kLabelHeight;
    if (w.bypass_label) {
        lv_obj_update_layout(w.bypass_label);
        h = std::max(h, lv_obj_get_height(w.bypass_label));
    }
    return kTubeClear + h;
}

} // namespace helix::ui
