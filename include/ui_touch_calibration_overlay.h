// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_touch_calibration_overlay.h
 * @brief Touch calibration overlay for 3-point calibration workflow
 *
 * Provides a fullscreen overlay for touch calibration with:
 * - Visual crosshair targets for touch point capture
 * - State-driven UI progression (points -> verify -> complete)
 * - Completion callback with success status
 * - Sample progress feedback (touch N of 7)
 *
 * ## States:
 *   POINT_1 -> POINT_2 -> POINT_3 -> VERIFY -> COMPLETE
 *
 * ## Completion Callback:
 * - true  = Accepted and saved
 * - false = Cancelled (back button)
 *
 * ## Initialization Order:
 *   1. Register XML components (touch_calibration_overlay.xml)
 *   2. init_subjects()
 *   3. register_callbacks()
 *   4. create(parent_screen)
 *   5. show() when ready to display
 */

#pragma once

#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "touch_calibration.h"
#include "touch_calibration_controller.h"
#include "touch_calibration_layout.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_session.h"

#include <functional>
#include <memory>

namespace helix::ui {

/**
 * @class TouchCalibrationOverlay
 * @brief Fullscreen overlay for 3-point touch calibration
 *
 * Manages the touch calibration UI workflow, displaying crosshair targets
 * and capturing touch points for calibration matrix computation. Integrates
 * with TouchCalibrationPanel for state machine logic.
 *
 * Inherits from OverlayBase for lifecycle management (on_activate/on_deactivating).
 */
class TouchCalibrationOverlay : public OverlayBase, public helix::ui::ITouchCalibrationView {
  public:
    /**
     * @brief Completion callback type
     *
     * @param success true if calibration was accepted and saved
     *
     * Callback interpretations:
     * - true  = Calibration accepted and saved
     * - false = Calibration cancelled (back button)
     */
    using CompletionCallback = std::function<void(bool success)>;

    TouchCalibrationOverlay();
    ~TouchCalibrationOverlay() override;

    TouchCalibrationOverlay(const TouchCalibrationOverlay&) = delete;
    TouchCalibrationOverlay& operator=(const TouchCalibrationOverlay&) = delete;

    //
    // OverlayBase Interface
    //

    /**
     * @brief Initialize reactive subjects for XML binding
     *
     * Creates and registers subjects:
     * - touch_cal_state (int): Current state 0-5
     * - touch_cal_instruction (string): Instruction text
     *
     * MUST be called BEFORE create() to ensure bindings work.
     */
    void init_subjects() override;

    /**
     * @brief Register event callbacks with lv_xml system
     *
     * Registers callbacks:
     * - on_touch_cal_accept_clicked
     * - on_touch_cal_retry_clicked
     * - on_touch_cal_overlay_touched
     * - on_touch_cal_back_clicked
     */
    void register_callbacks() override;

    /**
     * @brief Create overlay UI from XML
     *
     * @param parent Parent widget to attach overlay to (usually screen)
     * @return Root object of overlay, or nullptr on failure
     */
    lv_obj_t* create(lv_obj_t* parent) override;

    /**
     * @brief Get human-readable overlay name
     * @return "Touch Calibration"
     */
    const char* get_name() const override {
        return "Touch Calibration";
    }

    /**
     * @brief Called when overlay becomes visible
     *
     * Initializes crosshair position and prepares for calibration.
     */
    void on_activate() override;

    /**
     * @brief Called when overlay is being hidden
     *
     * Cancels any in-progress calibration.
     */
    void on_deactivating(DeactivateReason reason) override;
    /// Lets the E-Stop know the calibration no longer covers the navbar.
    void on_view_hidden() override;
    void on_fault_raised() override;
    void on_dialog_opened() override;

    /**
     * @brief Clean up resources for async-safe destruction
     */
    void cleanup() override;

    //
    // Public API
    //

    /// Freed on close, or kept for a fast reopen (OverlayRetention). The capture surface, crosshair
    /// and Cancel chip are put back under the root before it goes.
    bool destroy_on_close() const override {
        return true;
    }

    /**
     * @brief Show overlay and begin calibration workflow
     *
     * @param parent_screen Screen to build on
     * @param callback Invoked once on completion/cancel/skip
     * @param close_when_idle For a session nobody may have asked for: close it,
     *        keeping the old calibration, once kIdleCloseMs pass with no point
     *        captured, or at once if a dialog is already up as it opens
     */
    using OverlayBase::show;
    bool show(lv_obj_t* parent_screen, CompletionCallback callback, bool close_when_idle = false);

