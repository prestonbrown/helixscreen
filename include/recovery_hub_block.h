// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "error_event.h"

#include <optional>

/**
 * @file recovery_hub_block.h
 * @brief The fault dialog's section for a load the hub refused
 *
 * When a filament system cannot load a lane because another lane's filament is
 * still in the hub (ErrorEvent::hub_blocked), RecoveryFaultModal shows a card for
 * the lane in the hub: its color and name, the hub sensor's live reading, and a
 * Retract / Feed jog with a 5 / 10 / 20 mm step. The jog runs on the backend's
 * ILaneMove capability, and Load and Resume (the primary button) waits until the
 * hub reads clear. The XML in recovery_fault_modal.xml binds these subjects:
 *
 *   recovery_hub_state       HubBlockState: 0 hides the card
 *   recovery_hub_load_held   1 disables the primary button
 *   recovery_hub_lane_known  0 hides the swatch and the jog row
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

/// Load and Resume waits on the hub reading clear. A hub with no reading never
/// holds it: the user can see the hub and judge for themselves.
[[nodiscard]] bool hub_block_load_enabled(HubBlockState state);

/// The jog distance for step chip @p index (5, 10 or 20 mm); 10 for an unknown index.
[[nodiscard]] float hub_block_step_mm(int index);

/// Register the subjects and the jog callbacks. Call once before
/// recovery_fault_modal.xml is registered. Idempotent.
void recovery_hub_block_register();

/**
 * @brief One fault dialog's hub card
 *
 * Main thread only. The jog callbacks reach the card through the dialog that
 * holds it (RecoveryFaultModal::hub_block()).
 */
class RecoveryHubBlock {
  public:
    RecoveryHubBlock() = default;
    ~RecoveryHubBlock();
    RecoveryHubBlock(const RecoveryHubBlock&) = delete;
    RecoveryHubBlock& operator=(const RecoveryHubBlock&) = delete;

    /// Publish @p block and follow the hub's reading from the active backend.
    /// @p fault_path is the dialog's diagram claim: it marks the stop short of the
    /// hub while the hub holds filament and hides once it reads clear.
    void begin(const HubBlockedLoad& block, FaultPathHold* fault_path);
    /// Hide the card and stop following. No-op when not begun.
    void end();
    /// Re-read the hub from the active backend and republish.
    void refresh();
    /// Publish @p state, as refresh() does with a live reading.
    void apply(HubBlockState state);
    /// Jog the lane in the hub by the selected step: @p direction > 0 feeds, < 0 retracts.
    void jog(int direction);

    [[nodiscard]] bool active() const {
        return active_;
    }

  private:
    HubBlockedLoad block_;
    FaultPathHold* fault_path_ = nullptr;
    ObserverGuard revision_observer_;
    bool active_ = false;
};

} // namespace helix::ui
