// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "overlay_base.h"
#include "skew_ring_runner.h"

namespace helix::ui {

/// Calibration -> Skew and shrinkage: a view over SkewRingRunner's subjects. Closing it
/// loses nothing; the print and the readings are the runner's.
class SkewRingOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Skew and Shrinkage";
    }
    const char* xml_component() const override {
        return "skew_ring_overlay";
    }
    /// Kept: a finished print raises it over Print Status, and the tree must survive
    /// the pop that takes it out of the stack.
    bool destroy_on_close() const override {
        return false;
    }

    void register_callbacks() override;

    /// A tap on one of the footer's buttons: does what SkewRingRunner::buttons() gives it.
    void clicked(SkewRingButton SkewRingButtons::*button);
    /// The caliper's reading, on the keypad.
    void enter_reading();
    /// Over whatever is on top, with the finished print's status page taken away.
    void return_from_print();
};

SkewRingOverlay& get_skew_ring_overlay();

} // namespace helix::ui
