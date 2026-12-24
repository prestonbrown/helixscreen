// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_tune_step_menu.h"
#include "ui_widget_ref.h"

#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "tune_controller.h"
#include "z_offset_utils.h"

#include <optional>
#include <string>

// Forward declarations
namespace helix {
class IMoonrakerAPI;
class PrinterState;
} // namespace helix

/**
 * @file ui_print_tune_overlay.h
 * @brief Tune panel singleton for print speed, flow, and Z-offset adjustment
 *
 * Manages the tune overlay panel that allows adjusting:
 * - Print speed (M220 command)
 * - Flow rate (M221 command)
 * - Z-offset / baby stepping (SET_GCODE_OFFSET command)
 *
 * Accessed via get_print_tune_overlay() singleton. Can be shown from:
 * - PrintStatusPanel (Tune button during active print)
 * - ControlsPanel (Z-Offset row click for calibration)
 *
 * @pattern Lazy singleton with subject management
 * @threading Main thread only (LVGL)
 */
class PrintTuneOverlay : public OverlayBase {
  public:
    ~PrintTuneOverlay() override;

    /**
     * @brief Show the tune panel overlay
     *
     * Stores the dependencies, then OverlayBase::show() builds and pushes it.
     *
     * @param parent_screen The parent screen for the overlay
     * @param api IMoonrakerAPI for sending G-code commands
     * @param printer_state Reference to helix::PrinterState for kinematics/values
     */
    void show(lv_obj_t* parent_screen, helix::IMoonrakerAPI* api,
              helix::PrinterState& printer_state);

    /**
     * @brief Make the tune subjects, callbacks and live readouts work without the overlay
     *
     * A Tune section embedded in another view (Print Status's inline Tune)
     * binds the same subjects and callbacks; call this before that view's XML
     * is created. Idempotent: the overlay opening later reuses the same
     * subjects, and callbacks and observers are replaced, never stacked.
     *
     * @param parent_screen Where the pressure-advance tuner opens from the section
     */
    void prepare_inline(helix::IMoonrakerAPI* api, helix::PrinterState& printer_state,
                        lv_obj_t* parent_screen);

    /**
     * @brief An inline Tune section is showing
     *
     * Re-syncs the readouts and starts a tuning session (the Z-offset travel
     * guard measures from here). @p section's Z indicator, if it has one,
     * follows adjustments until the section is deleted or deactivate_inline()
     * is called. The live readouts follow the printer while the section or
     * the overlay shows.
     */
    void activate_inline(lv_obj_t* section);

    /// No inline Tune section is showing any more.
    void deactivate_inline();

    /**
     * @brief Handle reset button click - resets speed/flow to 100%
     */
    /// Put back every value the user changed during this print (helix::tune::ChangeLog).
    void handle_reset();
    void handle_reset_z();
    void handle_reset_pa();

    /// One tap of a Speed or Flow stepper: @p direction times the picked step.
    void handle_rate_step(helix::tune::StepValue value, int direction);

    /// The steppers whose size the step menu picks; the XML passes these as user_data.
    enum class Stepper : int { Speed = 0, Flow = 1, Z = 2 };

    /// Open the step-size menu of @p stepper under @p anchor.
    void handle_step_menu(Stepper stepper, lv_obj_t* anchor);
    void handle_step_pick(Stepper stepper, int pick);

    /// Open the Z offset screen, or the pressure advance screen, on its own.
    void show_z(lv_obj_t* parent_screen, helix::IMoonrakerAPI* api,
                helix::PrinterState& printer_state);
    void show_pa(lv_obj_t* parent_screen, helix::IMoonrakerAPI* api,
                 helix::PrinterState& printer_state);

    /// A Z or pressure advance screen shows (@p shown) or left: it binds these subjects.
    void set_detail_active(bool shown);

    /**
     * @brief Handle Z-offset button click (baby stepping)
     * @param delta Z-offset change in mm (negative = closer/more squish)
     */
    void handle_z_offset_changed(double delta);

    /**
     * @brief Handle step amount selection (radio-style buttons)
     * @param idx Step index (0=0.05, 1=0.025, 2=0.01, 3=0.005)
     */
    void handle_z_step_select(int idx);

    /// Pick which z-offset the direction buttons drive: 0 machine-wide, 1 the
    /// active tool's own.
    void handle_z_target_select(int target);

    /// Apply @p delta mm to the ACTIVE TOOL's own z-offset. Separate from
    /// handle_z_offset_changed(): a different store, a different command, and
    /// no session travel guard — that guard bounds baby-stepping away from the
    /// value a print started with, which is a machine-wide notion.
    void handle_tool_z_offset_changed(double delta);

