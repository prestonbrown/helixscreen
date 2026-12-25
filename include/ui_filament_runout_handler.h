// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file ui_filament_runout_handler.h
 * @brief Handles filament runout guidance during print pauses
 *
 * Extracted from PrintStatusPanel to reduce complexity. Manages:
 * - Detection of filament runout condition on print pause
 * - Display of guidance modal with action buttons
 * - User interaction: load filament, unload, purge, resume, cancel
 * - State tracking to prevent repeated modal popups per pause event
 *
 * The handler owns a RunoutGuidanceModal and coordinates between:
 * - FilamentSensorManager (runout detection)
 * - StandardMacros (filament operations, resume, cancel)
 * - IMoonrakerAPI (command execution)
 *
 * @see docs/FILAMENT_RUNOUT.md for feature design
 */

#include "ui_runout_guidance_modal.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/timer_guard.h"
#include "parked_notice.h"
#include "runout_other_head.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

// Forward declarations
namespace helix {
class IMoonrakerAPI;
}

// Forward declare the global PrintState enum (defined in ui_panel_print_status.h)
enum class PrintState;

namespace helix::ui {

/**
 * @brief Manages filament runout guidance for PrintStatusPanel
 *
 * Extracted from PrintStatusPanel to reduce complexity. Handles:
 * - Checking for runout condition when print enters Paused state
 * - Showing guidance modal with 6 action buttons
 * - Executing filament operations via StandardMacros
 * - Tracking whether modal was shown for current pause
 *
 * Usage:
 * @code
 *   auto handler = std::make_unique<FilamentRunoutHandler>(api);
 *
 *   // On print state change:
 *   handler->on_print_state_changed(old_state, new_state);
 *
 *   // When API changes:
 *   handler->set_api(new_api);
 * @endcode
 */
class FilamentRunoutHandler {
    // Reaches dispatch_load() without a live modal — see
    // tests/test_helpers/filament_runout_handler_test_access.h.
    friend class FilamentRunoutHandlerTestAccess;

  public:
    /**
     * @brief Construct handler with dependencies
     *
     * @param api IMoonrakerAPI for macro execution (may be nullptr in tests)
     */
    explicit FilamentRunoutHandler(IMoonrakerAPI* api);

    ~FilamentRunoutHandler();

    // Non-copyable, non-movable
    FilamentRunoutHandler(const FilamentRunoutHandler&) = delete;
    FilamentRunoutHandler& operator=(const FilamentRunoutHandler&) = delete;
    FilamentRunoutHandler(FilamentRunoutHandler&&) = delete;
    FilamentRunoutHandler& operator=(FilamentRunoutHandler&&) = delete;

    /**
     * @brief Handle print state transitions
     *
     * Called by PrintStatusPanel when print state changes.
     * - On transition to Paused: checks for runout and shows modal if detected
     * - On transition to Printing: resets flag and hides modal
     *
     * @param old_state Previous print state
     * @param new_state New print state
     */
    void on_print_state_changed(::PrintState old_state, ::PrintState new_state);

    /**
     * @brief Update the IMoonrakerAPI pointer
     *
     * @param api New API pointer (may be nullptr)
     */
    void set_api(IMoonrakerAPI* api) {
        api_ = api;
    }

    /**
     * @brief Hide the runout guidance modal if visible
     *
     * Called when panel is deactivated or navigated away from. A notice the user
     * already left the guidance behind stays: the pause goes on.
     */
    void hide_modal();

    using WakeFn = std::function<void()>;
    /// Wakes the display when the guidance appears. Its owner supplies it; unset, the
    /// guidance shows without waking.
    void set_wake(WakeFn wake) {
        wake_ = std::move(wake);
    }

    //
    // Testing API
    //

    /**
     * @brief Check if modal was shown for current pause event
     * @return true if modal was already shown for this pause
     */
    bool is_modal_shown_for_pause() const {
        return runout_modal_shown_for_pause_;
    }

    /**
     * @brief Check if the runout guidance modal is currently visible
     * @return true if modal is shown
     */
    bool is_modal_visible() const {
        return runout_modal_.is_visible();
    }

    /// Whether the user left the guidance unanswered and its notice waits to reopen it.
    bool is_parked() const {
        return notice_.parked();
    }

