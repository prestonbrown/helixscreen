// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_fans.h
 * @brief Fan Settings overlay - view and rename discovered fans
 *
 * This overlay displays all discovered fans grouped into two sections:
 * - Controllable fans (part cooling, fan_generic, output_pin)
 * - Auto fans (heater_fan, controller_fan, temperature_fan)
 *
 * Each fan row shows the display name, Moonraker object name, type pill,
 * and current speed. Tapping a fan name opens a rename dialog that persists
 * the custom name via Config.
 *
 * @pattern Overlay (lazy init, dynamic row creation)
 * @threading Main thread only
 *
 * @see PrinterFanState for fan discovery and state
 * @see Config for name persistence
 */

#pragma once

#include "ui_widget_ref.h"

#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <lvgl.h>
#include <string>
#include <vector>

namespace helix::settings {

/// What a fan rename runs, on the screen and from a browser: stores @p name for
/// @p object_name ("" returns it to its role or generated name) and shows it on the Fans
/// page if it is open.
void apply_fan_name(const std::string& object_name, const std::string& name);

/**
 * @class FanSettingsOverlay
 * @brief Overlay for viewing and renaming discovered fans
 *
 * ## Dynamic Row Creation:
 *
 * Fan rows are created dynamically at runtime using lv_xml_create().
 * This requires using lv_obj_add_event_cb() for the rename click
 * callbacks, which is an acceptable exception to the declarative UI rule.
 */
class FanSettingsOverlay : public OverlayBase {
  public:
    void register_callbacks() override;

    /// The rename modal's Rename and Cancel callbacks. Registered at startup as
    /// well as with the overlay: a hold on the Fans control screen opens the same
    /// modal before Settings > Fans may ever have been created.
    static void register_rename_callbacks();

    /// Section count badges' subjects, and fan_settings_fan_count, which shows the
    /// empty state at 0
    void init_subjects() override;

    /// Default create() plus the lookups for the dynamic row containers
    lv_obj_t* create(lv_obj_t* parent) override;

    const char* get_name() const override {
        return "Fans";
    }
    const char* xml_component() const override {
        return "fan_settings_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    /// Called when overlay becomes visible — repopulates fan lists
    void on_activate() override;

    void on_deactivating(DeactivateReason reason) override;

    /// Handle fan rename via keyboard modal (callable from any overlay)
    void handle_fan_rename(const std::string& object_name, const std::string& current_name);

    /// Confirm the rename (called from static callback)
    void confirm_rename();

    /// Cancel/hide the rename modal
    void cancel_rename();

    /// Shows the fans' names again, when the page is built.
    void refresh() {
        if (overlay_root_) {
            populate_fans();
        }
    }

  private:
    /// Populate all fan sections from PrinterFanState
    void populate_fans();

    /// Populate a specific fan list container
    void populate_fan_list(lv_obj_t* list, bool controllable);

    /// A fan row's tap: renames its fan. The row's index into row_objects_ is
    /// event user_data.
    static void on_row_clicked(lv_event_t* e);

    /// Klipper object name of each fan row, in both lists, by the row's `index`
    std::vector<std::string> row_objects_;

    lv_obj_t* controllable_list_ = nullptr;
    lv_obj_t* auto_list_ = nullptr;

    void on_ui_destroyed() override {
        controllable_list_ = nullptr;
        auto_list_ = nullptr;
    }

    // Rename modal state
    helix::ui::WidgetRef rename_modal_;
    std::string pending_rename_object_;
    SubjectManager subjects_; // declared ahead: tears down after the subject it owns
    char rename_old_name_buf_[64] = {};
    helix::Subject fan_rename_old_name_{}; ///< Subject for bind_text in modal
    helix::Subject controllable_count_{};  ///< Fans in the controllable section's badge
    helix::Subject auto_count_{};          ///< Fans in the auto section's badge
    helix::Subject fan_count_{};           ///< Discovered fans, both sections
    bool rename_subject_initialized_ = false;
};

inline FanSettingsOverlay& get_fan_settings_overlay() {
    return lazy_global<FanSettingsOverlay>("FanSettingsOverlay");
}

} // namespace helix::settings
