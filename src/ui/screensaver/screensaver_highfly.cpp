// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_highfly.h"

#include "screensaver_print_colors.h"
#include "theme_manager.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace helix::ui {

namespace {

/// The date block and AM/PM: the numerals' pale blue-white.
constexpr Rgb TEXT_COLOR{226, 238, 250};
/// Their soft shadow, the numerals' deep blue.
constexpr Rgb kTextHalo{4, 26, 54};
constexpr lv_opa_t kTextHaloOpa = LV_OPA_90;

/// Faces the date block may take: the breakpoint fonts a clock line uses, and between them the
/// regular faces every build links, so the block fills a box the breakpoint steps would leave
/// a size short.
constexpr const char* kTextFontTokens[] = {"font_heading", "font_body", "font_small", "font_xs"};
constexpr const char* kTextFaces[] = {"noto_sans_24", "noto_sans_20", "noto_sans_18",
                                      "noto_sans_16", "noto_sans_14", "noto_sans_12",
                                      "noto_sans_10"};

} // namespace

const lv_font_t* highfly_text_font(std::initializer_list<HighflyTextLine> lines) {
    std::vector<const lv_font_t*> fonts;
    for (const char* token : kTextFontTokens) {
        fonts.push_back(theme_manager_get_font(token));
    }
    for (const char* face : kTextFaces) {
        fonts.push_back(lv_xml_get_font_silent(nullptr, face));
    }
    fonts.erase(std::remove(fonts.begin(), fonts.end(), nullptr), fonts.end());
    if (fonts.empty()) {
        return nullptr;
    }
    std::stable_sort(fonts.begin(), fonts.end(), [](const lv_font_t* a, const lv_font_t* b) {
        return theme_manager_get_font_height(a) > theme_manager_get_font_height(b);
    });
    for (const lv_font_t* font : fonts) {
        const bool fits = std::all_of(lines.begin(), lines.end(), [font](const HighflyTextLine& l) {
            return l.text.empty() || clock_text_fits(font, l.text.c_str(), l.box.x2 - l.box.x1 + 1,
                                                     l.box.y2 - l.box.y1 + 1);
        });
        if (fits) {
            return font;
        }
    }
    return fonts.back();
}

ClockLines highfly_clock_lines(const ClockReading& reading) {
    const int32_t minute_of_day = reading.time.hour_of_day * 60 + reading.time.minute;
    ClockLines lines;
    if (*highfly_word(reading) != '\0') {
        lines.first = clock_minute_text(minute_of_day);
        lines.second = std::move(clock_date_text(reading.date).weekday);
        return lines;
    }
    if (!highfly_counts_down(reading)) {
        return clock_lines(reading);
    }
    lines.first = std::move(clock_print_text(reading).eta);
    lines.second = clock_minute_text(minute_of_day);
    return lines;
}

void HighFlyScreensaver::draw_clock_text(const std::vector<DirtyRect>& under,
                                         std::vector<DirtyRect>& dirty) {
    if (under.empty() && !date_line_.box().empty()) {
        // Nothing beneath the text was repainted, so a changed line waits for the next frame
        // that repaints the clock rather than drawing over the old one.
        return;
    }
    const ClockLines& lines = lines_.get(clock_reading());
    const HighFlyClockLayout& layout = sim_.clock_layout();
    const Rgb color = print_state_color(clock_reading().mode, TEXT_COLOR);
    // Keyed on the lines alone: drift moves the line boxes but never resizes them, and a run
    // keeps one screen size (start() resets the cache), so only new text can change a face.
    if (block_font_ == nullptr ||
        !(lines.first == font_lines_.first && lines.second == font_lines_.second &&
          lines.meridiem == font_lines_.meridiem)) {
        font_lines_ = lines;
        block_font_ =
            highfly_text_font({{lines.first, layout.date_line}, {lines.second, layout.day_line}});
        meridiem_font_ = highfly_text_font({{lines.meridiem, layout.meridiem}});
    }
    // Every box sits inside the clock bounds, which the sim repaints before the text changes.
    date_line_.draw(canvas(), lines.first, layout.date_line, color, LV_OPA_COVER,
                    LV_TEXT_ALIGN_LEFT, under, dirty, block_font_);
    day_line_.draw(canvas(), lines.second, layout.day_line, color, LV_OPA_COVER, LV_TEXT_ALIGN_LEFT,
                   under, dirty, block_font_);
    meridiem_.draw(canvas(), lines.meridiem, layout.meridiem, color, LV_OPA_COVER,
                   LV_TEXT_ALIGN_LEFT, under, dirty, meridiem_font_);
}

void HighFlyScreensaver::reset_clock_text() {
    lines_.reset();
    block_font_ = nullptr;
    meridiem_font_ = nullptr;
    date_line_.reset();
    day_line_.reset();
    meridiem_.reset();
    const SaverLabelHalo halo{kTextHalo, kTextHaloOpa, sim_.clock_layout().text_halo};
    date_line_.set_halo(halo);
    day_line_.set_halo(halo);
    meridiem_.set_halo(halo);
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
