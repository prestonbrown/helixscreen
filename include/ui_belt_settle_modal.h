// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_modal.h"

namespace helix::ui {

/**
 * @brief Belt Tension's settling-laps options
 *
 * The switch writes settings_belt_settle_laps (off skips the laps before every
 * sweep and pluck); the clearance buttons write settings_belt_front_clearance.
 * Both are saved per printer the moment they are tapped; Done only closes.
 */
class BeltSettleModal : public Modal {
  public:
    const char* get_name() const override {
        return "Belt Settle Options";
    }
    const char* component_name() const override {
        return "belt_settle_modal";
    }

    /// Register the switch's and the clearance buttons' callbacks. Idempotent.
    static void register_callbacks();

  protected:
    void on_show() override;
};

} // namespace helix::ui