    /**
     * @brief Handle Z-offset adjust in direction by selected step amount
     * @param direction -1 for closer (more squish), +1 for farther (less squish)
     */
    void handle_z_adjust(int direction);

    /**
     * @brief Adjust speed by a delta and send G-code
     * @param delta Speed change in percent (e.g. -10, -5, -1, +1, +5, +10)
     */
    void handle_speed_adjust(int delta);

    /**
     * @brief Adjust flow by a delta and send G-code
     * @param delta Flow change in percent (e.g. -10, -5, -1, +1, +5, +10)
     */
    void handle_flow_adjust(int delta);

    /// Nudge the active extruder's pressure advance by @p steps of the PA step.
    void handle_pa_adjust(int steps);
    /// The ⓘ beside the value: how to read the source line.
    void handle_pa_source_help();

    /// Open the pressure-advance tuner, when a tuning print is running.
    void handle_open_pa_tuner();

    /// Whether a pressure-advance tuning run is going, for the Tuner button.
    void set_pa_session_active(bool active);

    /// Re-render the PA readout from the printer's reported value.
    void update_pa_display();
    /// The source line under the value; empty while the K is unknown or a nonlinear model runs.
    [[nodiscard]] std::string pa_source_text() const;

    /**
     * @brief Update Z-offset display from helix::PrinterState
     * @param microns Z-offset in microns from helix::PrinterState
     */
    void update_z_offset_display(int microns);

    /// Refresh the tool button's label and the muted "other target" value from
    /// ToolState. Cheap, and driven by observers rather than polled.
    void update_tool_z_displays();

    /**
     * @brief Get the tune panel widget
     * @return Tune panel widget, or nullptr if not set up
     */
    lv_obj_t* get_panel() const {
        return overlay_root_;
    }

    //
    // OverlayBase Interface
    //

    /**
     * @brief Get overlay name for logging
     * @return "Print Tune"
     */
    const char* get_name() const override {
        return "Print Tune";
    }

