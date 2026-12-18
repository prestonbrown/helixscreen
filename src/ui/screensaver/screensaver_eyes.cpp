// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_eyes.h"

#include "screensaver_print_colors.h"

#include <spdlog/spdlog.h>

#include <string>
#include <tuple>
#include <utility>

namespace helix::ui {

namespace {

/// The clock is a soft grey-lilac, dimmed further by its opacity, so the eyes stay the subject.
constexpr Rgb kClockColor{176, 178, 204};
constexpr lv_opa_t kTimeOpa = LV_OPA_70;
constexpr lv_opa_t kLineOpa = LV_OPA_60;
/// Share of the clock's box the time takes, from the top; the line below takes the rest.
constexpr float kTimeShare = 0.56f;

/// The time's and the line's boxes inside the clock's `box`.
std::pair<DirtyRect, DirtyRect> clock_rows(const DirtyRect& box) {
    const int32_t h = box.y2 - box.y1 + 1;
    const int32_t split = box.y1 + static_cast<int32_t>(static_cast<float>(h) * kTimeShare);
    return {{box.x1, box.y1, box.x2, split - 1}, {box.x1, split, box.x2, box.y2}};
}

} // namespace

ClockLines eyes_clock_lines(const ClockReading& reading) {
    ClockLines lines;
    lines.first = clock_minute_text(reading.time.hour_of_day * 60 + reading.time.minute);
    if (reading.mode == ClockMode::CLOCK) {
        lines.second = std::move(clock_date_text(reading.date).date);
        return lines;
    }
    ClockPrintText print = clock_print_text(reading);
    lines.second = std::move(print.eta);
    if (!print.left.empty()) {
        lines.second.append(" · ").append(print.left);
    }
    return lines;
}

void EyesScreensaver::on_frame(uint32_t dt_ms, std::vector<DirtyRect>& dirty) {
    const uint32_t swaps = sim_.swaps();
    sim_.set_mood(eyes_mood_for(clock_reading().mode));
    ClockSaver<EyesSim>::on_frame(dt_ms, dirty);
    if (sim_.swaps() != swaps) {
        spdlog::debug("[Screensaver] Eyes style: {}, clock in corner {}",
                      kEyesStyles[sim_.style()].name, static_cast<int>(sim_.clock_corner()));
    }
}

void EyesScreensaver::draw_clock_text(const std::vector<DirtyRect>& under,
                                      std::vector<DirtyRect>& dirty) {
    const ClockLines& lines = lines_.get(clock_reading());
    const DirtyRect box = sim_.clock_box();
    const auto [time_box, line_box] = clock_rows(box);
    const int32_t width = box.x2 - box.x1 + 1;
    // The box keeps its size from corner to corner, so only new text or a new screen changes a
    // face.
    if (time_font_ == nullptr ||
        !(lines.first == font_lines_.first && lines.second == font_lines_.second) ||
        width != font_box_.x2 - font_box_.x1 + 1 ||
        box.y2 - box.y1 != font_box_.y2 - font_box_.y1) {
        font_lines_ = lines;
        font_box_ = box;
        time_font_ = clock_font_fitting(time_box.y2 - time_box.y1 + 1, width, lines.first.c_str());
        line_font_ = clock_font_fitting(line_box.y2 - line_box.y1 + 1, width, lines.second.c_str());
    }
    const lv_text_align_t align =
        eyes_corner_right(sim_.clock_corner()) ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT;
    const Rgb color = print_state_color(clock_reading().mode, kClockColor);

    // New text in the same place comes off the old by putting the scene back under it; a moved
    // clock's old box is one the sim has already repainted.
    for (auto [label, text, row, font, opa] :
         {std::tuple{&time_, &lines.first, time_box, time_font_, kTimeOpa},
          std::tuple{&line_, &lines.second, line_box, line_font_, kLineOpa}}) {
        if (*text != label->text() && row == label->box()) {
            FrameTarget frame = canvas().frame();
            sim_.restore(frame, label->box(), dirty);
        }
        label->draw(canvas(), *text, row, color, opa, align, under, dirty, font);
    }
}

void EyesScreensaver::reset_clock_text() {
    lines_.reset();
    font_lines_ = {};
    font_box_ = {};
    time_font_ = nullptr;
    line_font_ = nullptr;
    time_.reset();
    line_.reset();
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
