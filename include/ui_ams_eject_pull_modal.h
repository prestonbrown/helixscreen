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
 * @brief The hand step after a lane's Eject (ILaneFullEject::eject_lane_full()).
 *
 * The unit has backed the strand past its gears; the user pulls it out of the
 * lane's inlet. The lane's pill follows the backend live: Done is enabled once
 * the lane reads empty, and Load It Back (the lane menu's Load) is offered while
 * the strand is still there.
 *
 * Subjects are static, as for every modal: the XML engine has one name scope.
 */
class AmsEjectPullModal : public Modal {
  public:
    using LoadBack = std::function<void(int slot)>;

    AmsEjectPullModal(int slot, LoadBack load_back);
    ~AmsEjectPullModal() override = default;

    const char* get_name() const override {
        return "Eject Pull";
    }
    const char* component_name() const override {
        return "ams_eject_pull_modal";
    }

    /// Create the prompt for @p slot and show it, stack-owned. @p load_back runs
    /// the lane menu's Load for the slot.
    static void show_for(int slot, LoadBack load_back);

    /// Whether the pulled lane reads empty, which enables Done. A lane whose
    /// presence the backend cannot tell is not empty.
    [[nodiscard]] static bool lane_reads_empty(const SlotInfo& slot);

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

    static helix::Subject title_subject_;
    static char title_buf_[96];
    static helix::Subject prompt_subject_;
    static char prompt_buf_[192];
    static helix::Subject done_subject_;
    static char done_buf_[160];
    static helix::Subject lane_subject_;
    static char lane_buf_[64];
    static helix::Subject empty_subject_;
    static helix::Subject color_subject_;
};

} // namespace helix::ui
