// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_context_menu.h"

namespace helix::ui {

/// The step sizes of one Print Tune stepper. The action id is the picked index; the item index is
/// the stepper the owner opened it for.
class TuneStepMenu : public ContextMenu {
    HELIX_CONTEXT_MENU_KIND(TuneStepMenu)

  public:
    /// Register the rows' callback. Idempotent. Their labels are PrintTuneOverlay's subjects.
    static void register_callbacks();

  protected:
    const char* xml_component_name() const override {
        return "tune_step_menu";
    }
};

} // namespace helix::ui
