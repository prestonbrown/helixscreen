// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tips_model.h"

#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/timer_guard.h"
#include "featured_tip.h"
#include "i_moonraker_api.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <string>

#include "hv/json.hpp"

namespace helix::tips_model {

namespace {

/// How long a mixed-in featured line holds a tile: one tip rotation.
constexpr uint32_t kMixedHoldMs = 60000;

Subject s_version;
WidgetSubjects s_subjects{"TipsModelSubjects"};

// Consecutive polls that found no featured record: the poll slows while no
// writer exists (featured_tip::poll_interval_ms).
int s_misses = 0;

// The featured line last received, kept so a recycled or newly placed tile
// shows it too, and its id so a rewrite of the same event shows once.
std::string s_last_id;
PrintingTip s_featured;
double s_posted_at = 0.0;
uint32_t s_arrived_at = 0;
// Whether it was fresh enough to mix in with the tips when it arrived.
bool s_fresh_for_mix = false;

lv_timer_t* s_poll_timer = nullptr;
int s_holders = 0;
int s_replace_holders = 0;
// Expires a reply in flight once nothing is polling.
AsyncLifetimeGuard s_lifetime;

double unix_now_s() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void set_poll_interval() {
    if (s_poll_timer)
        lv_timer_set_period(s_poll_timer, featured_tip::poll_interval_ms(s_misses));
}

void poll() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api)
        return;
    api->database_get_item(
        featured_tip::kNamespace, featured_tip::kKey,
        s_lifetime.bg_cb("tips_model::featured_tip",
                         [](const nlohmann::json& value) { apply_record(value); }),
        // No featured line: Moonraker answers a missing key with an error, which
        // is the normal state without a writer, and after a switch to a printer
        // that has none.
        s_lifetime.bg_cb("tips_model::featured_tip_missing", [](const MoonrakerError& err) {
            spdlog::trace("[TipsModel] No featured tip: {}", err.message);
            apply_missing();
        }));
}

void on_poll_timer(lv_timer_t*) {
    poll();
}

} // namespace

void init_subjects() {
    s_subjects.ensure_init(
        [] { UI_MANAGED_SUBJECT_INT(s_version, 0, "tips_featured_version", s_subjects); });
}

lv_subject_t* version_subject() {
    return &s_version;
}

SubjectLifetime lifetime() {
    return s_subjects.get_subjects_lifetime();
}

void hold_polling(bool replaces_tips) {
    if (replaces_tips)
        ++s_replace_holders;
    if (s_holders++ > 0 || !lv_is_initialized())
        return;
    s_poll_timer =
        lv_timer_create(on_poll_timer, featured_tip::poll_interval_ms(s_misses), nullptr);
    poll();
}

void release_polling(bool replaces_tips) {
    if (s_holders == 0)
        return;
    if (replaces_tips && s_replace_holders > 0)
        --s_replace_holders;
    if (--s_holders > 0)
        return;
    if (s_poll_timer) {
        ui::lv_timer_cancel_safe(s_poll_timer);
        s_poll_timer = nullptr;
    }
    // A reply that lands after this is dropped.
    s_lifetime.invalidate();
}

bool polling() {
    return s_poll_timer != nullptr;
}

const PrintingTip& featured() {
    return s_featured;
}

bool holds_tile(bool featured_only) {
    if (s_featured.title.empty())
        return false;
    if (featured_only) {
        featured_tip::FeaturedTip age_only;
        age_only.posted_at = s_posted_at;
        return featured_tip::is_fresh(age_only, unix_now_s(), featured_tip::kReplaceMaxAgeSeconds);
    }
    return s_fresh_for_mix && lv_tick_elaps(s_arrived_at) < kMixedHoldMs;
}

void apply_record(const nlohmann::json& value) {
    s_misses = 0;
    set_poll_interval();
    const auto record = featured_tip::parse_record(value);
    if (!record || record->id == s_last_id)
        return;
    s_last_id = record->id;
    const double now = unix_now_s();
    if (!featured_tip::is_fresh(*record, now, featured_tip::kReplaceMaxAgeSeconds)) {
        spdlog::debug("[TipsModel] Skipping stale featured tip {}", record->id);
        return;
    }
    spdlog::info("[TipsModel] Featured tip from {}", record->source);
    s_featured = featured_tip::to_printing_tip(*record);
    s_posted_at = record->posted_at;
    s_arrived_at = lv_tick_get();
    s_fresh_for_mix = featured_tip::is_fresh(*record, now, featured_tip::kMaxAgeSeconds);
    if (s_version.is_live())
        lv_subject_set_int(&s_version, lv_subject_get_int(&s_version) + 1);
}

void apply_missing() {
    ++s_misses;
    set_poll_interval();
    // Mixed in, a line leaves on its own after one rotation. Replacing the tips,
    // it would stay up with no record behind it, so the tips come back at the
    // next rotation, and a record that reappears shows again.
    if (s_replace_holders == 0 || s_featured.title.empty())
        return;
    spdlog::debug("[TipsModel] Featured tip gone, back to tips");
    s_featured = PrintingTip{};
    s_posted_at = 0.0;
    s_fresh_for_mix = false;
    s_last_id.clear();
}

} // namespace helix::tips_model
