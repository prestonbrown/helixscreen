// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "clock_widget.h"

#include "clock_model.h"
#include "core/subject.h"
#include "display_format.h"
#include "helix/ui/text_metrics.h"
#include "json_utils.h"
#include "locale_formats.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "subject_managed_panel.h"
#include "theme_manager.h"
#include "widget_subjects.h"

#if HELIX_ENABLE_SCREENSAVER
#include "platform_capabilities.h"
#include "screensaver.h"
#include "screensaver_clock.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <ctime>
#include <optional>
#include <string>

namespace helix {
void register_clock_widget() {
    register_widget_factory(
        "clock", [](const std::string& id) { return std::make_unique<ClockWidget>(id); });
    register_widget_subjects("clock", clock_model_init_subjects);
#if HELIX_ENABLE_SCREENSAVER
    register_clock_face_picker();
#endif
}
} // namespace helix

using namespace helix;

ClockWidget::ClockWidget(const std::string& instance_id)
    : PanelWidget(instance_id), size_subject_name_(instance_id + "_clock_size"),
      face_subject_name_(instance_id + "_clock_face"),
      short_subject_name_(instance_id + "_clock_short") {
    // Size mode: 0 compact (time only), 1 normal (time and date), 2 expanded, 3 large, 4 wide row.
    UI_MANAGED_SUBJECT_INT(size_subject_, 1, size_subject_name_.c_str(), subjects_);
    // 1 while a painted face shows instead of the text.
    UI_MANAGED_SUBJECT_INT(face_subject_, 0, face_subject_name_.c_str(), subjects_);
    // 1 while the box is too narrow for the AM/PM marker at the smallest time font.
    UI_MANAGED_SUBJECT_INT(short_subject_, 0, short_subject_name_.c_str(), subjects_);
    attr_storage_ = {"size_subject",     size_subject_name_, "face_subject",
                     face_subject_name_, "short_subject",    short_subject_name_};
    for (const auto& a : attr_storage_) {
        attrs_.push_back(a.c_str());
    }
    attrs_.push_back(nullptr);
}

void ClockWidget::set_config(const nlohmann::json& config) {
    config_ = config.is_object() ? config : nlohmann::json::object();
    face_ = parse_clock_face(json_util::safe_string(config_, "face"));
}

ClockWidget::~ClockWidget() {
    detach();
}

void ClockWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    clock_model_refresh();
    // A recycled instance gets a new tree: its face goes back on at the size it last had.
    apply_face();

    spdlog::debug("[ClockWidget] Attached");
}

void ClockWidget::detach() {
#if HELIX_ENABLE_SCREENSAVER
    picker_.hide();
    face_view_.hide();
#endif
    stop_ticking();

    if (widget_obj_) {
        widget_obj_ = nullptr;
    }
    parent_screen_ = nullptr;

    spdlog::debug("[ClockWidget] Detached");
}

void ClockWidget::on_activate() {
    active_ = true;
#if HELIX_ENABLE_SCREENSAVER
    // A face paints nothing while the display sleeps. Under a screensaver the active panel is
    // suspended, which deactivates this widget, so the saver's own measurement never counts
    // a tile's repaint.
    display_asleep_ = DisplaySleepListener::display_sleeping();
    sleep_listener_.listen([this](bool sleeping) { on_display_sleep(sleeping); });
#endif
    clock_model_refresh();
    apply_face();

    if (!ticking_) {
        clock_model_hold_ticking();
        ticking_ = true;
    }
}

void ClockWidget::stop_ticking() {
    if (ticking_) {
        clock_model_release_ticking();
        ticking_ = false;
    }
}

void ClockWidget::on_deactivate() {
    active_ = false;
    // Off screen a face paints nothing; it keeps its canvas for the way back.
    apply_face();
    stop_ticking();
}

namespace {

/// The widest the time ever renders in @p font, over every hour, so whether the
/// date fits does not change as the clock ticks.
int widest_time_px(const lv_font_t* font,
                   std::string (*format)(const struct tm*) = helix::display_format::format_time) {
    struct tm t {};
    t.tm_min = 58;
    int widest = 0;
    for (int hour = 0; hour < 24; ++hour) {
        t.tm_hour = hour;
        widest =
            std::max(widest, static_cast<int>(helix::ui::text_width(format(&t).c_str(), font)));
    }
    return widest;
}

/// The widest the date ever renders in @p font: every weekday against every
/// month, on a two-digit day.
int widest_date_px(const lv_font_t* font) {
    struct tm t {};
    t.tm_mday = 28;
    int widest = 0;
    for (int mon = 0; mon < 12; ++mon) {
        for (int wday = 0; wday < 7; ++wday) {
            t.tm_mon = mon;
            t.tm_wday = wday;
            widest = std::max(widest, static_cast<int>(helix::ui::text_width(
                                          helix::locale::format_localized_date(&t).c_str(), font)));
        }
    }
    return widest;
}

int line_height_px(const lv_font_t* font) {
    return font ? static_cast<int>(lv_font_get_line_height(font)) : 0;
}

} // namespace