    /**
     * @brief Hide overlay and return to previous screen
     *
     * Pops overlay from navigation stack via NavigationManager::go_back().
     */
    void hide();

    //
    // Event Handlers (called from the XML callback table)
    //

    // helix::ui::ITouchCalibrationView - what the controller asks this view to draw
    void on_progress() override;
    void on_capture_feedback(helix::Point landed) override;
    void on_verify_feedback(helix::Point p) override;
    lv_obj_t* exit_button() override {
        return raised_cancel_.obj;
    }

    /** @brief Handle accept button click - saves calibration */
    void handle_accept_clicked();

    /** @brief Handle retry button click - restarts calibration */
    void handle_retry_clicked();

    /**
     * @brief Handle screen touch event - captures calibration point
     * @param e LVGL event with touch coordinates
     */
    void handle_screen_touched(lv_event_t* e);

    /**
     * @brief Handle screen release event - clears the press-debounce gate
     *
     * Forwards LV_EVENT_RELEASED to the panel so one physical contact records
     * at most one sample when HELIX_TOUCH_CAL_DEBOUNCE=1 (issue #943).
     */
    void handle_screen_released();

    /** @brief Handle back button click - cancels calibration */
    void handle_back_clicked();

    /**
     * @brief Handle the in-capture Cancel chip - same abort path as Back
     *
     * During active point capture the full-screen capture surface covers the
     * header Back button, so a corner Cancel chip provides the abort affordance.
     */
    void handle_cancel_clicked();

    /**
     * @brief Handle one LV_EVENT_LONG_PRESSED_REPEAT tick of a press-and-hold
     *
     * Aborts the session once kHoldAbortRepeats consecutive repeats have
     * arrived. Counting repeats rather than acting on the first one keeps a
     * deliberate hold distinct from the taps calibration is made of; the counter
     * resets on every fresh press and release.
     *
     * This is the escape that does not depend on where a touch lands. Under a
     * mapping that compresses every tap toward one corner, no fixed rectangle
     * works: the reachable region and the rays that mis-mapped crosshair taps
     * travel both start at that same corner.
     */
    void handle_hold_abort();

    //
    // Accessors
    //

    /**
     * @brief Check if overlay widget exists
     * @return true if overlay has been created
     */
    bool is_created() const {
        return overlay_root_ != nullptr;
    }

    /**
     * @brief Get the underlying calibration panel
     * @return Pointer to TouchCalibrationPanel, or nullptr if not created
     */
    helix::TouchCalibrationPanel* get_panel() {
        return controller_.panel();
    }

    /**
     * @brief Route this overlay's calibration handoffs to an injected sink.
     *
     * DisplayManager is the production sink (it implements ICalibrationSink), but
     * it has no backend in a unit test, which makes every apply/revert/restore a
     * silent no-op. Injecting a fake sink lets a test assert WHICH matrix each
     * phase installs. Pass nullptr to go back to DisplayManager.
     */
    void set_calibration_sink(helix::ICalibrationSink* sink) {
        controller_.set_sink_override(sink);
    }

  private:
    void before_show() override;
    void on_ui_destroyed() override;

    /** @brief Update state subject from panel state */
    void update_state_subject();

    /** @brief Update instruction text based on current state */
    void update_instruction_text();

    /** @brief Position crosshair at current calibration target */
    void update_crosshair_position();

    /**
     * @brief Reparent crosshair + capture surface + Cancel chip back into the
     *        overlay subtree so nothing is orphaned on the active screen.
     *
     * The full-screen capture surface and Cancel chip are lifted onto
     * lv_screen_active() during capture; they MUST be returned to the overlay
     * before it slides away, otherwise a live full-screen touch target would
     * linger on the screen behind it. Idempotent.
     */
    void restore_reparented_widgets();

    /**
     * @brief Handle calibration completion from panel
     * @param cal Calibration data if successful, nullptr if cancelled
     */
    void on_calibration_complete(const TouchCalibration* cal);

    /**
     * @brief Give up on this session: restore the pre-session calibration, tell
     *        the user why, and leave the overlay.
     *
     * Used by the bounded-retry guard and the press-and-hold escape. Takes the
     * same exit as handle_back_clicked() so the completion callback still reports
     * "cancelled" exactly once.
     *
     * @param reason Toast text explaining what happened.
     */
    void abort_session(const char* reason);

