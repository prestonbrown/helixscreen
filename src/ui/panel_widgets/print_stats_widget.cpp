// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_stats_widget.h"

#include "ui_event_safety.h"
#include "ui_next_tick.h"
#include "ui_panel_history_dashboard.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "locale_formats.h"
#include "lvgl.h"
#include "observe_language.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "print_activity.h"
#include "src/ui/panel_widgets/content_chrome.h"
#include "src/ui/panel_widgets/print_stats_model.h"
#include "system/subject_registry.h"
#include "text_measure.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <ctime>
#include <string>

using helix::ui::measure_text_px;

namespace {

using helix::line_px;

/// The Strip's short label: "/wk" for this week's figure, the label itself otherwise.
std::string strip_short_label(helix::PrintStatsContent content, const std::string& label) {
    return content == helix::PrintStatsContent::Activity ? std::string(lv_tr("/wk")) : label;
}

/// The minimum content box each rung draws in. Mirrors panel_widget_print_stats.xml:
/// the root's gap is space_xxs between rows, space_xs between the hero and the bars
/// when they sit side by side, and space_xs between bars. The hero is budgeted at a
/// fixed worst-case sample so the rung holds while the hours change. The support line
/// is not budgeted here: the decision measures it as it would draw and drops it to a
/// shorter level when it does not fit.
helix::RungNeeds measure_needs(const helix::ContentChrome& chrome) {
    using helix::rung_box;
    const lv_font_t* heading = theme_manager_get_font("font_heading");
    const lv_font_t* small = theme_manager_get_font("font_small");
    const lv_font_t* xs = theme_manager_get_font("font_xs");
    const int row_gap = theme_manager_get_spacing("space_xxs");
    const int col_gap = theme_manager_get_spacing("space_xs");
    const int heading_h = line_px(heading);
    const int small_h = line_px(small);

    const int hero_w = measure_text_px(helix::format_print_hours(888.0).c_str(), heading);
    const int label_w = measure_text_px(lv_tr("this week"), small);
    const int text_w = std::max(hero_w, label_w);
    const int hero_block_h = heading_h + small_h;
    const int bar_w = col_gap;
    const int bars_w = helix::kActivityDays * bar_w + (helix::kActivityDays - 1) * col_gap;
    // Bars shorter than a heading line stop reading as a chart; the baseline is 1px.
    const int bars_h = heading_h + 1;

    helix::RungNeeds needs;
    // The hero and its label share one line; the label ellipsizes, so only its first
    // letters are budgeted.
    const int label_min_w = measure_text_px("th…", small);
    needs.strip = rung_box(hero_w + col_gap + label_min_w, heading_h);
    needs.cell = rung_box(text_w, hero_block_h);
    needs.wide =
        rung_box(text_w + col_gap + bars_w, std::max(hero_block_h, bars_h) + row_gap + small_h);
    // Full is a size class as well as a content fit: a 2x1 tile can hold the content,
    // but the rung is for 2x2 and up.
    needs.full =
        rung_box(std::max({text_w, bars_w, helix::widget_size::w_normal() - chrome.w}),
                 std::max(hero_block_h + row_gap + bars_h + line_px(xs) + row_gap + small_h,
                          helix::widget_size::h_tall() - chrome.h));
    return needs;
}

} // namespace

