// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_heater_icon_binder.h"
#include "ui_panel_base.h"
#include "ui_print_tune_overlay.h"
#include "ui_side_band.h"
#include "ui_temperature_utils.h"
#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "config.h"
#include "core/observer_guard.h"
#include "core/operation_timeout_guard.h"
#include "core/subject.h"
#include "i_moonraker_api.h"
#include "quick_action_buttons.h"
#include "standard_macros.h"
#include "subject_managed_panel.h"
#include "ui/position_observer_bundle.h"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace helix {
class TemperatureController;
namespace ui {
struct ControlsPanelTestAccess; // test-only friend (tests/test_helpers/)
} // namespace ui
} // namespace helix

/**
 * @file ui_panel_controls.h
 * @brief Controls Panel V2 - Dashboard with 5 smart cards
 *
 * A card-based dashboard providing quick access to printer controls with
 * live data display. Uses proper reactive XML event_cb bindings.
 *
 * ## V2 Layout (3+1 Grid):
 * - Row 1: Quick Actions | Temperatures | Cooling
 * - Row 2: Calibration & Tools (centered)
 *
 * ## Key Features:
 * - Combined nozzle + bed temperature card with dual progress bars
 * - Quick Actions: Home buttons (All/XY/Z) + configurable macro slots
 * - Cooling: Part fan hero slider + secondary fans list
 * - Calibration: Bed mesh, Z-offset, screws, motor disable
 *
 * ## Event Binding Pattern:
 * - Button event handlers: XML `event_cb` + `lv_xml_register_event_cb()`
 * - Card background clicks: Manual `lv_obj_add_event_cb()` with user_data
 * - Observer callbacks: RAII ObserverGuard for automatic cleanup
 *
 * @see PanelBase for base class documentation
 * @see ui_nav for overlay navigation
 */
class ControlsPanel : public PanelBase {
  public:
    /**
     * @brief Construct ControlsPanel with injected dependencies
     *
     * @param printer_state Reference to helix::PrinterState
     * @param api Pointer to IMoonrakerAPI (may be nullptr)
     */
    ControlsPanel(helix::PrinterState& printer_state, helix::IMoonrakerAPI* api);

    ~ControlsPanel() override;

    //
    // === PanelBase Implementation ===
    //

    /**
     * @brief Initialize subjects and register XML event callbacks
     *
     * Registers all V2 dashboard subjects for reactive data binding
     * and registers XML event_cb handlers for buttons.
     */
    void init_subjects() override;

    /**
     * @brief Deinitialize subjects for clean shutdown
     *
     * Calls reset() on all local helix::Subject members.
     * Must be called before lv_deinit() to prevent dangling observers.
     */
    void deinit_subjects();

    /**
     * @brief Setup the controls panel: cache its dynamic lists and start observing live data
     *
     * Every click handler is wired in the XML (callbacks registered by init_subjects()).
     *
     * @param panel Root panel object from lv_xml_create()
     * @param parent_screen Parent screen (needed for overlay panel creation)
     */
    void setup(lv_obj_t* panel, lv_obj_t* parent_screen) override;

    const char* get_name() const override {
        return "Controls Panel";
    }
    const char* get_xml_component_name() const override {
        return "controls_panel";
    }

    /**
     * @brief Called when panel becomes visible
     *
     * Refreshes the secondary fans list to handle cases where fan discovery
     * completed after initial setup or when switching between connections.
     */
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    /// The panel itself sends nothing on deactivation; the hosted guest decides.
    [[nodiscard]] bool rebuild_safe() const override {
        return side_band_.rebuild_safe();
    }

    /// On ultrawide the Motion panel fills the side band beside the content.
    [[nodiscard]] bool uses_full_content_width() const override {
        return side_band_.uses_full_width();
    }

    /// The ultrawide side band hosting the Motion panel.
    helix::ui::SideBand& side_band() {
        return side_band_;
    }

  private:
    helix::ui::SideBand side_band_{helix::ui::SideBandContent::Motion,
                                   helix::ui::make_motion_side_band_guest(), "controls_side_band",
                                   "motion_in_side_band"};

    // Test-only access to private secondary-fan lifetime/observer internals.
    friend struct helix::ui::ControlsPanelTestAccess;

    //
    // === Panel Active State (observer suspension) ===
    //

    bool active_ = false; ///< True when panel is visible; observer callbacks skip work when false

    /// Force-refresh all display values (called on activate to catch up on missed changes)
    void refresh_all_displays();

    //
    // === Subject Manager (RAII cleanup) ===
    //

    SubjectManager subjects_; ///< RAII subject manager - auto-deinits all subjects

    //
    // === V2 Dashboard Subjects (for XML bind_text/bind_value) ===
    //