  private:
    /// For a backend that raises its own runout fault: whether that fault has
    /// failed to appear within the grace (helix::runout_ownership). While the
    /// grace runs, arms backend_fault_timer_ to ask again when it ends.
    bool backend_runout_fault_overdue();

    //
    // Dependencies
    //

    IMoonrakerAPI* api_;
    WakeFn wake_;

    //
    // State
    //

    /// Runout guidance modal (RAII - auto-hides when destroyed)
    RunoutGuidanceModal runout_modal_;
    /// The guidance is on screen, or waiting under the chooser to come back.
    bool guidance_up() const {
        return runout_modal_.is_visible() || runout_modal_.is_stepped_aside();
    }

    /// The notice that reopens the guidance the user closed unanswered. Up only during
    /// that pause: it ends with the pause, when the runout clears, or when another
    /// cause explains the pause.
    ParkedNotice notice_{[this] { reopen_guidance(); }};
    /// Watches the runout while the notice is up.
    ObserverGuard parked_cleared_observer_;

    /// Flag to track if runout modal was shown for current pause
    /// Reset when print resumes or ends, prevents repeated modal popups
    bool runout_modal_shown_for_pause_{false};

    /// The lane the shown runout came from (FilamentSensorManager::real_runout_lane()),
    /// -1 when it named none. Load and Unload act on its head.
    int runout_lane_{-1};

    /// Set when the user triggers Load/Unload/Purge from within the modal. While
    /// true, the sensor-driven auto-close is suppressed so a user-initiated load
    /// (which itself makes the sensor read present) keeps the dialog open for a
    /// follow-up purge. An EXTERNAL resolution (no in-dialog action) still closes.
    bool user_took_manual_action_{false};

    /// Latch for the auto-close observer (#991). The observer on the any-runout
    /// subject fires its initial read (and any startup-grace transient 0) the
    /// moment it's installed — which used to close the modal immediately after a
    /// UI restart. We only auto-close on a GENUINE runout→clear transition, so we
    /// require having first observed a confirmed runout (value==1) while the modal
    /// is open. Reset to false in show_runout_guidance_modal() so each fresh modal
    /// must re-confirm an active runout before auto-close can fire.
    bool runout_confirmed_active_{false};

    /// Observes FilamentSensorManager::get_any_runout_subject(); auto-closes the
    /// modal when the runout clears externally. Static singleton subject, so a
    /// plain ObserverGuard (no SubjectLifetime token) is correct.
    ObserverGuard runout_cleared_observer_;

    /// Observes AmsState::get_active_tool_port_present_subject() to gate the
    /// Resume button on first-gate (port) filament presence (#991). On auto-feed
    /// backends, Resume is disabled until filament is present at the active
    /// tool's port sensor. Static singleton subject — plain ObserverGuard, no
    /// SubjectLifetime token. Only installed while the modal is up on an
    /// auto-feed backend; reset in hide_runout_guidance_modal().
    ObserverGuard port_present_observer_;

    /// True while the current modal is on an auto-feed backend (Snapmaker U1),
    /// captured at show time. Gates whether the port-present observer drives the
    /// Resume block — non-auto-feed backends never gate Resume.
    bool autofeed_context_{false};
    /// The runout head's port has read empty since the guidance opened, so filament
    /// there now is a new spool.
    bool port_was_empty_{false};

    /// True from a pause that showed no guidance until the guidance shows or the
    /// pause ends; the two observers below re-check while it holds.
    bool watching_paused_{false};

    /// Observes FilamentSensorManager::get_runout_signature_subject() while
    /// watching_paused_: a sensor reading empty after the pause began.
    ObserverGuard runout_signature_observer_;

    /// Observes PrinterPrintState::get_print_exception_subject() while
    /// watching_paused_: a pause cause naming the run-out lane after the pause.
    ObserverGuard pause_cause_observer_;

    /// Rechecks a runout pause once the backend's own fault is overdue.
    LvglTimerGuard backend_fault_timer_;

    /// The head the guidance offers "Use Another Toolhead" for; -1 while no
    /// guidance is up.
    int other_head_runout_head_{-1};

    /// Re-checks the printer every second while the guidance is up.
    LvglTimerGuard other_head_offer_timer_;

    /// A switch to another head was sent from this guidance and has not
    /// ended: the dialog shows it in progress, every action disabled.
    bool switch_sent_{false};

