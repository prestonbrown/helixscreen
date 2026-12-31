// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#pragma once

#include "ui_widget_ref.h"

#include "core/subject.h"
#include "subject_managed_panel.h"
#include "touch_calibration_controller.h"
#include "touch_calibration_layout.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_session.h"
#include "wizard_step.h"

#include <lvgl.h>
#include <memory>

/**
 * @file ui_wizard_touch_calibration.h
 * @brief Wizard touch calibration step - touchscreen calibration for fbdev displays
 *
 * This is a thin wrapper around TouchCalibrationPanel that integrates it into
 * the wizard framework. The panel handles all calibration logic; this step
 * just manages UI integration, button visibility, and config persistence.
 *
 * ## Class-Based Architecture
 *
 * - Instance members, no static globals
 * - Global singleton getter for wizard framework compatibility
 * - Static trampolines for LVGL event callbacks
 *
 * ## Subject Bindings (3 total):
 *
 * - touch_cal_current_step (int) - 0-3 (0-2 = calibration points, 3 = verify)
 * - touch_cal_valid (int) - 0=not valid, 1=valid
 * - touch_cal_wizard_state (int) - TouchCalibrationPanel::State
 *
 * The instruction text goes to wizard_subtitle, not a subject of its own.
 *
 * Initialization Order (CRITICAL):
 *   1. Register XML components (wizard_touch_calibration.xml)
 *   2. init_subjects()
 *   3. register_callbacks()
 *   4. create(parent)
 */

/**
 * @class WizardTouchCalibrationStep
 * @brief Touch calibration step for the first-run wizard
 *
 * Wraps TouchCalibrationPanel for wizard integration. Only shown on fbdev
 * displays that need touchscreen calibration.
 *
 * It has no idle close, unlike an unasked TouchCalibrationOverlay: it is a page of
 * setup with no earlier screen to return to, and leaving it on a timer would skip
 * a step setup still needs.
 */
