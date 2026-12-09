// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_canvas.h"
#include "screensaver_eyes_sim.h"
#include "screensaver_sim_saver.h"

#include <cstdint>
#include <lvgl.h>
#include <optional>
#include <vector>

namespace helix::ui {

/**
 * @brief A pair of cartoon eyes that dart about, blink and change style
 *
 * helix::ui::EyesSim draws into the canvas at the display's own depth, RGB565 or XRGB8888, and
 * reports the boxes it repainted. A print shows on the progress card.
 */
class EyesScreensaver : public SimSaver<EyesSim> {
  public:
    ScreensaverType type() const override {
        return ScreensaverType::EYES;
    }

  protected:
    std::optional<lv_color_format_t> canvas_format() const override {
        return kSaverBuildCanvasFormat;
    }
    /// Steps the sim and logs each style it swaps to.
    void on_frame(uint32_t dt_ms, std::vector<DirtyRect>& dirty) override;
};

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