    /// The head that switch goes to, as the user reads it.
    std::string switch_target_name_;

    /// When the printer was first seen stranded on another head (routing moved,
    /// idle, still paused) while the guidance is up.
    std::optional<uint32_t> stranded_since_;

    /// When the printer was first seen busy inside the pause.
    std::optional<uint32_t> busy_since_;

    /// Async callback safety guard
    helix::AsyncLifetimeGuard lifetime_;

    //
    // Internal Methods
    //

    /**
     * @brief Check if runout condition exists and show guidance modal if appropriate
     *
     * Called when print transitions to Paused state. Checks if runout sensor
     * is available and shows no filament - if so, displays guidance modal.
     */
    void check_and_show_runout_guidance();

    /// While a pause has shown no guidance, re-check whenever a runout could
    /// have become real since: a sensor reading changes, or the pause cause.
    void watch_for_runout_while_paused();

    /// Drop the re-check observers; the pause ended or its guidance showed.
    void stop_watching_for_runout();

    /// Follow the printer while the guidance is up: offer "Use Another
    /// Toolhead" exactly while its facts allow it, show a switch or the
    /// firmware's own work in progress, and keep the Resume gate on the
    /// runout head.
    void refresh_from_printer();

    /// Whether the dialog's guidance still describes the runout head: no
    /// switch in flight, and the printer (where its filament system reports
    /// the facts) idle in the pause on that head with the routing still on it.
    [[nodiscard]] bool guidance_current() const;

    /// Gate Resume on the runout head's port reading, while guidance_current().
    void sync_resume_gate();

    /// Say which feeder to refill, or that it holds filament to load.
    void publish_refill_guidance(bool port_empty);

    /// Close the guidance and offer Resume on the head the printer moved the
    /// print to, once it has sat there idle and paused past the settle time.
    /// True when it did.
    bool take_stranded(const helix::runout_other_head::RunoutFacts& facts);

    /// Drop everything the shown guidance holds: the re-check timer, a switch
    /// in progress, the observers, and the explained runout. Never hides the
    /// dialog itself; its on_hidden hook calls this.
    void end_guidance();

    /// The user closed the guidance unanswered while its pause lasts: leave the notice,
    /// unless the runout has cleared already.
    void park_guidance();

    /// The notice's button: show the guidance again.
    void reopen_guidance();

    /// The runout or its pause is over: take the notice down.
    void end_parked();

    /**
     * @brief Show the runout guidance modal
     *
     * Called when print pauses and runout sensor shows no filament.
     * Configures all 6 button callbacks and displays the modal.
     */
    void show_runout_guidance_modal();

    /**
     * @brief Hide and cleanup the runout guidance modal
     */
    void hide_runout_guidance_modal();

    /**
     * @brief Dispatch the dialog's "Load filament" action.
     *
     * Routes through the shared plan_load() ladder — AMS backend, then the
     * configured LOAD_FILAMENT macro, then raw gcode — so this dialog agrees
     * with the Filament panel and the AMS sidebar. Two constraints are specific
     * to this surface: parameters are never prompted for (ParamPolicy::Suppress,
     * because a param panel would stack on top of this live dialog), and a
     * refusal never navigates away (the dialog the user is standing in would be
     * torn down beneath them).
     *
     * Main thread only — called from the modal's button callback after its
     * LifetimeToken check.
     */
    void dispatch_load();

    /**
     * @brief Dispatch the dialog's "Unload filament" action.
     *
     * The plan_unload() counterpart of dispatch_load(). It goes through the plan,
     * not StandardMacros::execute(), which has no backend tier and no raw-gcode
     * fallback: a printer whose AMS backend handles unload would get "Unload macro
     * not configured".
     *
     * The unload target is the current lane, and unload_target_is_loaded()'s
     * is_current_slot arm is what keeps it reachable here — a runout clears the
     * lane's own sensor while filament is still at the head (#995 / #1199).
     *
     * Main thread only.
     */
    void dispatch_unload();

    /**
     * @brief Dispatch the dialog's "Purge" action.
     *
     * Tiers 2 and 3 only — there is no backend purge entry point, so there is no
     * plan_purge() to route through. Same ParamPolicy::Suppress and the same
     * never-navigate rule as the other two buttons.
     *
     * Main thread only.
     */
    void dispatch_purge();
};

} // namespace helix::ui
