// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_clock.h"

#include "display_format.h"
#include "display_settings_manager.h"
#include "format_utils.h"
#include "helix/ui/text_metrics.h"
#include "locale_formats.h"
#include "lvgl.h"
#include "printer_state.h"
#include "screensaver_motion.h"
#include "theme_manager.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <ctime>
#include <iterator>
#include <utility>

namespace helix::ui {

namespace {

/// Breakpoint fonts a clock line may use, largest first.
constexpr const char* kClockFonts[] = {"font_heading", "font_body", "font_small", "font_xs"};
/// The same, led by the bold display face clock digits use.
constexpr const char* kClockDisplayFonts[] = {"font_xl", "font_heading", "font_body", "font_small",
                                              "font_xs"};

/// A local struct tm at `minute_of_day` today, for the app's time formatters.
struct tm tm_at_minute(int32_t minute_of_day) {
    const time_t now = time(nullptr);
    struct tm tm_info {};
    localtime_r(&now, &tm_info);
    tm_info.tm_hour = minute_of_day / 60;
    tm_info.tm_min = minute_of_day % 60;
    tm_info.tm_sec = 0;
    return tm_info;
}

} // namespace

ClockInput saver_clock_now() {
    const time_t now = time(nullptr);
    struct tm tm_info {};
    localtime_r(&now, &tm_info);
    ClockInput in;
    in.seconds_of_day = tm_info.tm_hour * 3600 + tm_info.tm_min * 60 + tm_info.tm_sec;
    in.use_24h = DisplaySettingsManager::instance().get_time_format() == TimeFormat::HOUR_24;
    in.date.year = tm_info.tm_year + 1900;
    in.date.month = static_cast<uint8_t>(tm_info.tm_mon + 1);
    in.date.day = static_cast<uint8_t>(tm_info.tm_mday);
    in.date.weekday = static_cast<uint8_t>(tm_info.tm_wday);
    return in;
}

ClockPrintPhase clock_print_phase(PrintState state, PrintOutcome outcome) {
    switch (state) {
    case PrintState::Preparing:
        return ClockPrintPhase::PREPARING;
    case PrintState::Printing:
        return ClockPrintPhase::PRINTING;
    case PrintState::Paused:
        return ClockPrintPhase::PAUSED;
    case PrintState::Complete:
        return ClockPrintPhase::COMPLETE;
    case PrintState::Cancelled:
        return ClockPrintPhase::CANCELLED;
    case PrintState::Error:
        return ClockPrintPhase::FAILED;
    case PrintState::Idle:
        break;
    }
    switch (outcome) {
    case PrintOutcome::COMPLETE:
        return ClockPrintPhase::COMPLETE;
    case PrintOutcome::CANCELLED:
        return ClockPrintPhase::CANCELLED;
    case PrintOutcome::ERROR:
        return ClockPrintPhase::FAILED;
    case PrintOutcome::NONE:
        break;
    }
    return ClockPrintPhase::NONE;
}

std::string clock_minute_text(int32_t minute_of_day) {
    const struct tm tm_info = tm_at_minute(screensaver::wrap_index(minute_of_day, 1440));
    return display_format::format_time(&tm_info);
}

ClockPrintText clock_print_text(const ClockReading& reading) {
    ClockPrintText text;
    const auto left = [&reading] {
        return fmt::format(fmt::runtime(lv_tr("{} left")),
                           helix::format::duration(reading.countdown_s));
    };
    switch (reading.mode) {
    case ClockMode::PROGRESS:
        text.eta = fmt::format("{}%", reading.progress_pct);
        break;
    case ClockMode::COUNTDOWN:
        text.eta = fmt::format(fmt::runtime(lv_tr("ETA {}")),
                               clock_minute_text(reading.eta_minute_of_day));
        text.left = left();
        break;
    case ClockMode::PAUSED:
        text.eta = lv_tr("PAUSED");
        if (reading.has_countdown) {
            text.left = left();
        }
        break;
    case ClockMode::DONE:
        text.eta = lv_tr("DONE");
        break;
    case ClockMode::FAILED:
        text.eta = lv_tr("FAILED");
        break;
    case ClockMode::CANCELLED:
        text.eta = lv_tr("CANCELED");
        break;
    case ClockMode::CLOCK:
        break;
    }
    return text;
}

ClockDateText clock_date_text(const ClockDate& date) {
    struct tm tm_info {};
    tm_info.tm_year = date.year - 1900;
    tm_info.tm_mon = date.month - 1;
    tm_info.tm_mday = date.day;
    tm_info.tm_wday = date.weekday;
    return {locale::format_localized_long_date(&tm_info),
            locale::format_localized_weekday(&tm_info)};
}

bool clock_text_same(const ClockReading& a, const ClockReading& b) {
    return a.mode == b.mode && a.countdown_s == b.countdown_s &&
           (a.mode != ClockMode::PROGRESS || a.progress_pct == b.progress_pct) &&
           a.eta_minute_of_day == b.eta_minute_of_day && a.use_24h == b.use_24h &&
           a.time.meridiem == b.time.meridiem && a.date.year == b.date.year &&
           a.date.month == b.date.month && a.date.day == b.date.day &&
           a.date.weekday == b.date.weekday;
}

ClockLines clock_lines(const ClockReading& reading) {
    ClockLines lines;
    if (reading.mode != ClockMode::CLOCK) {
        ClockPrintText print = clock_print_text(reading);
        lines.first = std::move(print.eta);
        lines.second = std::move(print.left);
    } else {
        ClockDateText date = clock_date_text(reading.date);
        lines.first = std::move(date.date);
        lines.second = std::move(date.weekday);
    }
    lines.meridiem = clock_meridiem_text(reading.time.meridiem);
    return lines;
}

const ClockLines& ClockTextCache::get(const ClockReading& reading) {
    const bool minute_moved =
        by_minute_ && (reading.time.hour_of_day != built_for_.time.hour_of_day ||
                       reading.time.minute != built_for_.time.minute);
    if (!built_ || minute_moved || !clock_text_same(reading, built_for_)) {
        lines_ = build_(reading);
        built_for_ = reading;
        built_ = true;
    }
    return lines_;
}

void ClockTextCache::reset() {
    std::string().swap(lines_.first);
    std::string().swap(lines_.second);
    std::string().swap(lines_.meridiem);
    built_for_ = ClockReading{};
    built_ = false;
}

std::string clock_meridiem_text(ClockMeridiem meridiem) {
    if (meridiem == ClockMeridiem::NONE) {
        return {};
    }
    // The C library's AM/PM, which is what format_time() shows elsewhere in the app.
    struct tm tm_info = tm_at_minute(meridiem == ClockMeridiem::AM ? 0 : 12 * 60);
    char buf[16] = {};
    strftime(buf, sizeof(buf), "%p", &tm_info);
    return buf;
}

const lv_font_t* clock_font_fitting(int32_t height, int32_t width, const char* text, bool display) {
    const lv_font_t* chosen = nullptr;
    const auto fonts = display ? std::begin(kClockDisplayFonts) : std::begin(kClockFonts);
    const auto end = display ? std::end(kClockDisplayFonts) : std::end(kClockFonts);
    for (auto it = fonts; it != end; ++it) {
        const char* token = *it;
        const lv_font_t* font = theme_manager_get_font(token);
        if (font == nullptr) {
            continue;
        }
        chosen = font;
        if (theme_manager_get_font_height(font) > height) {
            continue;
        }
        if (text != nullptr && width > 0) {
            lv_point_t size{};
            lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (size.x > width) {
                continue;
            }
        }
        break;
    }
    return chosen;
}

bool SaverLabel::needs_draw(const std::string& text, const DirtyRect& box,
                            const std::vector<DirtyRect>& under) const {
    const int32_t reach = std::max<int32_t>(0, halo_.radius);
    const DirtyRect outer{box.x1 - reach, box.y1 - reach, box.x2 + reach, box.y2 + reach};
    const bool covered = std::any_of(under.begin(), under.end(),
                                     [&outer](const DirtyRect& r) { return r.intersects(outer); });
    return text != text_ || !(box == box_) || covered;
}

bool clock_text_fits(const lv_font_t* font, const char* text, int32_t width, int32_t height) {
    return font != nullptr && text != nullptr && theme_manager_get_font_height(font) <= height &&
           helix::ui::text_width(text, font) <= width;
}

bool SaverLabel::draw(SaverCanvas& canvas, const std::string& text, const DirtyRect& box, Rgb color,
                      lv_opa_t opa, lv_text_align_t align, const std::vector<DirtyRect>& under,
                      std::vector<DirtyRect>& dirty, const lv_font_t* font) {
    if (!needs_draw(text, box, under) && font == font_) {
        return false;
    }
    text_ = text;
    box_ = box;
    font_ = font;
    if (text.empty() || box.empty()) {
        return false;
    }

    if (font == nullptr) {
        font = clock_font_fitting(box.y2 - box.y1 + 1, box.x2 - box.x1 + 1, text_.c_str());
    }
    if (font == nullptr) {
        return false;
    }
    lv_layer_t layer;
    canvas.begin_layer(&layer);
    lv_draw_label_dsc_t label;
    lv_draw_label_dsc_init(&label);
    label.font = font;
    label.color = lv_color_make(color.r, color.g, color.b);
    label.opa = opa;
    label.align = align;
    label.text = text_.c_str();
    label.text_local = 1;
    // A line too wide for the smallest font runs on rather than wrapping into the next line.
    label.flag = LV_TEXT_FLAG_EXPAND;
    const int32_t font_h = theme_manager_get_font_height(font);
    const int32_t top = box.y1 + std::max(0, (box.y2 - box.y1 + 1 - font_h) / 2);
    const int32_t pad = std::max<int32_t>(0, halo_.radius);
    const DirtyRect painted{box.x1 - pad, box.y1 - pad, box.x2 + pad, box.y2 + pad};
    canvas.mark_dirty(painted.x1, painted.y1, painted.x2, painted.y2);
    // The repaint reaches only `painted`, so a line that runs on past the box is cut there
    // rather than left behind where the next repaint cannot clear it.
    const lv_area_t clip{
        std::max(layer._clip_area.x1, painted.x1), std::max(layer._clip_area.y1, painted.y1),
        std::min(layer._clip_area.x2, painted.x2), std::min(layer._clip_area.y2, painted.y2)};
    layer._clip_area = clip;
    layer.phy_clip_area = clip;
    if (pad > 0 && halo_.opa > 0) {
        // The text smeared round a ring and a half ring at low opacity reads as a soft shadow.
        lv_draw_label_dsc_t shade = label;
        shade.color = lv_color_make(halo_.color.r, halo_.color.g, halo_.color.b);
        shade.opa = static_cast<lv_opa_t>(std::max(1, halo_.opa / 12));
        constexpr int32_t RING[8][2] = {{2, 0}, {-2, 0}, {0, 2},  {0, -2},
                                        {1, 1}, {-1, 1}, {1, -1}, {-1, -1}};
        for (const int32_t step : {pad, std::max<int32_t>(1, pad / 2)}) {
            for (const auto& d : RING) {
                const int32_t ox = d[0] * step / 2;
                const int32_t oy = d[1] * step / 2;
                lv_area_t at{box.x1 + ox, top + oy, box.x2 + ox, box.y2 + oy};
                lv_draw_label(&layer, &shade, &at);
            }
        }
    }
    lv_area_t area{box.x1, top, box.x2, box.y2};
    lv_draw_label(&layer, &label, &area);
    canvas.finish_layer(&layer);
    dirty.push_back(painted);
    return true;
}

void SaverLabel::reset() {
    text_.clear();
    box_ = {};
    font_ = nullptr;
}

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
