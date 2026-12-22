// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "overlay_base.h"

namespace helix::ui {

/// Calibration -> Rotation distance: a view over RotationDistanceRunner's subjects.
/// Closing it ends the run and turns the nozzle off.
class RotationDistanceOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Rotation Distance";
    }
    const char* xml_component() const override {
        return "rotation_distance_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }

    void register_callbacks() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_dismissed() override;

    // The footer's buttons, whose meaning follows the run's stage.
    void back_clicked();
    void skip_clicked();
    void primary_clicked();
    /// The caliper's reading, on the keypad: to the mark, or what is left after extruding.
    void enter_distance();
};

RotationDistanceOverlay& get_rotation_distance_overlay();

} // namespace helix::ui
