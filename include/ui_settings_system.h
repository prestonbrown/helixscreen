// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_system.h
 * @brief System settings overlay - security, telemetry, logging, admin
 *
 * This overlay provides access to system administration settings:
 * - Security (PIN lock)
 * - Storage
 * - Performance
 * - Telemetry
 * - Log level
 * - Restart / Factory reset
 * - Restore Stock Screen (stock-firmware Snapmaker U1 only)
 *
 * The telemetry and log-level rows bind to their SystemSettingsManager subjects;
 * this overlay owns the row callbacks and the factory reset dialog.
 *
 * @pattern Overlay (lazy init)
 * @threading Main thread only
 */

#pragma once

#include "core/static_panel_registry.h"
#include "lvgl/lvgl.h"
#include "overlay_base.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "ui_maker_settings_section.h"
#endif

namespace helix::settings {

/**
 * @class SystemSettingsOverlay
 * @brief Overlay for system administration settings
 *
 * @code
 * helix::settings::get_system_settings_overlay().show(parent_screen);
 * @endcode
 */
class SystemSettingsOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "System";
    }
    const char* xml_component() const override {
        return "settings_system_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void register_callbacks() override;

#if !defined(HELIX_PLATFORM_ESP32)
    void init_subjects() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    /// A kept tree reopens as it was closed: read the maker's switches again.
    void on_activate() override;
#endif

    /// The Performance row's action: open the Performance overlay.
    void open_performance();

  private:
    void handle_restart_helix_clicked();
    void handle_factory_reset_clicked();
    void perform_factory_reset();

#if !defined(HELIX_PLATFORM_ESP32)
    /// What this machine's maker offers. The K-Touch runs on no printer, so it has none.
    MakerSettingsSection maker_settings_;
#endif
};

inline SystemSettingsOverlay& get_system_settings_overlay() {
    return lazy_global<SystemSettingsOverlay>("SystemSettingsOverlay");
}

} // namespace helix::settings
