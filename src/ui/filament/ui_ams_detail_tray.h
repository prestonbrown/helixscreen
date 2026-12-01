// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_ams_detail.h"
#include "ui_widget_ref.h"

#include "ams_tray_projection.h"
#include "ams_tray_shell_draw.h"
#include "lvgl/lvgl.h"

// ============================================================================
// Dry-box unit: box, spools on its floor, glass lid
// ============================================================================
// One camera (ams_tray_projection.h) for the spools, their box and the lid.
// The geometry is computed by ams_detail_update_tray() relative to the
// slot_container and drawn by two callbacks: the inside faces behind the
// spools (slot_grid DRAW_MAIN), the front, side and glass in front of them
// (slot_tray DRAW_POST).

namespace helix::ui::ams_tray {

namespace tray = helix::ui::tray;

// Opacities of the faces and glass, dark theme first.
struct TrayOpacities {
    lv_opa_t front, edge, shell, glass, cap, glass_edge;
    float sheen;
};
constexpr TrayOpacities kDarkOpa{140, 140, 204, 15, 36, 153, 0.26f};
constexpr TrayOpacities kLightOpa{140, 153, 204, 13, 26, 140, 0.60f};

struct TrayColors {
    lv_color_t front, wall, floor, back, side, edge, shell, glass, glass_edge;
};

/// Everything the two draw callbacks need, relative to slot_container's origin.
/// One detail view is shown at a time (AmsPanel and AmsOverviewPanel are
/// singletons and each shows one unit), so one copy serves both.
struct TrayState {
    bool valid = false;
    lv_obj_t* container = nullptr; // slot_container the geometry is relative to
    tray::TrayBox box{};
    tray::LidMode lid = tray::LidMode::None;
    float lid_h = 0;
    float lane_half = 0;
    int lane_count = 0;
    float lane_x[kAmsDetailMaxSlots] = {}; // front-plane slot centres
    TrayColors color{};
    TrayOpacities opa = kDarkOpa;
    const tray::UnitShell* shell = nullptr; // nullptr draws the generic box
    helix::UnitColors colors;               // the user's colors for the unit the shell draws
    float spool_size = 0;
    bool art = false;        // the unit's baked art stands in for the tray, which draws nothing
    int32_t art_drawn_h = 0; // the art's drawn height, while it is shown
    bool badge_plus = true;  // an empty lane's number carries its "+" (never on art)
    int pressed_lane = -1;   // the lane a finger is down on, lit while it stays
    helix::ui::WidgetRef art_obj;                  // the drawing, while it is shown
    helix::ui::WidgetRef slot[kAmsDetailMaxSlots]; // the slots it stands under
    int unit_index = -1;
    tray::PointF outlet[kAmsDetailMaxSlots] = {}; // each lane's outlet on the art
    bool lane_loaded[kAmsDetailMaxSlots] = {};
    uint32_t lane_color[kAmsDetailMaxSlots] = {};
    int active_lane = -1;
    // Where the labels over the unit stand, kept so they can be laid out again when a lane
    // fills or empties or its name changes: each lane's spool column and tick end (relative to
    // the container), the nearest row's bottom (absolute), which lanes show a label, and how
    // wide each label's whole name was.
    helix::ui::WidgetRef labels_layer;
    // The rest of the unit view the tray was laid out in, to lay it out again in place.
    helix::ui::WidgetRef slot_grid, slot_tray, badge_layer, env_indicator;
    // How far the environment pill stands raised over its place to clear the bypass spool.
    int32_t env_pill_lift = 0;
    // The rows kept over a drawn unit for its labels (reserved_labels_top()), for the unit, lane
    // count and screen size they were kept for: rows measured on another screen are not this one's.
    int labels_kept_unit = 0;
    int labels_kept_lanes = 0;
    int32_t labels_kept_screen_w = 0;
    int32_t labels_kept_screen_h = 0;
    int label_rows_kept = 0;
    int32_t label_row_h_kept = 0;
    // Over a drawn unit, the environment pill's offset at its place by the unit's foot, where it
    // stands when no room above the last lane holds it (ams_detail_layout::settle_env_pill()).
    bool env_pill_home_valid = false;
    int32_t env_pill_home_dx = 0;
    int32_t env_pill_home_dy = 0;
    int32_t env_pill_home_h = 0; // its height when that place was found: it grows from its foot
    float label_x[kAmsDetailMaxSlots] = {};
    float tick_end_y[kAmsDetailMaxSlots] = {};
    int32_t label_bottom = 0;
    bool label_shown[kAmsDetailMaxSlots] = {};
    int32_t label_whole_w[kAmsDetailMaxSlots] = {};
    // Leaders from the labels above the unit to their spools: label, knee, spool top.
    tray::PointF leader[kAmsDetailMaxSlots][3] = {};
    int leader_count = 0;
};

/// The one TrayState. It lives in zero-initialised storage, so the firmware keeps it
/// in PSRAM .bss: its non-zero defaults would otherwise put the whole object in
/// internal DRAM .data, which comes out of the heap the WiFi driver starts in.
/// It is never destroyed.
extern TrayState& s_tray;

void tray_back_draw_cb(lv_event_t* e);
void tray_front_draw_cb(lv_event_t* e);
/// The labels' dotted leaders, drawn on labels_layer under the labels.
void leader_draw_cb(lv_event_t* e);

} // namespace helix::ui::ams_tray