namespace {

/// The widest the uptime ever renders in @p font: a multi-day count at its widest, and the
/// longest sub-day span.
int widest_uptime_px(const lv_font_t* font) {
    constexpr int kSecondsPerDay = 24 * 60 * 60;
    const std::string days = helix::display_format::format_uptime(999 * kSecondsPerDay + 23 * 3600);
    const std::string hours = helix::display_format::format_uptime(kSecondsPerDay - 1);
    return std::max(static_cast<int>(helix::ui::text_width(days.c_str(), font)),
                    static_cast<int>(helix::ui::text_width(hours.c_str(), font)));
}

} // namespace

bool ClockWidget::date_and_uptime_fit(int width_px) const {
    const lv_font_t* date_font = theme_manager_get_font("font_body");
    const lv_font_t* uptime_font = theme_manager_get_font("font_small");
    int chrome_w = 0;
    int gap = 0;
    if (widget_obj_) {
        if (const lv_obj_t* detail = lv_obj_find_by_name(widget_obj_, "clock_detail"))
            gap = static_cast<int>(lv_obj_get_style_pad_column(detail, LV_PART_MAIN));
        chrome_w = static_cast<int>(lv_obj_get_style_pad_left(widget_obj_, LV_PART_MAIN) +
                                    lv_obj_get_style_pad_right(widget_obj_, LV_PART_MAIN));
    }
    return width_px - chrome_w >= widest_date_px(date_font) + gap + widest_uptime_px(uptime_font);
}

bool ClockWidget::time_and_date_fit(int width_px, int height_px, bool with_uptime) const {
    const lv_font_t* time_font = theme_manager_get_font("font_heading");
    const lv_font_t* date_font = theme_manager_get_font("font_body");
    const lv_font_t* uptime_font = theme_manager_get_font("font_small");
    int chrome_w = 0;
    int chrome_h = 0;
    if (widget_obj_) {
        chrome_w = static_cast<int>(lv_obj_get_style_pad_left(widget_obj_, LV_PART_MAIN) +
                                    lv_obj_get_style_pad_right(widget_obj_, LV_PART_MAIN));
        chrome_h = static_cast<int>(lv_obj_get_style_pad_top(widget_obj_, LV_PART_MAIN) +
                                    lv_obj_get_style_pad_bottom(widget_obj_, LV_PART_MAIN) +
                                    lv_obj_get_style_pad_row(widget_obj_, LV_PART_MAIN));
    }
    int need_w = std::max(widest_time_px(time_font), widest_date_px(date_font));
    int need_h = line_height_px(time_font) + line_height_px(date_font);
    if (with_uptime) {
        need_w = std::max(need_w, widest_uptime_px(uptime_font));
        need_h += line_height_px(uptime_font);
    }
    return width_px - chrome_w >= need_w && height_px - chrome_h >= need_h;
}

void ClockWidget::on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
    // Determine size mode from physical pixels: 0=compact, 1=normal,
    // 2=expanded, 3=large, 4=wide row
    int mode;
    if (height_px < widget_size::h_tall()) {
        // A short box shows the date wherever the time and date measurably fit.
        // A box two columns wide that is too narrow for the uptime beside the date
        // stacks it under the date when the three lines fit its height.
        if (!time_and_date_fit(width_px, height_px))
            mode = 0;
        else if (date_and_uptime_fit(width_px))
            mode = 4; // uptime beside the date
        else if (width_px >= widget_size::w_normal() &&
                 time_and_date_fit(width_px, height_px, /*with_uptime=*/true))
            mode = 2; // uptime under the date
        else
            mode = 1;
    } else if (width_px >= widget_size::w_wide()) {
        mode = 3; // large: big time + date + uptime
    } else {
        mode = 2; // expanded: time + date + uptime
    }

    lv_subject_set_int(&size_subject_, mode);

    // Apply fonts scaled to widget size
    if (!widget_obj_)
        return;

    const lv_font_t* time_font = nullptr;
    const lv_font_t* date_font = nullptr;
    bool short_time = false;

    if (mode == 3) {
        time_font = theme_manager_get_font("font_xl");
        date_font = theme_manager_get_font("font_heading");
    } else if (mode == 0) {
        // The largest font the time fits on one line in, with its AM/PM marker
        // when any font holds it, else without; the smallest when nothing fits.
        const int time_w =
            width_px - static_cast<int>(lv_obj_get_style_pad_left(widget_obj_, LV_PART_MAIN) +
                                        lv_obj_get_style_pad_right(widget_obj_, LV_PART_MAIN));
        constexpr const char* kCompactTimeFonts[] = {"font_body", "font_small", "font_xs"};
        short_time = true;
        for (const bool with_period : {true, false}) {
            for (const char* token : kCompactTimeFonts) {
                const lv_font_t* f = theme_manager_get_font(token);
                const int need = with_period
                                     ? widest_time_px(f)
                                     : widest_time_px(f, helix::display_format::format_time_short);
                if (f && need <= time_w) {
                    time_font = f;
                    short_time = !with_period;
                    break;
                }
            }
            if (time_font)
                break;
        }
        if (!time_font)
            time_font = theme_manager_get_font(kCompactTimeFonts[2]);
        date_font = theme_manager_get_font("font_body");
    } else {
        time_font = theme_manager_get_font("font_heading");
        date_font = theme_manager_get_font("font_body");
    }

    lv_subject_set_int(&short_subject_, short_time ? 1 : 0);
    for (const char* name : {"clock_time", "clock_time_short"}) {
        auto* time_label = lv_obj_find_by_name(widget_obj_, name);
        if (time_label && time_font) {
            lv_obj_set_style_text_font(time_label, time_font, 0);
        }
    }

    auto* date_label = lv_obj_find_by_name(widget_obj_, "clock_date");
    if (date_label && date_font) {
        lv_obj_set_style_text_font(date_label, date_font, 0);
    }

    spdlog::trace("[ClockWidget] Size changed: {}x{} -> mode {}", colspan, rowspan, mode);
    apply_face();
}

