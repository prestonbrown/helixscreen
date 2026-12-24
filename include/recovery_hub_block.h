// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "error_event.h"

#include <optional>

/**
 * @file recovery_hub_block.h
 * @brief The fault panel's section for a load the hub refused
 *
 * When a filament system cannot load a lane because another lane's filament is
 * still in the hub (ErrorEvent::hub_blocked), RecoveryFaultOverlay shows a card for
 * the lane in the hub: its color and name, the hub sensor's live reading, and a
 * Retract / Feed jog with a 5 / 10 / 20 mm step. The jog runs on the backend's
 * ILaneMove capability, one move at a time, never feeding into a hub that reads
 * filament nor retracting from one that reads clear, and within the backend's
 * travel limit. The load (RecoveryAction::waits_for_clear_hub) waits until the hub
 * reads clear. The XML in recovery_fault_overlay.xml binds these subjects:
 *
 *   recovery_hub_state       HubBlockState: 0 hides the card
 *   recovery_hub_load_held   1 disables the primary button
 *   recovery_hub_lane_known  0 hides the swatch and the jog row
 *   recovery_hub_retract_ok, recovery_hub_feed_ok   0 disables that jog button
 *   recovery_hub_lane_name, recovery_hub_lane_color, recovery_hub_clear_text
 *   recovery_hub_jog_step    the selected step chip (0..2)
 */
namespace helix::ui {

class FaultPathHold;

/// What the hub card shows. The values are what `recovery_hub_state` holds.
enum class HubBlockState {
    None = 0,     ///< not a hub-blocked fault: the card is hidden
    Filament = 1, ///< the hub sensor reads filament
    Clear = 2,    ///< the hub sensor reads clear
    Unread = 3,   ///< no hub reading for the loading lane
};

/// The card's state for a hub reading (ILaneMove::hub_holds_filament()).
[[nodiscard]] HubBlockState hub_block_state(std::optional<bool> hub_holds_filament);

/// The load waits on the hub reading clear. A hub with no reading holds it too:
/// nothing says the strand has gone.
[[nodiscard]] bool hub_block_load_enabled(HubBlockState state);

/// Whether a jog may be sent now: one move at a time, no feed into a hub that
/// reads filament, no retract from one that reads clear, and the net travel
/// (@p net_mm, feed positive) kept within +/- @p limit_mm. @p direction > 0
/// feeds, < 0 retracts.
[[nodiscard]] bool hub_jog_allowed(HubBlockState state, bool in_flight, float net_mm, float step_mm,
                                   float limit_mm, int direction);

/// The jog distance for step chip @p index (5, 10 or 20 mm); 10 for an unknown index.
[[nodiscard]] float hub_block_step_mm(int index);

/// Register the subjects and the jog callbacks. Call once before
/// recovery_fault_overlay.xml is registered. Idempotent.
void recovery_hub_block_register();

/**
 * @brief One fault panel's hub card
 *
 * Main thread only. The jog callbacks reach the card through the panel that
 * holds it (RecoveryFaultOverlay::hub_block()).
 */
class RecoveryHubBlock {
  public:
    RecoveryHubBlock() = default;
    ~RecoveryHubBlock();
    RecoveryHubBlock(const RecoveryHubBlock&) = delete;
    RecoveryHubBlock& operator=(const RecoveryHubBlock&) = delete;

    /// Publish @p block and follow the hub's reading from the active backend.
    /// @p fault_path is the panel's diagram claim: it marks the stop short of the
    /// hub while the hub holds filament and hides once it reads clear.
    /// @p holds_primary: the primary button is the load, held until the hub clears.
    void begin(const HubBlockedLoad& block, FaultPathHold* fault_path, bool holds_primary);
    /// Hide the card and stop following. No-op when not begun.
    void end();
    /// Re-read the hub from the active backend and republish.
    void refresh();
    /// Publish @p state, as refresh() does with a live reading.
    void apply(HubBlockState state);
    /// Jog the lane in the hub by the selected step: @p direction > 0 feeds, < 0
    /// retracts. Refused when hub_jog_allowed() says no.
    void jog(int direction);
    /// Select step chip @p index and republish what the jog allows.
    void select_step(int index);

    [[nodiscard]] bool active() const {
        return active_;
    }

  private:
    /// Republish the card's subjects from the current reading and jog state.
    void publish();

    HubBlockedLoad block_;
    FaultPathHold* fault_path_ = nullptr;
    ObserverGuard revision_observer_;
    HubBlockState state_ = HubBlockState::None;
    bool active_ = false;
    bool holds_primary_ = false;
    bool in_flight_ = false;
    float net_mm_ = 0.0f;
    float limit_mm_ = 0.0f;
    /// Bumped by begin(), so a move a previous fault's card sent cannot end this one's.
    unsigned jog_generation_ = 0;
    /// Gates a move's completion; last, so it expires first.
    helix::AsyncLifetimeGuard lifetime_;
};

} // namespace helix::ui