    // Heating icon animators (nozzle/bed/chamber), bound from the panel's own
    // container so lv_obj_find_by_name() cannot pick up another panel's
    // same-named icon. Each binder owns its own temperature observers.
    helix::ui::HeaterIconBinder nozzle_icon_binder_;
    helix::ui::HeaterIconBinder bed_icon_binder_;
    helix::ui::HeaterIconBinder chamber_icon_binder_;

    // "N more sensors" link: caption plus the count that hides it at zero
    helix::Subject more_sensors_subject_{};
    char more_sensors_buf_[48] = {};
    helix::Subject more_sensors_count_{};
    void update_more_sensors();

    // Calibration & Tools grid: cells sized for the tiles visible after layout,
    // fitted to the grid's own box (fit_tile_grid); labels only where they fit
    helix::Subject calib_grid_labels_{};

    /// 1 once the user has assigned a nozzle offset calibration macro; shows its tile.
    helix::Subject nozzle_offset_cal_set_{};
    ObserverGuard macros_version_observer_;
    void sync_nozzle_offset_cal_set();
    static void update_calib_grid(lv_obj_t* grid);

    // Fan speed display
    helix::Subject fan_speed_subject_{};
    char fan_speed_buf_[16] = {};
    helix::Subject fan_pct_subject_{};
    uint32_t last_fan_slider_input_ = 0; // Tick of last slider interaction (suppression window)

    //
    // === Observer Guards (RAII cleanup) ===
    //

    ObserverGuard fan_observer_;
    ObserverGuard fans_version_observer_;      // Multi-fan list changes
    ObserverGuard temp_sensor_count_observer_; // Temp sensor list changes
    ObserverGuard language_observer_;          // Re-formats lv_tr() text on a switch

    bool fans_rebuild_pending_ = false; ///< Coalesces rapid fans_version observer notifications

    //
    // === Lazily-Created Child Panels ===
    //

    //
    // === Modal Dialog State ===
    //

    helix::ui::WidgetRef motors_confirmation_dialog_;
    helix::ui::WidgetRef service_mode_dialog_;
    OperationTimeoutGuard operation_guard_;

    //
    // === Dynamic UI Containers ===
    //

    lv_obj_t* secondary_fans_list_ = nullptr; // Container for dynamic fan rows

    /// @brief Info for a secondary fan row for reactive speed updates
    struct SecondaryFanRow {
        std::string object_name;
        helix::ui::WeakWidget speed_label;
    };
    std::vector<SecondaryFanRow> secondary_fan_rows_;    ///< Tracked for reactive updates
    std::vector<ObserverGuard> secondary_fan_observers_; ///< Per-fan speed observers
    /// Lifetime tokens for the dynamic per-fan speed subjects observed above. Per-fan
    /// subjects are destroyed/recreated on fan rediscovery; what makes the guards safe is
    /// that each token is handed to observe<int>(), not where the token is stored.
    /// These are copies of shared_ptrs PrinterFanState owns — it signals subject death by
    /// writing *token = false — so declaring them after the observers (destroyed first) is
    /// equivalent to declaring them before. Kept index-aligned with
    /// secondary_fan_observers_. See docs/devel/THREADING.md § 5.
    std::vector<SubjectLifetime> secondary_fan_lifetimes_;
    uint32_t fan_populate_gen_ = 0; ///< Incremented on each populate; stale callbacks skip

    //
    // === Z-Offset Banner (reactive binding - no widget caching needed) ===
    //

    helix::Subject z_offset_delta_display_subject_{}; // Formatted delta string (e.g., "+0.05mm")
    char z_offset_delta_display_buf_[32] = {};
    ObserverGuard pending_z_offset_observer_; // Observer to update display when delta changes

    //
    // === Homing Status Subjects (for bind_style visual feedback) ===
    //

    helix::Subject x_homed_{};          // 1 if X is homed (for position indicator)
    helix::Subject y_homed_{};          // 1 if Y is homed (for position indicator)
    helix::Subject xy_homed_{};         // 1 if X and Y are homed
    helix::Subject z_homed_{};          // 1 if Z is homed
    helix::Subject all_homed_{};        // 1 if all axes are homed
    ObserverGuard homed_axes_observer_; // Observer for PrinterState::homed_axes_

    //
    // === Position Display Subjects (for Position card) ===
    //

    helix::Subject controls_pos_x_subject_{};
    helix::Subject controls_pos_y_subject_{};
    helix::Subject controls_pos_z_subject_{};
    char controls_pos_x_buf_[32] = {};
    char controls_pos_y_buf_[32] = {};
    char controls_pos_z_buf_[32] = {};
    helix::ui::PositionObserverBundle<ControlsPanel> pos_observers_;

    //
    // === Z-Offset Live Tuning ===
    //

    char controls_z_offset_buf_[16] = {};
    helix::Subject controls_z_offset_subject_{};
    ObserverGuard gcode_z_offset_observer_;
    // ZMOD zeroes the live offset outside a print, so the row has to re-pick its
    // source when either the persisted value or the print state changes.
    ObserverGuard persisted_z_offset_observer_;
    ObserverGuard persisted_z_offset_valid_observer_;
    ObserverGuard z_offset_print_active_observer_;