class WizardTouchCalibrationStep : public helix::wizard::Step,
                                   public helix::ui::ITouchCalibrationView {
  public:
    // helix::wizard::Step interface
    helix::wizard::StepId id() const override {
        return helix::wizard::StepId::TouchCalibration;
    }
    const char* component_name() const override {
        return "wizard_touch_calibration";
    }
    const char* log_name() const override {
        return "Touch Calibration";
    }
    bool should_skip([[maybe_unused]] const helix::wizard::StepContext& ctx) const override {
        return should_skip();
    }

    WizardTouchCalibrationStep();
    ~WizardTouchCalibrationStep();

    // Non-copyable, non-movable (singleton with helix::Subject members that
    // contain internal linked lists — moving corrupts observer pointers)
    WizardTouchCalibrationStep(const WizardTouchCalibrationStep&) = delete;
    WizardTouchCalibrationStep& operator=(const WizardTouchCalibrationStep&) = delete;
    WizardTouchCalibrationStep(WizardTouchCalibrationStep&&) = delete;
    WizardTouchCalibrationStep& operator=(WizardTouchCalibrationStep&&) = delete;

    /**
     * @brief Initialize reactive subjects
     *
     * Creates and registers 3 subjects with defaults.
     */
    void init_subjects() override;

    /**
     * @brief Register event callbacks with lv_xml system
     *
     * Registers callbacks:
     * - on_wizard_touch_cal_retry_clicked
     * - on_touch_cal_screen_touched
     * - on_touch_cal_screen_released
     * - on_touch_cal_test_area_touched
     */
    void register_callbacks() override;

    /**
     * @brief Create the touch calibration UI from XML
     *
     * @param parent Parent container (wizard_content)
     * @return Root object of the step, or nullptr on failure
     */
    lv_obj_t* create(lv_obj_t* parent) override;

    /**
     * @brief Cleanup resources
     *
     * Resets UI references. Does NOT call lv_obj_delete() - wizard
     * framework handles widget deletion.
     */
    void cleanup() override;

    /**
     * @brief Commit pending calibration to config
     *
     * Saves the calibration data to config file. Called by wizard
     * when user clicks 'Next' to confirm calibration.
     *
     * @return true if calibration was saved, false if no pending calibration
     */
    bool commit_calibration();

    /**
     * @brief Check if step should be skipped
     *
     * Returns true if:
     * - Already calibrated (touch_calibrated config flag is true)
     * - Not on framebuffer display (HELIX_DISPLAY_FBDEV not defined)
     *
     * @return true if step should be skipped
     */
    bool should_skip() const;

    /**
     * @brief Get step name for logging
     */
    const char* get_name() const {
        return "Touch Calibration";
    }

  private:
    friend class WizardTouchCalibrationTestAccess;

    lv_obj_t* screen_root_ = nullptr;
    helix::ui::WidgetRef crosshair_; // Reparented to screen for absolute positioning
    /// This step's capture surface, reparented to the screen. Held, not looked up
    /// by name: a closed Settings recalibration tree on the screen has one too.
    helix::ui::WidgetRef capture_overlay_;
    lv_obj_t* test_touch_area_ = nullptr; // Touch area for testing calibration
    /// Panel, session, sink resolution, capture, retry and commit. Shared with the
    /// Settings recalibration overlay so neither can drift from the other.
    helix::ui::TouchCalibrationController controller_;

    // Subjects for UI state (instruction text uses wizard_subtitle instead)
    /// Owns the names the subjects below are published under, and withdraws them when
    /// this step is destroyed.
    SubjectManager subjects_;
    helix::Subject current_step_{}; // 0, 1, 2, 3 (3 = verify)
    helix::Subject calibration_valid_{};
    /// The panel's TouchCalibrationPanel::State as an int; the capture surface,
    /// crosshair and test area bind it
    helix::Subject cal_state_{};

    bool subjects_initialized_ = false;
    bool calibration_failed_ = false; // True after failed attempt, cleared on first point capture

    // Next/Skip group lifted above the full-screen capture surface so it stays
    // clickable during calibration. Restore state owned here (shared helper in
    // touch_calibration_layout.h).
    helix::ui::RaisedControl raised_skip_;

    // helix::ui::ITouchCalibrationView - what the controller asks this step to draw
    void on_progress() override;
    void on_capture_feedback(helix::Point landed) override;
    lv_obj_t* exit_button() override {
        return raised_skip_.obj ? lv_obj_find_by_name(raised_skip_.obj, "btn_skip") : nullptr;
    }

    // Instance method handlers
    void handle_retry_clicked();
    void handle_screen_touched(lv_event_t* e);
    void handle_screen_released();
    void handle_test_area_touched(lv_event_t* e);

    // Ripple animation for touch feedback
    void create_ripple_at(int32_t x, int32_t y);

    // Panel callback
    void on_calibration_complete(const helix::TouchCalibration* cal);

    // Auto-accept handler fired when the panel enters VERIFY (issue #1029).
    // Wired via set_verify_entry_callback so it runs on every commit path
    // (release event / 600ms stall timer / legacy sample-on-press), not just
    // the press edge: clean capacitive panels (Goodix/Q2) commit POINT_3 on
    // release, so a press-edge check alone never fires and the wizard hangs
    // on "Computing calibration...".
    void on_verify_entered();

    // UI update helper
    void update_instruction_text();

    // Update crosshair position based on current calibration step
    void update_crosshair_position();

    // Update button visibility based on panel state
    void update_button_visibility();

    // Ensure Next/Skip group stays above the touch overlay
    void ensure_skip_on_top();
};

// Global Instance Access

/**
 * @brief Get the global WizardTouchCalibrationStep instance
 *
 * Creates the instance on first call. Used by wizard framework.
 *
 * @return Pointer to the singleton instance
 */
WizardTouchCalibrationStep* get_wizard_touch_calibration_step();

/**
 * @brief Force touch calibration step to show (for visual testing)
 *
 * When set to true, should_skip() returns false even on non-fbdev displays.
 * Use with --wizard-step 0 to test the touch calibration UI on SDL.
 *
 * @param force true to force-show the step, false for normal behavior
 */
void force_touch_calibration_step(bool force);
