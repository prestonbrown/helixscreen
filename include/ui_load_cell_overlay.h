// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "load_cell_runner.h"
#include "overlay_base.h"

namespace helix::ui {

/// Calibration -> Load cell: a view over LoadCellRunner's subjects. Closing it closes the
/// printer's calibration session.
class LoadCellOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Load Cell";
    }
    const char* xml_component() const override {
        return "load_cell_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void register_callbacks() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_dismissed() override;

    /// The footer's primary button, by stage.
    void primary_clicked();
    /// The weight, on the keypad.
    void enter_weight();
};

LoadCellOverlay& get_load_cell_overlay();

} // namespace helix::ui
