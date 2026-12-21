// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_device_operations_overlay.h
 * @brief AMS Device Operations overlay with progressive disclosure
 *
 * This overlay shows Quick Actions at the top and a list of device
 * sections below. Tapping a section row pushes the detail overlay
 * (AmsDeviceSectionDetailOverlay) with that section's controls.
 *
 * @pattern Overlay (lazy init, singleton)
 * @threading Main thread only
 */

#pragma once

#include "ui_bypass_toggle_controller.h"
#include "ui_color_picker_modal.h"

#include "ams_types.h"
#include "ams_unit_type_menu.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "unit_colors.h"

#include <lvgl/lvgl.h>

#include <string>
#include <vector>

// Forward declarations
namespace helix {
class AmsBackend;
} // namespace helix

namespace helix::ui {

/// One read-only fact about the filament system, already translated.
struct DeviceDetailRow {
    std::string label;
    std::string value;
};

/// The facts a backend publishes beyond its controls: each unit's firmware and
/// serial, the toolchange purge volume, the Spoolman mode and a pending spool.
/// A row appears only when its value is published.
std::vector<DeviceDetailRow> ams_device_detail_rows(const AmsSystemInfo& info);

/// Cancel the filament system's running operation and toast the outcome. The
/// one abort every surface that offers one calls.
void abort_ams_operation();

/// Whether unit @p unit_index of @p info has colors to pick: the drawing it is shown with bakes
/// color regions. Only then do its Colors rows show and a long press on its drawing open them.
bool unit_colors_editable(const AmsSystemInfo& info, int unit_index);

/// A long press on unit @p unit_index's drawing: opens Multi-Filament System Management on that
/// unit with its Colors rows in view. False, opening nothing, for a unit with no colors to pick
/// or no filament system.
bool open_unit_colors(int unit_index);

/// Opens one Multi-Filament System Management section (@p section_id, as the
/// backend's get_device_sections() names it) straight to its controls, with
/// the row of action @p focus_action in view when it has one. False, opening
/// nothing, when the connected backend has no such section.
bool open_device_section(const std::string& section_id, const std::string& focus_action = {});

/**
 * @class AmsDeviceOperationsOverlay
 * @brief Progressive disclosure overlay for AMS device operations
 *
 * Quick Actions card at top (Home/Recover/Abort/Bypass/Status),
 * then a list of section rows (icon + label + chevron). Tapping
 * a row pushes AmsDeviceSectionDetailOverlay with that section's controls.
 */
class AmsDeviceOperationsOverlay : public OverlayBase {
  public:
    /**
     * @brief Destructor
     */
    ~AmsDeviceOperationsOverlay() override;

    //
    // OverlayBase Interface
    //

    /**
     * @brief Initialize subjects for reactive binding
     */
    void init_subjects() override;

    /**
     * @brief Register event callbacks with lv_xml system
     *
     * Registers callbacks for:
     * - Home, Recover, Abort buttons
     * - Bypass toggle
     * - Dynamic action buttons
     */
    void register_callbacks() override;

    /// Also subscribes to the AMS action so Abort follows what the backend can cancel.
    lv_obj_t* create(lv_obj_t* parent) override;

    /**
     * @brief Get human-readable overlay name
     * @return "Device Operations"
     */
    const char* get_name() const override {
        return "Multi-Filament System Management";
    }

    const char* xml_component() const override {
        return "ams_device_operations";
    }
    bool destroy_on_close() const override {
        return true;
    }

    //
    // Public API
    //

    /**
     * @brief Refresh the overlay from backend
     *
     * Re-queries backend and updates all subjects and dynamic actions.
     */
    void refresh();

    /// Show on the unit named @p identity (ams_unit_identity) with its Colors rows scrolled
    /// into view.
    bool show_unit_colors(lv_obj_t* parent_screen, const std::string& identity);

  protected:
    /// Re-queries the backend on every open. The Unit Type rows open on the unit
    /// show_unit_colors() names, else on the unit being viewed.
    void before_show() override {
        if (!open_on_unit_)
            unit_type_identity_.clear();
        refresh();
    }

    /// Abort a pending unload->enable bypass chain when this surface goes away,
    /// matching BypassWidget::detach() and AmsOperationSidebar::cleanup(): the
    /// controller's self-observer must not fire an enable nobody is waiting on.
    void on_ui_destroyed() override;
    /// Every close, kept tree or not: the same abort.
    void on_dismissed() override;

  private:
    void abandon_pending_bypass();
    //
    // Internal Methods
    //

    /// Update subjects from backend state
    void update_from_backend();
#if HELIX_HAS_PATH_SENSORS
    /// The Sensors row's "N sensors · M disabled".
    void refresh_path_sensors_summary();
#endif

