// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_modal.h"

#include "ams_types.h"
#include "core/observer_guard.h"
#include "core/subject.h"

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
 * Offered by offer_after_unload() as a toast action. The prompt follows the
 * backend live: it waits while the unit still works the lane, Done is enabled
 * once the lane reads empty, and Load It Back (the lane menu's Load) is offered
 * while the strand is there to load.
 *
 * Subjects are static, as for every modal: the XML engine has one name scope.
 */
class AmsLanePullOutModal : public Modal {
  public:
    using LoadBack = std::function<void(int slot)>;

    /// ams_pull_out_state: what the lane is doing while the prompt is open.
    enum class Stage { Unloading = 0, Pull = 1, Empty = 2 };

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

    /// After @p slot's unload was accepted: when its unit keeps the strand, a toast
    /// offers "Remove filament", which opens the prompt. @p load_back runs the lane
    /// menu's Load for the slot. Returns whether it offered.
    static bool offer_after_unload(const AmsBackend& backend, int slot, LoadBack load_back);

    /// Create the prompt for @p slot and show it, stack-owned.
    static void show_for(int slot, LoadBack load_back);

    /// The prompt's stage for @p slot: the unit still working it, a strand to pull,
    /// or a lane that reads empty. A lane whose presence the backend cannot tell
    /// is not empty.
    [[nodiscard]] static Stage stage_for(const AmsSystemInfo& info, const SlotInfo& slot,
                                         int slot_index);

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

    static helix::Subject wait_subject_;
    static char wait_buf_[160];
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
