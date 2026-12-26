// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "estop_widget.h"

#include "ui_emergency_stop.h"
#include "ui_event_safety.h"

#include "system/telemetry_manager.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

static void estop_tile_clicked_cb(lv_event_t* e);

namespace {

/// True when the pointer that delivered @p e is outside the tile's button. A
/// click with no pointer behind it (ctl click) counts as inside.
bool released_outside(lv_event_t* e) {
    lv_indev_t* indev = lv_indev_active();
    if (!indev)
        return false;
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    lv_area_t area;
    lv_obj_get_coords(static_cast<lv_obj_t*>(lv_event_get_current_target(e)), &area);
    return point.x < area.x1 || point.x > area.x2 || point.y < area.y1 || point.y > area.y2;
}

} // namespace

namespace helix {

void register_estop_widget() {
    // Register XML event callback before any XML is parsed
    lv_xml_register_event_cb(nullptr, "estop_tile_clicked_cb", estop_tile_clicked_cb);
}

} // namespace helix

static void estop_tile_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[EStopWidget] estop_tile_clicked_cb");
    // However far a hurried press smears, it counts if it lifts on the tile. A
    // flick can lift outside it before LVGL has read a sample out there.
    if (released_outside(e)) {
        spdlog::info("[EStopWidget] Released outside the tile, ignoring");
        return;
    }
    TelemetryManager::instance().notify_widget_interaction("estop");
    EmergencyStopOverlay::instance().handle_click();
    LVGL_SAFE_EVENT_CB_END();
}