    /// Set can_abort_subject_ from the current backend
    void update_abort_available();

    /// Set can_home_subject_ and can_recover_subject_ from the current backend
    void update_recovery_available();

    /// Fill the Unit Type rows for @p info's units (nullptr: no backend).
    void update_unit_type(const helix::AmsSystemInfo* info);
    void on_unit_type_unit_picked(int option);
    void on_unit_type_picked(int option);
    /// Fill the Unit Type and Colors rows again from the backend's current units.
    void refill_unit_rows();

    /// Fill the Colors rows for unit @p pos of @p info, the unit the Unit Type rows set:
    /// shown only when the drawing it is shown with bakes color regions.
    void update_unit_colors(const helix::AmsSystemInfo& info, int pos);
    void on_unit_colors_option_picked(int option);
    /// Open the color picker on @p region's swatch.
    void on_unit_color_clicked(helix::UnitColorRegion region);
    /// Save @p colors for the unit the rows set, and redraw every picture of it.
    void save_unit_colors(const helix::UnitColors& colors);

    /// Populate section list rows from backend sections
    void populate_section_list();

    /// Create a single section row (icon + label + chevron)
    void create_section_row(lv_obj_t* parent, const helix::printer::DeviceSection& section);

    //
    // State
    //

    /// Alias for overlay_root_ to match existing pattern
    helix::ui::WidgetRef& overlay_ = overlay_root_;

    lv_obj_t* section_list_container_ = nullptr;

    /// Owns every subject below, and must be declared ahead of them and of
    /// bypass_toggle_ so it is torn down last. That teardown withdraws each
    /// XML-scope name before freeing the storage the name resolves to:
    /// StaticPanelRegistry::destroy_all() frees this overlay mid-process, and a
    /// name left behind hands the next lv_xml_create() that binds it freed
    /// memory (prestonbrown/helixscreen#1536).
    SubjectManager subjects_;

    /// Subject for system info text (e.g. "System: AFC · v1.2.3")
    helix::Subject system_info_subject_{};

    /// Buffer for system info text
    char system_info_buf_[128] = {};

    /// Subject for bypass support (0=not supported, 1=supported).
    /// Folds in the force-bypass override, so this is what gates the controls.
    helix::Subject supports_bypass_subject_{};

    /// Gates the "Enable Bypass Controls" row:
    /// 1 when the override can change anything (bypass_override_offered()). It
    /// stays 1 once the user turns the override on, so they can turn it back off.
    helix::Subject bypass_override_offered_subject_{};

    /// Subject for hardware bypass sensor (0=virtual toggle, 1=hardware sensor)
    helix::Subject hw_bypass_sensor_subject_{};

    /// Subject for auto-heat support (0=not supported, 1=supported)
    helix::Subject supports_auto_heat_subject_{};

    /// Subject for backend presence (0=no backend, 1=has backend)
    helix::Subject has_backend_subject_{};

    /// 1 when the bypass lane is virtual (no physical bypass sensor); gates
    /// the always-show-bypass row.
    helix::Subject bypass_is_virtual_subject_{};

    /// Subject gating HelixScreen's keep-spool-info-on-eject row (0=hidden,
    /// 1=shown): AmsBackend::lane_record_is_only_identity(); no backend means
    /// hidden.
    helix::Subject record_only_identity_subject_{};
    helix::Subject tags_name_spools_subject_{};

    /// The firmware's own Keep Spool Info value on every lane
    /// (ISpoolRetention::printer_retains_spool_info()), shown by the switch when
    /// the firmware owns the setting.
    helix::Subject printer_retains_spool_info_subject_{};
    /// ISpoolRetention::firmware_owns_spool_retention(): which Keep Spool Info row shows.
    helix::Subject firmware_owns_spool_retention_subject_{};

    /// Subject gating the "Reset Endless Spool" row (0=hidden, 1=shown).
    /// Set from EndlessSpoolCapabilities::editable(), so the row lights up for
    /// any backend whose endless-spool mapping the UI may write — AFC (per-slot
    /// edges), single-unit Happy Hare (groups) and the mock — and stays hidden
    /// for read-only systems (CFS, AD5X IFS) and backends with no endless spool.
    helix::Subject can_reset_endless_spool_subject_{};
    helix::Subject can_edit_tool_map_subject_{};

    /// The Statistics row: shown while the backend keeps statistics, with the number of
    /// service counters past their limit as a pill. All 0 and empty without
    /// HELIX_HAS_AMS_STATISTICS.
    helix::Subject has_statistics_subject_{};
    helix::Subject counters_over_subject_{};
    helix::Subject counters_over_text_subject_{};
    char counters_over_text_buf_[48] = {};
    /// Sets the Statistics row's subjects from the backend's statistics.
    void update_statistics_row();