namespace helix {

void register_print_stats_widget() {
    register_widget_factory("print_stats", [](const std::string& instance_id) {
        return std::make_unique<PrintStatsWidget>(instance_id);
    });
    lv_xml_register_event_cb(nullptr, "print_stats_clicked_cb",
                             PrintStatsWidget::print_stats_clicked_cb);
}

PrintStatsWidget::PrintStatsWidget(const std::string& instance_id) : PanelWidget(instance_id) {
    auto& own = instance_subjects();
    subj_.rung = own.add_int("rung", static_cast<int>(SizeRung::Cell));
    subj_.content = own.add_int("content", static_cast<int>(PrintStatsContent::Loading));
    subj_.support = own.add_int("support", static_cast<int>(PrintStatsSupport::None));
    subj_.show_bars = own.add_int("show_bars", 0);
    subj_.show_day_labels = own.add_int("show_day_labels", 0);
    subj_.side_by_side = own.add_int("side_by_side", 0);
    subj_.strip_text =
        own.add_int("strip_text", static_cast<int>(PrintStatsStripText::HeadingWeek));
    subj_.hero = own.add_string("hero", 24, "--");
    subj_.hero_label = own.add_string("hero_label", 96, "");
    subj_.support_text = own.add_string("support_text", 160, "");
    for (int i = 0; i < kActivityDays; ++i) {
        const std::string n = std::to_string(i);
        subj_.day[i] = own.add_int(("day_" + n).c_str(), 0);
        subj_.day_label[i] = own.add_string(("day_label_" + n).c_str(), 16, "");
    }
}

PrintStatsWidget::~PrintStatsWidget() {
    detach();
}

PrintStatsTileVerdict PrintStatsWidget::decide(int width_px, int height_px,
                                               PrintStatsContent content, bool lifetime_known,
                                               const std::string& hero,
                                               const std::string& label) const {
    // The root's padding, as panel_widget_print_stats.xml sets it. The needs and the
    // support line's height count the gap above the support line.
    const ContentChrome chrome = content_padding_or_estimate(root(), "space_sm", "space_xxs");
    const lv_font_t* small = theme_manager_get_font("font_small");
    PrintStatsTileLayoutInput li;
    li.content_w = width_px - chrome.w;
    li.content_h = height_px - chrome.h;
    li.content = content;
    li.lifetime_known = lifetime_known;
    li.needs = measure_needs(chrome);
    if (lifetime_known) {
        li.count_line_w = measure_text_px(count_line().c_str(), small);
        li.full_line_w = measure_text_px(full_line().c_str(), small);
    }
    li.support_line_h = line_px(small) + theme_manager_get_spacing("space_xxs");
    // The Strip line in each font pair, the full label then the short one. The hero is
    // hidden when there is no history, and so is its gap.
    const lv_font_t* heading = theme_manager_get_font("font_heading");
    const lv_font_t* body = theme_manager_get_font("font_body");
    const lv_font_t* xs = theme_manager_get_font("font_xs");
    const lv_font_t* hero_fonts[] = {heading, body, body, small};
    const lv_font_t* label_fonts[] = {small, small, xs, xs};
    const bool hero_shown = content != PrintStatsContent::NoHistory;
    const std::string short_label = strip_short_label(content, label);
    const int col_gap = theme_manager_get_spacing("space_xs");
    for (int i = 0; i < kPrintStatsStripTexts; ++i) {
        const int pair = i % 4;
        const std::string& text = i < 4 ? label : short_label;
        const int hero_w =
            hero_shown ? measure_text_px(hero.c_str(), hero_fonts[pair]) + col_gap : 0;
        li.strip_line_w[i] = hero_w + measure_text_px(text.c_str(), label_fonts[pair]);
    }
    const auto& n = li.needs;
    spdlog::trace("[PrintStatsWidget] box {}x{} chrome {}x{} needs s{}x{} c{}x{} w{}x{} f{}x{} "
                  "content={}",
                  width_px, height_px, chrome.w, chrome.h, n.strip.w, n.strip.h, n.cell.w, n.cell.h,
                  n.wide.w, n.wide.h, n.full.w, n.full.h, static_cast<int>(content));
    return decide_print_stats_tile_layout(li);
}

std::string PrintStatsWidget::count_line() const {
    const PrintHistoryTotals* totals = print_stats_model::lifetime_totals();
    return totals ? format_print_count(totals->total_jobs) : std::string();
}

std::string PrintStatsWidget::full_line() const {
    const PrintHistoryTotals* totals = print_stats_model::lifetime_totals();
    return totals ? format_lifetime_line(*totals, true) : std::string();
}

void PrintStatsWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    widget_obj_ = widget_obj;
    parent_screen_ = parent_screen;

