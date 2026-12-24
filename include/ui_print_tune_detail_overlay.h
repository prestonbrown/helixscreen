// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "overlay_base.h"

namespace helix::ui {

/**
 * @brief One Print Tune value on a screen of its own: Z offset or pressure advance
 *
 * Layout only. PrintTuneOverlay owns the subjects, the callbacks and the commands; open these
 * through its show_z() and show_pa(), which make those live first.
 */
class PrintTuneDetailOverlay : public OverlayBase {
  public:
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
};

class PrintTuneZOverlay : public PrintTuneDetailOverlay {
  public:
    const char* get_name() const override {
        return "Print Tune Z";
    }
    const char* xml_component() const override {
        return "print_tune_z_panel";
    }
};

class PrintTunePaOverlay : public PrintTuneDetailOverlay {
  public:
    const char* get_name() const override {
        return "Print Tune PA";
    }
    const char* xml_component() const override {
        return "print_tune_pa_panel";
    }
};

} // namespace helix::ui
