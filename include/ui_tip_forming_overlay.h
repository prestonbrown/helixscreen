// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl/lvgl.h"
#include "overlay_base.h"

namespace helix::ui {

/**
 * @brief The tip forming tuner's view (#2187): Calibration -> Tip Forming.
 *
 * A view over TipFormRunner's subjects: the tune belongs to the runner, so a
 * screensaver or a view pushed on top changes nothing. Closing the overlay is
 * leaving: the tune ends, once any lane operation under way has finished.
 *
 * @threading Main thread only
 */
class TipFormingOverlay : public OverlayBase {
  public:
    const char* get_name() const override {
        return "Tip Forming";
    }
    const char* xml_component() const override {
        return "tip_forming_overlay";
    }
    /// Freed on close; each opening builds from the runner's current state.
    bool destroy_on_close() const override {
        return true;
    }

    void register_callbacks() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_dismissed() override;
    /// Save, asking first whether to turn tip forming on when it is off.
    void save_clicked();
};

TipFormingOverlay& get_tip_forming_overlay();

} // namespace helix::ui