bool ClockWidget::has_edit_configure() const {
#if HELIX_ENABLE_SCREENSAVER
    return true;
#else
    return false;
#endif
}

bool ClockWidget::on_edit_configure() {
#if HELIX_ENABLE_SCREENSAVER
    picker_.show_for(
        parent_screen_, widget_obj_, face_,
        [this](ClockFace f) {
            ClockCanvasSize canvas;
            return face_on_tile(f, canvas) == f;
        },
        [this](ClockFace f) { select_face(f); });
#endif
    return false; // no rebuild: the face is applied in place
}

void ClockWidget::select_face(ClockFace face) {
    face_ = face;
    config_["face"] = clock_face_id(face);
    save_widget_config(config_);
    apply_face();
    spdlog::info("[ClockWidget] {} face now {}", id(), clock_face_id(face));
}

void ClockWidget::on_display_sleep(bool sleeping) {
#if HELIX_ENABLE_SCREENSAVER
    display_asleep_ = sleeping;
    apply_face();
#else
    (void)sleeping;
#endif
}

#if HELIX_ENABLE_SCREENSAVER
ClockFace ClockWidget::face_on_tile(ClockFace face, ClockCanvasSize& canvas) const {
    canvas = {};
    const lv_obj_t* root = widget_obj_.get();
    if (root == nullptr || !has_granted_size()) {
        return ClockFace::TEXT;
    }
    // The face fills the tile inside its padding, within the board's memory budget.
    const int32_t w =
        granted_width_px() - static_cast<int32_t>(lv_obj_get_style_pad_left(root, LV_PART_MAIN) +
                                                  lv_obj_get_style_pad_right(root, LV_PART_MAIN));
    const int32_t h =
        granted_height_px() - static_cast<int32_t>(lv_obj_get_style_pad_top(root, LV_PART_MAIN) +
                                                   lv_obj_get_style_pad_bottom(root, LV_PART_MAIN));
    canvas = clock_face_canvas(face, w, h,
                               clock_face_area_budget_px(PlatformCapabilities::cached().tier));
    return clock_face_shown(face, canvas.w, canvas.h);
}
#endif

void ClockWidget::apply_face() {
#if HELIX_ENABLE_SCREENSAVER
    lv_obj_t* root = widget_obj_.get();
    if (!active_ || display_asleep_) {
        // Hidden, a face keeps its canvas and paints nothing; one never built waits until seen.
        face_view_.pause();
        return;
    }
    ClockCanvasSize canvas{};
    const ClockFace shown = face_on_tile(face_, canvas);
    if (shown == ClockFace::TEXT) {
        face_view_.hide();
        lv_subject_set_int(&face_subject_, 0);
        return;
    }
    // The face sits on the home card: its surround is the card's color, in either theme.
    const lv_color_t card = theme_manager_get_color("card_bg");
    const ui::Rgb backdrop{card.red, card.green, card.blue};
    lv_obj_t* built = face_view_.canvas_obj();
    if (face_view_.face() == shown && built != nullptr && lv_obj_get_parent(built) == root &&
        face_view_.width() == canvas.w && face_view_.height() == canvas.h &&
        face_view_.backdrop() == backdrop) {
        face_view_.resume(ui::saver_clock_now());
        return;
    }
    const ClockFaceTempo tempo = clock_face_tempo(
        shown, ScreensaverManager::instance().standing_here(clock_face_saver(shown)),
        PlatformCapabilities::cached().cpu_cores);
    const bool shows =
        face_view_.show(root, shown, canvas.w, canvas.h, tempo, ui::saver_clock_now(), backdrop);
    lv_subject_set_int(&face_subject_, shows ? 1 : 0);
#endif
}
