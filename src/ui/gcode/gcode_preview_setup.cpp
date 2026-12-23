// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_preview_setup.h"

#include "ui_gcode_viewer.h"

#include "app_globals.h"
#include "board_identity.h"
#include "config.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "gcode_render_mode_policy.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"

#include <spdlog/spdlog.h>

#include <cstdlib>

namespace helix::ui {

using helix::gcode_viewer::decide_preview_mode;
using helix::gcode_viewer::PreviewModeDecision;
using helix::gcode_viewer::PreviewModeSource;

namespace {

/// Read the three live ladder sources once and resolve them.
PreviewModeDecision live_preview_mode() {
    const auto* config = get_runtime_config();
    return decide_preview_mode(config ? config->gcode_render_mode : -1,
                               std::getenv("HELIX_GCODE_MODE") != nullptr,
                               DisplaySettingsManager::instance().get_gcode_render_mode());
}

} // namespace

bool preview_cache_is_current(size_t on_disk_bytes, uint64_t expected_bytes) {
    return on_disk_bytes > 0 && (expected_bytes == 0 || on_disk_bytes == expected_bytes);
}

bool apply_preview_render_mode(lv_obj_t* viewer, const char* log_tag) {
    if (!viewer) {
        return false;
    }

    const auto decision = live_preview_mode();

    if (decision.apply) {
        helix::ui::gcode_viewer_set_render_mode(viewer, decision.mode);
    }

    switch (decision.source) {
    case PreviewModeSource::CommandLine:
        spdlog::debug("[{}]   ✓ Set G-code render mode: {} (cmdline)", log_tag,
                      static_cast<int>(decision.mode));
        break;
    case PreviewModeSource::Environment:
        // decide_render_mode() already applied this at widget creation.
        spdlog::debug("[{}]   ✓ G-code render mode: {} (env var)", log_tag,
                      helix::ui::gcode_viewer_is_using_2d_mode(viewer) ? "2D" : "3D");
        break;
    case PreviewModeSource::Settings:
        spdlog::debug("[{}]   ✓ Set G-code render mode: {} (settings)", log_tag,
                      static_cast<int>(decision.mode));
        break;
    case PreviewModeSource::ThumbnailOnly:
        spdlog::debug("[{}]   ✓ G-code render mode: Thumbnail Only (settings)", log_tag);
        break;
    }

    return preview_viewer_enabled();
}

bool preview_waits_for_print() {
    return board::current_info().preview_waits_for_print && preview_mode_is_auto() &&
           job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
}

ObserverGuard init_preview_print_start_observer() {
    return ObserverGuard(
        get_printer_state().print_state().get_job_holds_machine_subject(),
        [](lv_observer_t* /*obs*/, lv_subject_t* subject) {
            if (lv_subject_get_int(subject) == 0) {
                return;
            }
            // Clearing joins the load threads and deletes the spinner, so not inside
            // the notification.
            queue_update("gcode_preview::print_started", []() {
                if (preview_waits_for_print()) {
                    gcode_viewer_clear_all_active();
                }
            });
        },
        nullptr);
}

bool preview_viewer_enabled() {
    return live_preview_mode().uses_viewer() && !preview_waits_for_print();
}

bool preview_fetch_enabled() {
    if (!preview_viewer_enabled()) {
        return false;
    }
    auto* cfg = Config::get_instance();
    return cfg->get<bool>("/display/gcode_3d_enabled", true);
}

bool preview_mode_is_auto() {
    const auto decision = live_preview_mode();
    return decision.source == PreviewModeSource::Settings &&
           decision.mode == GcodeViewerRenderMode::Auto;
}

void set_preview_bottom_occluder(lv_obj_t* viewer, lv_obj_t* occluder) {
    if (!viewer) {
        return;
    }
    helix::ui::gcode_viewer_set_bottom_occluder(viewer, occluder);
}

} // namespace helix::ui