    //
    // === Speed/Flow Override Subjects ===
    //

    helix::Subject speed_override_subject_{};
    char speed_override_buf_[16] = {};
    ObserverGuard speed_factor_observer_;

    helix::QuickActionButtons quick_actions_; ///< The four Quick Actions slots

  public:
    // === Leveling Commands (shared with MotionPanel) ===
    void handle_qgl();
    /// handle_qgl() once the bed is known clear.
    void run_qgl();
    void handle_z_tilt();
    /// handle_z_tilt() once the bed is known clear.
    void run_z_tilt();

  private:
    //
    // === Private Helpers ===
    //

    void register_observers();

    // Display update helpers
    void update_fan_display();
    void populate_secondary_fans(); // Build fan list from helix::PrinterState
    void update_z_offset_delta_display(int delta_microns); // Format delta for banner

    void handle_save_z_offset();

    //
    // === V2 Card Click Handlers (navigation to full panels) ===
    //

    void handle_quick_actions_clicked();
    void handle_cooling_clicked();
    void handle_secondary_fans_clicked();
    void handle_secondary_temps_clicked();
    //
    // === Quick Action Button Handlers ===
    //

    /**
     * @brief The words one quick action shows the user, start to finish.
     *
     * Every field is already translated — the call site runs lv_tr(), which
     * keeps the literals where the translation sweep can see them. Holding the
     * whole lifecycle in one struct is what stops the next quick action from
     * shipping with a start toast and no completion toast.
     */
    struct QuickActionText {
        std::string started;         ///< As the command is dispatched
        std::string completed;       ///< Once the printer acknowledges it
        std::string guard_timed_out; ///< The timeout guard gave up waiting
        std::string rpc_timed_out;   ///< The rpc timed out; the printer may still be working
        std::string failed_fmt;      ///< Failure, with one {} for the error detail
    };

    /// Hands the shared success/error callbacks to whichever API entry point
    /// runs this quick action's command.
    using QuickActionDispatch = std::function<void(helix::IMoonrakerAPI::SuccessCallback,
                                                   helix::IMoonrakerAPI::ErrorCallback)>;

    /**
     * @brief Run one guarded quick action end to end.
     *
     * Homing, QGL and Z-Tilt differ only in the command they send and the words
     * around it. Sharing the body is what keeps the parts the user sees from
     * drifting apart between them: the busy check, the toast on every outcome,
     * and the answer when there is no printer to talk to.
     *
     * @param timeout_ms How long the guard waits before declaring the op hung.
     *                   Pass the same constant the API applies to the rpc.
     * @param text       What the user is told at each outcome.
     * @param dispatch   Called once, only after the guard is armed and only with
     *                   a live api_.
     */
    void run_quick_action(uint32_t timeout_ms, const QuickActionText& text,
                          const QuickActionDispatch& dispatch);

    /// The QuickActionText the five homing buttons share, with @p started as the
    /// one line that names an axis.
    static QuickActionText homing_text(const char* started);

    /// Home @p axes ("" for all) as a quick action. The axis spelling is the
    /// same one MoonrakerMotionAPI::home_axes() validates.
    void home_axes_action(const char* axes, const char* started_toast);

    void handle_home_all();
    void handle_home_x();
    void handle_home_y();
    void handle_home_xy();
    void handle_home_z();

    //
    // === Speed/Flow Override Handlers ===
    //

    void update_speed_display();

    //
    // === Z-Offset Control Handlers ===
    //

    void handle_zoffset_tune(); ///< Open Print Tune overlay for live Z-offset tuning
    /// Reformat the Z-offset row from whichever reading is currently truthful.
    /// Takes no value: the choice between Klipper's live offset and the
    /// firmware-persisted one depends on three subjects, so every caller would
    /// otherwise have to repeat the selection. See
    /// helix::zoffset::displayed_z_offset_microns().
    void update_controls_z_offset_display();

    //
    // === Fan Slider Handler ===
    //

    void handle_fan_slider_changed(int value);

    //
    // === Calibration & Motors Handlers ===
    //

    void handle_motors_clicked();
    void handle_calibration_bed_mesh();
    void handle_calibration_zoffset();
    void handle_calibration_pa();
    void handle_calibration_screws();
    void handle_calibration_tool_offsets();
    void handle_calibration_motors();
    void handle_service_mode();
    void handle_calibration_nozzle_offset();
    void run_nozzle_offset_cal();

    /// XML on_controls_macro: the macro slot index rides in user_data.
    static void on_macro(lv_event_t* e);

    void subscribe_to_secondary_fan_speeds();
    void update_secondary_fan_speed(const std::string& object_name, int speed_pct);
};

// Global instance accessor (needed by main.cpp and XML event_cb trampolines)
ControlsPanel& get_global_controls_panel();
