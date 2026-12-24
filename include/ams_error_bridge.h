// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "ams_standing_fault.h"
#include "async_lifetime_guard.h"
#include "core/observer_factory.h"
#include "recovery_modal_presenter.h"

#include <string>

namespace helix {

/// Observes AmsState's action subject and routes AmsAction::ERROR edges into
/// RecoveryModalPresenter. Purely a bridge — contains no error semantics.
///
/// Also the application-wide backstop for faults nothing else surfaces: a
/// backend that raises ERROR without an ErrorEvent and without a `!!` line
/// (AFC's local action timeout) otherwise stops the spinner and shows the user
/// nothing at all, which reads as success.
class AmsErrorBridge {
  public:
    explicit AmsErrorBridge(helix::ui::RecoveryModalPresenter& presenter);
    ~AmsErrorBridge();
    void start(); ///< installs the observer on AmsState's action subject (one-shot)
  private:
    void on_action_changed(int action);

    /// Fires on every ams_action_detail subject change. Mid-ERROR-episode it
    /// re-consults current_error() so a fault whose text moved on while the
    /// action stayed ERROR is re-presented instead of leaving the first message
    /// on screen. Outside ERROR it is a no-op.
    void on_detail_changed(const char* detail);

    /// Raises the backend's fault while the print is paused, once per fault,
    /// whichever of the two came first (StandingFaultTrigger). Runs on every
    /// action, pause and stop-reason change.
    void evaluate_current_error_with_cause();

    /// Keeps the actions of the dialog on screen current: it withdraws one the
    /// standing copy of the same fault (same source and code) no longer offers,
    /// adds a lane-bound one (RecoveryAction::acts_on_lane) it now offers on the
    /// lane the shown text names, and withdraws a requires_paused one once the
    /// print is no longer paused. A dialog held past the ERROR edge takes the
    /// standing copy's text. A dialog the user closed stays closed. Runs on
    /// every backend data sync and print-state change.
    /// @p final_read: the caller is acting on the answer now (a parked fault about to
    /// reopen), so one reading without the fault ends it; otherwise it takes two in a row.
    void refresh_shown_lane_actions(bool final_read = false);
    /// Whether the fault on screen still stands: same source and code, whatever its text.
    [[nodiscard]] bool shown_fault_still_stands() const;
    /// Show @p ev, or take it into the fault parked behind its toast without
    /// opening the panel the user left.
    void apply_to_shown(const helix::ErrorEvent& ev);

    /// Runs one queue tick after the ERROR edge. Toasts only if the fault is
    /// still current and no dialog anywhere ended up describing it.
    void surface_unhandled_error();

    /// True when a dialog for this fault is already on screen.
    [[nodiscard]] bool fault_already_on_screen() const;

    helix::ui::RecoveryModalPresenter& presenter_;
    ObserverGuard action_observer_;
    /// Watches ams_action_detail so a fault whose content changes while
    /// AmsAction stays ERROR re-presents instead of going stale.
    ObserverGuard detail_observer_;
    ObserverGuard print_state_observer_;
    /// The stop reason can land after the pause, read from gcode_store.
    ObserverGuard stop_reason_observer_;
    /// Ticks on every backend data sync: refresh_shown_lane_actions().
    ObserverGuard data_revision_observer_;
    StandingFaultTrigger fault_trigger_;
    /// Expires the deferred fallback if Application drops the bridge between
    /// the ERROR edge and the tick the check runs on.
    AsyncLifetimeGuard lifetime_;
    int prev_action_ = -1;   ///< sentinel; no AmsAction maps to -1, so the first tick never edges
    bool presented_ = false; ///< true if we showed the modal for the current ERROR episode
    /// The action left ERROR while the fault it showed still stood (a lane move
    /// passes through Moving and back to Idle, and the firmware keeps the fault),
    /// so the dialog stayed up. It goes once that fault stops standing.
    bool held_past_edge_ = false;
    /// Consecutive updates the parked fault was missing from the backend.
    int parked_missing_ = 0;
    /// AmsState::fault_cause() when this bridge last presented the fault.
    std::string presented_cause_;
    /// AmsState::fault_cause(), else the backend operation_detail, captured at
    /// the ERROR edge for the fallback toast. Captured rather than re-read: the backend can be
    /// swapped between the edge and the deferred check.
    std::string error_detail_;
};

} // namespace helix