    install_delete_hook(widget_obj_);

    // Nothing is fetched here; data loading waits for on_activate(), which runs
    // when the tile's page becomes visible.
    if (!holds_totals_) {
        holds_totals_ = true;
        print_stats_model::hold();
    }
    const auto token = lifetime_.token();
    totals_listener_ = [this, token]() {
        if (token.expired())
            return;
        refresh();
    };
    print_stats_model::add_listener(&totals_listener_);

    if (auto* hm = get_print_history_manager()) {
        history_observer_ = [this, token]() {
            if (token.expired())
                return;
            // A finished print changes the server totals too, so re-ask.
            print_stats_model::fetch_lifetime_totals();
            refresh();
        };
        hm->add_observer(&history_observer_);
    }

    language_observer_ =
        helix::ui::observe_language_change(this, [](PrintStatsWidget* self) { self->refresh(); });

    // Instances are recycled across rebuilds and the size callback may not follow.
    refresh();
    spdlog::debug("[PrintStatsWidget] Attached");
}

void PrintStatsWidget::on_activate() {
    // Instances are recycled across grid rebuilds, so this runs again on every
    // activation: the totals request is the only thing that re-seeds the lifetime
    // figures once the last copy let them go (attach() cannot, see above). Copies
    // activated together send one request.
    print_stats_model::fetch_lifetime_totals();

    auto* hm = get_print_history_manager();
    if (!hm)
        return;

    if (hm->is_loaded(helix::HistoryScope::RECENT)) {
        refresh();
    }

    // The seven bars reach back to the oldest local midnight, whether or not the
    // cache is already populated: a startup slice that stops short of that
    // undercounts on a busy printer. Deferred to next tick so it runs outside any
    // ScopedFreeze. ensure_covers_since(), not fetch(): fetch() means "the cached
    // list is wrong", so asking it for a populate while a request is already out
    // queues a second identical one.
    helix::ui::run_next_tick(lifetime_.token(), []() {
        if (auto* history = get_print_history_manager()) {
            history->ensure_covers_since(local_day_starts(std::time(nullptr))[0]);
        }
    });
}

void PrintStatsWidget::detach() {
    lifetime_.invalidate();
    print_stats_model::remove_listener(&totals_listener_);
    totals_listener_ = nullptr;
    if (holds_totals_) {
        holds_totals_ = false;
        print_stats_model::release();
    }
    if (auto* hm = get_print_history_manager()) {
        hm->remove_observer(&history_observer_);
    }
    history_observer_ = nullptr;
    language_observer_.reset();

    uninstall_delete_hook();

    widget_obj_ = nullptr;
    parent_screen_ = nullptr;

    spdlog::debug("[PrintStatsWidget] Detached");
}

void PrintStatsWidget::on_hooked_root_deleted() {
    // Runs inside LVGL's delete event: drop pointers and expire the guard only.
    //
    // refresh() publishes through this copy's subjects rather than into the tile tree,
    // so a drained totals notification is harmless on its own. What is not harmless is
    // widget_obj_ outliving the object it names: a later detach() would call
    // lv_obj_set_user_data() on freed memory.
    lifetime_.invalidate();
    widget_obj_ = nullptr;
    parent_screen_ = nullptr;
}

void PrintStatsWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int width_px,
                                       int height_px) {
    granted_w_ = width_px;
    granted_h_ = height_px;
    refresh();
}

bool PrintStatsWidget::fits_at(int width_px, int height_px) const {
    return decide(width_px, height_px, PrintStatsContent::Activity, false).fits;
}

