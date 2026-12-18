// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "files_widget.h"

#include "ui_event_safety.h"
#include "ui_nav.h"

#include "system/telemetry_manager.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

static void files_tile_clicked_cb(lv_event_t* e);

namespace helix {

void register_files_widget() {
    lv_xml_register_event_cb(nullptr, "files_tile_clicked_cb", files_tile_clicked_cb);
}

} // namespace helix

static void files_tile_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[FilesWidget] files_tile_clicked_cb");
    (void)e;
    // No widget instance reaches this callback, so it records the tap itself.
    TelemetryManager::instance().notify_widget_interaction("files");
    spdlog::info("[FilesWidget] Files tile clicked - opening print files");
    helix::nav::set_active(helix::PanelId::PrintSelect);
    LVGL_SAFE_EVENT_CB_END();
}