    //
    // State Machine
    //

    /// Panel, session, sink resolution, capture, retry and commit. Shared with
    /// the first-run wizard step so neither can drift from the other.
    helix::ui::TouchCalibrationController controller_;

    //
    // Subjects (managed by SubjectManager)
    //

    SubjectManager subjects_;
    helix::Subject state_subject_{};       ///< int: 0-5 for states
    helix::Subject instruction_subject_{}; ///< string: instruction text
    char instruction_buffer_[128];

    // Accept button countdown text
    helix::Subject accept_button_text_{};
    char accept_text_buffer_[32] = "Accept";

    //
    // Callbacks
    //

    CompletionCallback completion_callback_;
    bool callback_invoked_ = false; ///< Guard against double-invoke

    //
    // Widget References
    //

    lv_obj_t* crosshair_ = nullptr;

    // Original parent for crosshair. The widget is reparented to screen root
    // on activation so its coordinates are screen-absolute (required for
    // calibration accuracy — the overlay's title bar offsets the default XML
    // nesting). Restored on deactivate/cleanup.
    lv_obj_t* crosshair_orig_parent_ = nullptr;

    // The touch capture surface is lifted onto lv_screen_active() at 100%x100%
    // during capture so it covers the header too (uncalibrated top-edge taps
    // can't leak to the header Back button). Original parent is kept so it can
    // be reparented back into the overlay before dismiss.
    lv_obj_t* capture_overlay_ = nullptr;
    lv_obj_t* capture_orig_parent_ = nullptr;

    // In-capture Cancel chip lifted above the full-screen capture surface (the
    // Back button is unreachable while capturing). Restore state owned here.
    helix::ui::RaisedControl raised_cancel_;

    //
    // State Constants
    //

    static constexpr int kStateIdle = 0;
    static constexpr int kStatePoint1 = 1;
    static constexpr int kStatePoint2 = 2;
    static constexpr int kStatePoint3 = 3;
    static constexpr int kStateVerify = 4;
    static constexpr int kStateComplete = 5;

    static constexpr int kCrosshairSize = 50;
    static constexpr int kCrosshairHalfSize = kCrosshairSize / 2;

    //
    // Unattended-loop Guards
    //

    /// VERIFY rounds this session has left on its own — a countdown expiry or a
    /// fast-revert, neither of which the user asked for. Cleared by an Accept, a
    /// user-pressed Retry, and each show().
    int unattended_verify_rounds_ = 0;

    /// Restarting capture after this many unattended VERIFY rounds is a loop, not
    /// a retry: a user who cannot reach Accept will never reach it on the next
    /// pass either. Abort instead so the screen is escapable.
    static constexpr int kMaxUnattendedVerifyRounds = 2;

    static constexpr uint32_t kIdleCloseMs = 60000;

    bool close_when_idle_ = false;
    /// Armed while active; restarted each time the session moves to its next step.
    helix::ui::LvglTimerGuard idle_timer_;

    /// Consecutive LV_EVENT_LONG_PRESSED_REPEAT ticks seen on the current press.
    int hold_repeat_count_ = 0;

    /// Repeats required to abort. LVGL emits LONG_PRESSED after the indev's
    /// long-press time (400ms by default) and LONG_PRESSED_REPEAT every 100ms
    /// after that, so this is roughly a 1.4s hold — far longer than the taps
    /// calibration collects, and short enough to find by leaning on the screen.
    static constexpr int kHoldAbortRepeats = 10;

    friend class TouchCalibrationOverlayTestAccess;
};

// Global Instance Access

/**
 * @brief Get the global TouchCalibrationOverlay instance
 *
 * Creates the instance on first call and registers it for cleanup with
 * StaticPanelRegistry.
 *
 * @return Reference to the global TouchCalibrationOverlay
 */
inline TouchCalibrationOverlay& get_touch_calibration_overlay() {
    return lazy_global<TouchCalibrationOverlay>("TouchCalibrationOverlay");
}

/**
 * @brief Register touch calibration overlay event callbacks
 *
 * Registers the overlay's XML event callbacks.
 * Call during application initialization before creating overlay.
 */
void register_touch_calibration_overlay_callbacks();

} // namespace helix::ui
