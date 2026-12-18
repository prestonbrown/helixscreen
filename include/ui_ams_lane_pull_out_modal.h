// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_modal.h"

#include "ams_types.h"
#include "core/observer_guard.h"
#include "core/subject.h"

#include <cstdint>
#include <functional>
#include <string>

namespace helix {
class AmsBackend;
} // namespace helix

namespace helix::ui {

/**
 * @brief The hand step after an unload on a unit whose feeder keeps the strand
 *        (AmsUnit::unload_leaves_strand_gripped): press the lane's lever and pull
 *        the filament out.
 *
 * Offered by offer_after_unload() as a toast action once the unload has finished.
 * The prompt follows the backend live: Done is enabled once the lane reads empty,
 * and Load It Back (the lane menu's Load) is offered while the strand is there.
 *
 * Subjects are static, as for every modal: the XML engine has one name scope.
 */
class AmsLanePullOutModal : public Modal {
  public:
    using LoadBack = std::function<void(int slot)>;

    /// ams_pull_out_state: a strand waiting to be pulled, or a lane that reads empty.
    enum class Stage { Pull = 0, Empty = 1 };

    /// Where an accepted unload stands, as offer_after_unload() watches it.
    enum class UnloadProgress {
        NotStarted, ///< the unit has not reached this lane yet (another lane's unload runs)
        Running,    ///< the unit is working this lane
        Finished,   ///< done, the strand still in the slot: offer the hand step
        Dropped,    ///< failed, or the slot already reads empty: offer nothing
    };

    AmsLanePullOutModal(int slot, LoadBack load_back);
    ~AmsLanePullOutModal() override = default;

    const char* get_name() const override {
        return "Lane Pull Out";
    }
    const char* component_name() const override {
        return "ams_lane_pull_out_modal";
    }

    /// Whether an unload of @p slot leaves its strand for the user to pull out.
    [[nodiscard]] static bool needs_hand_pull_out(const AmsSystemInfo& info, int slot);

    /// How @p slot's unload stands, from the backend's snapshot. @p seen_running says
    /// whether an earlier snapshot already showed the unit working the lane: until it
    /// has, the lane is queued while the system is busy or holds a hidden queued
    /// operation, and dropped once the system is at rest with neither. The unit working
    /// a lane is AmsSystemInfo::operation_working_slot, which the backend publishes for
    /// its lane ops, and a busy system after that is still finishing. A failure is an
    /// AmsAction::ERROR, a fault on the slot, or a firmware warning or error since the
    /// watch began (@p alerts_at_start against AmsSystemInfo::firmware_alert_count).
    [[nodiscard]] static UnloadProgress unload_progress(const AmsSystemInfo& info,
                                                        const SlotInfo& slot, int slot_index,
                                                        bool seen_running,
                                                        uint32_t alerts_at_start);

    /// After @p slot's unload was accepted on a unit that keeps the strand: watch the
    /// backend, and once the unload finishes with the strand still in the slot, toast
    /// "Remove filament", which opens the prompt. Nothing shows while it runs, after a
    /// failure, or for a slot that already reads empty; a dropped queue or another
    /// backend ends the watch. A newer call replaces an unfinished watch. Each toast
    /// opens its own lane. @p load_back runs the lane menu's Load for the slot. Returns
    /// whether it is watching.
    static bool offer_after_unload(const AmsBackend& backend, int slot, LoadBack load_back);

    /// The user aborted the running operation (abort_ams_operation()): an unload they
    /// stopped leaves nothing to offer, so an unfinished watch ends without a toast.
    static void withdraw_offer();

    /// End any watch, release its observers and forget every offer, so a test case
    /// starts with none pending. Main thread only.
    static void reset_offers_for_test();

    /// Create the prompt for @p slot and show it, stack-owned.
    static void show_for(int slot, LoadBack load_back);

    /// The prompt's stage for @p slot. A lane whose presence the backend cannot tell
    /// is not empty.
    [[nodiscard]] static Stage stage_for(const SlotInfo& slot);

    /// Write the subjects for @p slot from @p backend (nullptr: no backend).
    static void populate(const AmsBackend* backend, int slot);

    static void init_subjects();

  protected:
    void on_show() override;
    void on_ok() override;
    /// Load It Back.
    void on_cancel() override;
    /// Closes without loading: a stray key must not move filament.
    void on_escape() override;

  private:
    void refresh();

    int slot_;
    LoadBack load_back_;
    ObserverGuard revision_observer_;
    ObserverGuard backend_observer_;

    static helix::Subject prompt_subject_;
    static char prompt_buf_[192];
    static helix::Subject done_subject_;
    static char done_buf_[160];
    static helix::Subject lane_subject_;
    static char lane_buf_[64];
    static helix::Subject state_subject_;
    static helix::Subject empty_subject_;
    static helix::Subject load_blocked_subject_;
    static helix::Subject color_subject_;
};

} // namespace helix::ui
