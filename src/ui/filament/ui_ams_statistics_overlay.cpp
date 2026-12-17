// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_AMS_STATISTICS // the whole file: kept off builds without statistics

#include "ui_ams_statistics_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_error.h"
#include "ams_state.h"
#include "ams_statistics_source.h"
#include "ams_statistics_view.h"
#include "core/observer_factory.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <string>
#include <utility>

namespace helix::ui {

namespace {

IAmsStatistics* statistics_source() {
    AmsBackend* backend = AmsState::instance().get_backend();
    return backend ? backend->as<IAmsStatistics>() : nullptr;
}

void add_info_row(lv_obj_t* group, const std::string& label, const std::string& value) {
    const char* attrs[] = {"label", label.c_str(), "value", value.c_str(), nullptr};
    lv_xml_create(group, "setting_info_row", attrs);
}

void set_flag(helix::Subject& subject, bool on) {
    if (lv_subject_get_int(&subject) != (on ? 1 : 0)) {
        lv_subject_set_int(&subject, on ? 1 : 0);
    }
}

} // namespace

AmsStatisticsOverlay::~AmsStatisticsOverlay() = default;

void AmsStatisticsOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(has_counters_, 0, "ams_stats_has_counters", subjects_);
        UI_MANAGED_SUBJECT_INT(has_totals_, 0, "ams_stats_has_totals", subjects_);
        UI_MANAGED_SUBJECT_INT(has_swap_times_, 0, "ams_stats_has_swap_times", subjects_);
        UI_MANAGED_SUBJECT_INT(has_lanes_, 0, "ams_stats_has_lanes", subjects_);
    });
}

void AmsStatisticsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_ams_statistics_reset_counter",
         [](lv_event_t* e) {
             const char* index = static_cast<const char*>(lv_event_get_user_data(e));
             const auto i = index ? text_io::parse_leading<int>(index) : std::nullopt;
             if (i && *i >= 0) {
                 get_ams_statistics_overlay().confirm_reset(static_cast<size_t>(*i));
             }
         }},
    });
}

lv_obj_t* AmsStatisticsOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }
    for (const char* group :
         {"group_counters", "group_totals", "group_swap_times", "group_lanes"}) {
        find_required(overlay_root_, group, get_name());
    }
    return overlay_root_;
}

void AmsStatisticsOverlay::before_show() {
    shown_text_.clear();
    // A backend that fetches its statistics answers with a state change, which
    // refreshes the open screen.
    if (IAmsStatistics* source = statistics_source()) {
        source->refresh_statistics();
    }
    refresh();
}

void AmsStatisticsOverlay::on_activate() {
    OverlayBase::on_activate();
    auto& ams = AmsState::instance();
    data_observer_ = observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](AmsStatisticsOverlay* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
}

void AmsStatisticsOverlay::on_deactivating(DeactivateReason) {
    data_observer_.reset();
}

void AmsStatisticsOverlay::on_ui_destroyed() {
    shown_counters_.clear();
    shown_text_.clear();
}

void AmsStatisticsOverlay::refresh() {
    if (!overlay_root_) {
        return;
    }
    const IAmsStatistics* source = statistics_source();
    rebuild(source ? source->get_statistics() : AmsStatistics{});
}

void AmsStatisticsOverlay::rebuild(const AmsStatistics& stats) {
    AmsBackend* backend = AmsState::instance().get_backend();
    const LaneNoun noun = backend ? backend->lane_noun() : LaneNoun::Slot;

    // Everything the screen would show, so an update that changes none of it
    // (most status frames) leaves the rows alone.
    std::vector<std::string> text;
    const std::vector<StatisticLine> totals = statistics_summary_lines(stats);
    const std::vector<StatisticLine> times = swap_time_lines(stats);
    std::vector<StatisticLine> lanes;
    for (const LaneHealth& lane : stats.lanes) {
        lanes.push_back({lane_label(noun, lane.lane), lane_health_text(lane)});
    }
    for (const std::vector<StatisticLine>* lines : {&totals, &times, &std::as_const(lanes)}) {
        for (const auto& l : *lines) {
            text.push_back(l.label + '\x1f' + l.value);
        }
        text.emplace_back("\x1e");
    }
    for (const MaintenanceCounter& c : stats.counters) {
        text.push_back(c.id + '\x1f' + c.warning + '\x1f' + counter_value_text(c) + '\x1f' +
                       counter_pill_variant(classify_counter(c)));
    }
    if (text == shown_text_) {
        return;
    }
    lv_obj_t* group_counters = lv_obj_find_by_name(overlay_root_, "group_counters");
    lv_obj_t* group_totals = lv_obj_find_by_name(overlay_root_, "group_totals");
    lv_obj_t* group_swap_times = lv_obj_find_by_name(overlay_root_, "group_swap_times");
    lv_obj_t* group_lanes = lv_obj_find_by_name(overlay_root_, "group_lanes");
    if (!group_counters || !group_totals || !group_swap_times || !group_lanes) {
        return;
    }
    shown_text_ = std::move(text);
    shown_counters_ = stats.counters;

    for (lv_obj_t* group : {group_counters, group_totals, group_swap_times, group_lanes}) {
        safe_clean_children(group); // [L081]
    }
    for (size_t i = 0; i < shown_counters_.size(); ++i) {
        const MaintenanceCounter& c = shown_counters_[i];
        const std::string value = counter_value_text(c);
        const std::string label = counter_label_text(c);
        const std::string index = std::to_string(i);
        const char* attrs[] = {
            "label", label.c_str(), "description", c.warning.c_str(),
            "value", value.c_str(), "variant",     counter_pill_variant(classify_counter(c)),
            "index", index.c_str(), "resettable",  c.resettable ? "true" : "false",
            nullptr};
        lv_xml_create(group_counters, "ams_counter_row", attrs);
    }
    for (const auto& l : totals) {
        add_info_row(group_totals, l.label, l.value);
    }
    for (const auto& l : times) {
        add_info_row(group_swap_times, l.label, l.value);
    }
    for (const auto& l : lanes) {
        add_info_row(group_lanes, l.label, l.value);
    }
    set_flag(has_counters_, !shown_counters_.empty());
    set_flag(has_totals_, !totals.empty());
    set_flag(has_swap_times_, !times.empty());
    set_flag(has_lanes_, !lanes.empty());
}

void AmsStatisticsOverlay::confirm_reset(size_t index) {
    if (index >= shown_counters_.size()) {
        return;
    }
    const std::string id = shown_counters_[index].id;
    const std::string label = counter_label_text(shown_counters_[index]);
    ConfirmOptions opts;
    opts.owner_token = lifetime_.token();
    modal_confirm(
        label.c_str(), lv_tr("Reset this counter to 0? Do this after servicing the part."),
        ModalSeverity::Warning, lv_tr("Reset"),
        [id] {
            IAmsStatistics* source = statistics_source();
            if (!source) {
                return;
            }
            const AmsError result = source->reset_counter(id);
            if (!result.success()) {
                notify_ams_error(result);
            }
        },
        opts);
}

} // namespace helix::ui

#endif // HELIX_HAS_AMS_STATISTICS
