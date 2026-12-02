// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver.h"
#include "screensaver_clock.h"
#include "screensaver_clock_saver.h"
#include "screensaver_highfly_sim.h"

#include <cstdint>
#include <initializer_list>
#include <lvgl.h>
#include <optional>
#include <string>
#include <vector>

namespace helix::ui {

/// High Fly's text block and AM/PM: while the numerals count down (highfly_counts_down()), the
/// print's first line and the time of day; while they spell a highfly_word(), the time of day
/// and the weekday; with no AM/PM in either, since the numerals are not a time. clock_lines()
/// otherwise.
ClockLines highfly_clock_lines(const ClockReading& reading);

/// A line of High Fly text and the box it must fit: a view for one highfly_text_font() call,
/// so `text` refers to the caller's string and must not outlive that call.
struct HighflyTextLine {
    const std::string& text;
    DirtyRect box;
};

/// The one face `lines` share (the date block's two lines; AM/PM on its own): the largest that
/// puts each non-empty line on one row inside its box, the smallest face when none does. Null
/// only with no fonts registered.
const lv_font_t* highfly_text_font(std::initializer_list<HighflyTextLine> lines);

/**
 * @brief High Fly: over a sunlit cloud deck with a clock of haloed stroke numerals at the
 * cloud line
 *
 * helix::ui::HighFlySim draws the sky, clouds and numerals; this class draws the date block
 * and AM/PM with lv_draw_label, so the canvas takes lv_draw_canvas_format().
 */
class HighFlyScreensaver : public ClockSaver<HighFlySim> {
  public:
    ScreensaverType type() const override {
        return ScreensaverType::HIGHFLY;
    }

  protected:
    std::optional<lv_color_format_t> canvas_format() const override {
        return lv_draw_canvas_format();
    }
    /// The date block and AM/PM, put back wherever `under` repainted beneath them.
    void draw_clock_text(const std::vector<DirtyRect>& under,
                         std::vector<DirtyRect>& dirty) override;
    void reset_clock_text() override;

  private:
    friend class HighFlyScreensaverTestAccess;

    SaverLabel date_line_;
    SaverLabel day_line_;
    SaverLabel meridiem_;
    ClockTextCache lines_{highfly_clock_lines, true};
    /// highfly_text_font() for font_lines_' date block and AM/PM, picked again when the lines
    /// change.
    ClockLines font_lines_;
    const lv_font_t* block_font_ = nullptr;
    const lv_font_t* meridiem_font_ = nullptr;
};

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