    /// Subject enabling Abort (0=disabled, 1=enabled): ams_cancel_reach() is
    /// not None, on refresh and on every AMS action, can-cancel or
    /// hidden-operation change.
    helix::Subject can_abort_subject_{};

    /// Subjects enabling Home and Recover (0=disabled, 1=enabled), from
    /// AmsBackend::reset_available() / recover_available() on refresh.
    helix::Subject can_home_subject_{};
    helix::Subject can_recover_subject_{};

    /// ams_device_detail_rows() as "Label: value" lines, "" when there are none.
    helix::Subject path_sensors_summary_subject_{}; ///< the Sensors row: "6 sensors · 1 disabled"
    char path_sensors_summary_buf_[96] = {};
    helix::Subject details_subject_{};
    char details_buf_[512] = {};
    helix::Subject has_details_subject_{}; ///< 1 when details_subject_ is non-empty

    /// The Unit Type rows: which unit they set (its options, its index, and 1 when there are
    /// several to pick from), that unit's drawing options and the saved pick, and 1 when any
    /// unit has a drawing to pick.
    helix::Subject unit_type_units_subject_{};
    char unit_type_units_buf_[512] = {};
    helix::Subject unit_type_unit_subject_{};
    helix::Subject unit_type_many_units_subject_{};
    helix::Subject unit_type_options_subject_{};
    char unit_type_options_buf_[1024] = {};
    helix::Subject unit_type_selected_subject_{};
    helix::Subject unit_type_available_subject_{};
    /// What the Unit Type rows show: each unit's identity in the Unit dropdown's order, the
    /// unit the rows set (empty until shown), and the menu its dropdown was built from. A tap
    /// resolves against these, so a unit arriving or moving while a dropdown is open cannot
    /// redirect it.
    std::vector<std::string> unit_type_units_;
    std::string unit_type_identity_;
    helix::ui::UnitTypeMenu unit_type_menu_;
    /// True while show_unit_colors() shows the overlay on the unit it set the rows to.
    bool open_on_unit_ = false;

    /// The Colors rows: 1 when the unit's drawing bakes color regions, the preset menu and
    /// its selected option (unit_color_option), and each region's swatch color.
    helix::Subject unit_colors_available_subject_{};
    helix::Subject unit_colors_options_subject_{};
    char unit_colors_options_buf_[512] = {};
    helix::Subject unit_colors_option_subject_{};
    helix::Subject unit_color_main_subject_{};
    helix::Subject unit_color_accent_subject_{};
    helix::Subject unit_color_panels_subject_{};
    /// Per region, in UnitColorRegion order: 1 when the unit's drawing paints it, so its swatch
    /// shows.
    helix::Subject unit_color_drawn_subjects_[3]{};
    /// The unit's picked colors and the colors its drawing bakes, as the rows were filled.
    helix::UnitColors unit_colors_picked_;
    helix::UnitColors unit_colors_baked_;
    /// Custom was chosen for the unit the rows set and no preset or Original since: the menu
    /// stays on Custom even while the colors still match a preset.
    bool unit_colors_custom_ = false;
    /// The unit unit_colors_custom_ belongs to.
    std::string unit_colors_identity_;
    ColorPickerModal unit_color_picker_;

    /// AMS action, can-cancel and hidden-operation observers that keep
    /// can_abort_subject_ current while the overlay exists.
    ObserverGuard action_observer_;
    ObserverGuard can_cancel_observer_;
    ObserverGuard hidden_operation_observer_;
    /// Keeps can_home_subject_ and can_recover_subject_ current: a backend
    /// whose reset command depends on live state (a latched unit fault) can
    /// change them on any status sync, with no action edge.
    ObserverGuard revision_observer_;
#if HELIX_HAS_PATH_SENSORS
    ObserverGuard path_sensors_observer_; ///< the Sensors row's summary
#endif

    /// Cached section metadata for row click dispatch
    std::vector<helix::printer::DeviceSection> cached_sections_;

    /// Shared bypass policy — print guard, hardware-sensor refusal and the
    /// unload-first chain. One instance per surface, as in AmsOperationSidebar
    /// and BypassWidget; the switch handler owns nothing beyond forwarding to it.
    BypassToggleController bypass_toggle_;
};

inline AmsDeviceOperationsOverlay& get_ams_device_operations_overlay() {
    return lazy_global<AmsDeviceOperationsOverlay>("AmsDeviceOperationsOverlay");
}

} // namespace helix::ui