void PrintStatsWidget::refresh() {
    if (granted_w_ <= 0 || granted_h_ <= 0)
        return;

    auto* hm = get_print_history_manager();
    const bool loaded = hm && hm->is_loaded(helix::HistoryScope::RECENT);
    const int cached_jobs = hm ? static_cast<int>(hm->get_jobs().size()) : 0;
    const PrintHistoryTotals* totals = print_stats_model::lifetime_totals();
    const int64_t lifetime_prints = totals ? static_cast<int64_t>(totals->total_jobs) : -1;
    const PrintStatsContent content = print_stats_content(loaded, cached_jobs, lifetime_prints);
    const ActivityDayStarts starts = local_day_starts(std::time(nullptr));
    const WeekActivity week = hm ? summarize_week(hm->get_jobs(), starts) : WeekActivity{};
    const auto bars = scale_day_bars(week.hours_by_day);

    std::string hero = "--";
    std::string hero_label = lv_tr("this week");
    if (content == PrintStatsContent::NoHistory) {
        hero = format_print_hours(0.0);
        hero_label = lv_tr("No prints yet");
    } else if (content == PrintStatsContent::Activity) {
        hero = format_print_hours(week.week_hours);
        if (week.week_prints == 0)
            hero_label = lv_tr("No prints this week");
    }

    const PrintStatsTileVerdict verdict =
        decide(granted_w_, granted_h_, content, totals != nullptr, hero, hero_label);
    if (verdict.strip_text >= PrintStatsStripText::HeadingShort)
        hero_label = strip_short_label(content, hero_label);

    std::string support_text;
    if (verdict.support == PrintStatsSupport::PrintsOnly) {
        support_text = count_line();
    } else if (verdict.support == PrintStatsSupport::Full) {
        support_text = full_line();
    }

    helix::ui::set_int_if_changed(subj_.rung, static_cast<int>(verdict.rung));
    helix::ui::set_int_if_changed(subj_.content, static_cast<int>(content));
    helix::ui::set_int_if_changed(subj_.support, static_cast<int>(verdict.support));
    helix::ui::set_int_if_changed(subj_.show_bars, verdict.show_bars ? 1 : 0);
    helix::ui::set_int_if_changed(subj_.show_day_labels, verdict.show_day_labels ? 1 : 0);
    helix::ui::set_int_if_changed(subj_.side_by_side, verdict.side_by_side ? 1 : 0);
    helix::ui::set_int_if_changed(subj_.strip_text, static_cast<int>(verdict.strip_text));
    helix::ui::copy_string_if_changed(subj_.hero, hero.c_str());
    helix::ui::copy_string_if_changed(subj_.hero_label, hero_label.c_str());
    helix::ui::copy_string_if_changed(subj_.support_text, support_text.c_str());
    for (int i = 0; i < kActivityDays; ++i) {
        const std::time_t day_start = static_cast<std::time_t>(starts[static_cast<size_t>(i)]);
        std::tm local{};
        localtime_r(&day_start, &local);
        helix::ui::set_int_if_changed(subj_.day[i], bars[static_cast<size_t>(i)]);
        helix::ui::copy_string_if_changed(
            subj_.day_label[i],
            weekday_initial(helix::locale::format_localized_weekday_abbr(&local)).c_str());
    }

    spdlog::debug("[PrintStatsWidget] refresh {}x{} content={} rung={} support={} week={} "
                  "prints, {} cached",
                  granted_w_, granted_h_, static_cast<int>(content), static_cast<int>(verdict.rung),
                  static_cast<int>(verdict.support), week.week_prints, cached_jobs);
}

void PrintStatsWidget::handle_clicked() {
    if (parent_screen_)
        get_global_history_dashboard_panel().show(parent_screen_);
}

void PrintStatsWidget::print_stats_clicked_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PrintStatsWidget] print_stats_clicked_cb");
    if (auto* self = panel_widget_from_event<PrintStatsWidget>(e)) {
        self->record_interaction();
        self->handle_clicked();
    }
    LVGL_SAFE_EVENT_CB_END();
}

} // namespace helix