    const char* xml_component() const override {
        return "print_tune_panel";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void init_subjects() override;
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;

    /**
     * @brief Called when overlay becomes visible
     *
     * Syncs sliders to current printer state values.
     */
    void on_activate() override;

    /**
     * @brief Called when overlay is being hidden
     */
    void on_deactivating(DeactivateReason reason) override;

  protected:
    /// The overlay's tree is gone: its observers go unless an inline section
    /// still shows the readouts.
    void on_ui_destroyed() override;

  private:
    void setup_panel();
    void install_observers();
    void release_observers();
    /// Install or remove the observers by whether the overlay or an inline
    /// section shows.
    void update_observers();
    /// Renders the speed/flow headlines and their live readouts, led by
    /// whichever units the speed/flow preference picks.
    void update_display();
    void sync_to_state();
    void begin_session();
    void note_rate_reference();
    [[nodiscard]] int step_percent_now(helix::tune::StepValue value) const;
    [[nodiscard]] std::string step_label(helix::tune::StepValue value, int pick,
                                         bool with_unit) const;
    [[nodiscard]] bool steps_are_physical(helix::tune::StepValue value) const;
    void publish_steps();
    void publish_changes();
    /// Take over the speed and flow the printer reports, from whoever set them.
    void follow_reported_rates();

    //
    // Dependencies
    //

    helix::IMoonrakerAPI* api_ = nullptr;

    helix::PrinterState* printer_state_ = nullptr;

    /// The inline Tune section while it shows; cleared when deleted.
    helix::ui::WidgetRef inline_root_;
    /// The overlay is on screen (on_activate() .. on_deactivating()).
    bool overlay_active_ = false;
    bool detail_active_ = false;

    //
    // Subject Management
    //

    SubjectManager subjects_;

    // Subjects for reactive UI
    helix::Subject tune_speed_subject_{};
    helix::Subject tune_flow_subject_{};
    helix::Subject tune_z_offset_subject_{};
    helix::Subject tune_z_offset_microns_subject_{}; ///< What the z_offset_indicator draws
    /// Which z-step amount is selected, as an index. ONE int, not four
    /// booleans: the buttons are mutually exclusive by construction, so four
    /// parallel flags were four chances for the UI to disagree with itself,
    /// and every selection wrote all four. The XML compares against it with
    /// bind_style_if (CLAUDE.md rule 7).
    helix::Subject z_step_selected_subject_{};
    /// The selected step in microns: what zooms the Z adjuster's tape.
    helix::Subject z_step_microns_subject_{};

    /// Which z-offset the direction buttons drive: 0 machine-wide, 1 the active
    /// tool's own. Only meaningful on a tool changer — see helix::tool_offsets.
    helix::Subject z_tune_target_subject_{};
    /// The target the user is NOT on, formatted for the muted context label.
    helix::Subject tune_z_other_subject_{};
    helix::Subject tune_z_offset_saved_subject_{};
    helix::Subject tune_z_offset_saved_visible_subject_{};
    /// Label for the tool button ("T1"). Not tool_badge_text: that one is
    /// deliberately index-only, sized for a disc overlaid on the nozzle glyph.
    helix::Subject tune_z_tool_label_subject_{};

    /// The active extruder's reported K ("0.0420"), and whether a tuning
    /// print is running that the tuner could be reopened for.
    helix::Subject tune_pa_subject_{};
    char tune_pa_buf_[16] = "--";
    helix::Subject tune_pa_source_subject_{};
    char tune_pa_source_buf_[64] = "";
    helix::Subject tune_pa_source_known_subject_{}; ///< 1 while the source line has text
    helix::Subject tune_pa_session_subject_{};

    // Actual speed/flow display subjects
    // 1 while the value differs from what the print used before the user's change
    helix::Subject tune_speed_changed_subject_{};
    helix::Subject tune_flow_changed_subject_{};
    helix::Subject tune_z_changed_subject_{};
    helix::Subject tune_pa_changed_subject_{};
    helix::Subject tune_any_changed_subject_{};

    helix::Subject tune_speed_step_subject_{};
    helix::Subject tune_flow_step_subject_{};
    helix::Subject tune_z_step_subject_{};
    char tune_speed_step_buf_[16] = "";
    char tune_flow_step_buf_[16] = "";
    char tune_z_step_buf_[16] = "";
    helix::ui::TuneStepMenu step_menu_;
    helix::Subject step_choice_subjects_[4]{};
    char step_choice_bufs_[4][24] = {};
    helix::Subject step_choice_count_subject_{};
    helix::Subject step_choice_selected_subject_{};

    helix::Subject tune_actual_speed_subject_{};
    helix::Subject tune_actual_flow_subject_{};

    // Subject storage buffers
    char tune_speed_buf_[32] = "100%";
    char tune_flow_buf_[32] = "100%";
    char tune_z_offset_buf_[16] = "0.000mm";
    char tune_actual_speed_buf_[32] = "";
    char tune_actual_flow_buf_[32] = "";
    // Carries a translated position label and its offset value together
    // ("Печатающая головка 16 -0.150mm"), so it needs more room than the
    // label-only buffer below.
    char tune_z_other_buf_[96] = "";
    char tune_z_offset_saved_buf_[96] = "";
    // Holds a translated position label ("Tool 1", "Печатающая головка 16") —
    // sized like current_slot_text_buf_/layer_text_buf_ elsewhere, since a
    // translated noun plus a two-digit number can run well past ASCII length.
    char tune_z_tool_label_buf_[64] = "Tool 1";

    //
    // State
    //

    // Z-offset step table and travel guard live in helix::zoffset
    // (z_offset_utils.h): kZStepAmountsMm/kZStepDefaultIndex and
    // kZOffsetMaxSessionTravelMm.

    double current_z_offset_ = 0.0;
    /// Offset the overlay opened on; session travel is measured from here.
    double session_base_z_offset_ = 0.0;
    int selected_z_step_idx_ = helix::zoffset::kZStepDefaultIndex;
    int speed_percent_ = 100;
    int flow_percent_ = 100;
    /// How long a tap's value stands against reports that do not carry it yet.
    static constexpr uint32_t kRateEchoMs = 5000;
    std::optional<uint32_t> rate_sent_ms_; ///< the last speed or flow sent and not yet reported
    /// The print's recent speed (mm/s) and flow (mm3/s) at 100%, which a physical step is a share
    /// of. Held while a Tune screen is open, so a plus and a minus cancel out.
    std::optional<double> speed_at_100_;
    std::optional<double> flow_at_100_;

    //
    // Observers
    //

    ObserverGuard speed_observer_;
    ObserverGuard flow_observer_;
    ObserverGuard tools_version_observer_;
    ObserverGuard active_tool_observer_;
    ObserverGuard live_velocity_observer_;
    ObserverGuard max_velocity_observer_;
    ObserverGuard extruder_vel_observer_;
    ObserverGuard units_observer_;
    ObserverGuard pa_observer_;
    ObserverGuard pending_z_observer_;
    ObserverGuard per_head_z_observer_;
};

/// Lazy singleton; shared by the XML event callbacks and the panels that open it.
inline PrintTuneOverlay& get_print_tune_overlay() {
    return helix::lazy_global<PrintTuneOverlay>("PrintTuneOverlay");
}
