// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver.h"
#include "screensaver_clock.h"
#include "screensaver_clock_saver.h"
#include "screensaver_eyes_sim.h"

#include <cstdint>
#include <lvgl.h>
#include <optional>
#include <vector>

namespace helix::ui {

/// The corner clock's two lines: the time of day, then the print's ETA and time left while a
/// print is on the readout, else the date. No AM/PM of its own: the time carries it.
ClockLines eyes_clock_lines(const ClockReading& reading);

/**
 * @brief A pair of cartoon eyes that dart about, blink and change style, with a small clock
 *
 * helix::ui::EyesSim draws the eyes and keeps a corner clear; this class draws the clock there
 * with lv_draw_label, so the canvas takes lv_draw_canvas_format(). The clock moves corner at
 * each style swap, and shows the print while one runs.
 */
class EyesScreensaver : public ClockSaver<EyesSim> {
  public:
    ScreensaverType type() const override {
        return ScreensaverType::EYES;
    }

  protected:
    std::optional<lv_color_format_t> canvas_format() const override {
        return lv_draw_canvas_format();
    }
    /// Steps the sim and the clock, and logs each style it swaps to.
    void on_frame(uint32_t dt_ms, std::vector<DirtyRect>& dirty) override;
    void draw_clock_text(const std::vector<DirtyRect>& under,
                         std::vector<DirtyRect>& dirty) override;
    void reset_clock_text() override;

  private:
    friend class EyesScreensaverTestAccess;

    SaverLabel time_;
    SaverLabel line_;
    ClockTextCache lines_{eyes_clock_lines, true};
    /// The lines and box the fonts were picked for.
    ClockLines font_lines_;
    DirtyRect font_box_;
    const lv_font_t* time_font_ = nullptr;
    const lv_font_t* line_font_ = nullptr;
};

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
