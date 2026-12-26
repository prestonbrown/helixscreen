// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "estop_widget.h"

#include "ui_emergency_stop.h"
#include "ui_event_safety.h"
#include "ui_panel_home.h"

#include "system/telemetry_manager.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

static void estop_tile_clicked_cb(lv_event_t* e);

namespace helix {

void register_estop_widget() {
    // Register XML event callback before any XML is parsed
    lv_xml_register_event_cb(nullptr, "estop_tile_clicked_cb", estop_tile_clicked_cb);
}

} // namespace helix

static void estop_tile_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[EStopWidget] estop_tile_clicked_cb");
    (void)e;
    // LVGL clicks on release wherever the finger ends up unless something
    // scrolled, and a page with nothing to scroll to lets a swipe through.
    if (get_global_home_panel().finger_drifted_since_press()) {
        spdlog::info("[EStopWidget] Finger moved since the press - not a tap, ignoring");
        return;
    }
    TelemetryManager::instance().notify_widget_interaction("estop");
    EmergencyStopOverlay::instance().handle_click();
    LVGL_SAFE_EVENT_CB_END();
}
