// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tune_change_log.h"

#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "json_utils.h"
#include "print_lifecycle_state.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix::tune {

namespace {

constexpr const char* kStoreKey = "tune/print_changes";
/// Taps come in runs; the settings file is written once a run settles.
constexpr uint32_t kStoreDelayMs = 1500;

} // namespace

// ChangeLog

void ChangeLog::note_speed(int before_pct) {
    if (!speed_before_) {
        speed_before_ = before_pct;
    }
}

void ChangeLog::note_flow(int before_pct) {
    if (!flow_before_) {
        flow_before_ = before_pct;
    }
}

void ChangeLog::note_pressure_advance(const std::string& extruder, float before_k) {
    pa_before_.emplace(extruder, before_k);
}

void ChangeLog::note_z(int delta_microns) {
    z_moved_ += delta_microns;
}

void ChangeLog::note_tool_z(int offset_tool, int delta_microns) {
    if ((tool_z_moved_[offset_tool] += delta_microns) == 0) {
        tool_z_moved_.erase(offset_tool);
    }
}

std::optional<float> ChangeLog::pressure_advance_before(const std::string& extruder) const {
    const auto it = pa_before_.find(extruder);
    return it == pa_before_.end() ? std::nullopt : std::optional<float>(it->second);
}

int ChangeLog::tool_z_moved(int offset_tool) const {
    const auto it = tool_z_moved_.find(offset_tool);
    return it == tool_z_moved_.end() ? 0 : it->second;
}

bool ChangeLog::empty() const {
    return !speed_before_ && !flow_before_ && pa_before_.empty() && z_moved_ == 0 &&
           tool_z_moved_.empty();
}

nlohmann::json ChangeLog::to_json() const {
    nlohmann::json out = nlohmann::json::object();
    if (speed_before_) {
        out["speed"] = *speed_before_;
    }
    if (flow_before_) {
        out["flow"] = *flow_before_;
    }
    if (!pa_before_.empty()) {
        out["pa"] = pa_before_;
    }
    if (z_moved_ != 0) {
        out["z"] = z_moved_;
    }
    return out;
}

ChangeLog ChangeLog::from_json(const nlohmann::json& stored) {
    ChangeLog log;
    log.speed_before_ = json_util::read_field<int>(stored, "speed");
    log.flow_before_ = json_util::read_field<int>(stored, "flow");
    log.z_moved_ = json_util::read_field<int>(stored, "z").value_or(0);
    if (const nlohmann::json* pa = json_util::find_member(stored, "pa"); pa && pa->is_object()) {
        for (const auto& [extruder, k] : pa->items()) {
            if (k.is_number()) {
                log.pa_before_[extruder] = k.get<float>();
            }
        }
    }
    return log;
}

bool same_job(const JobStamp& stored, const JobStamp& now) {
    return !stored.filename.empty() && stored.filename == now.filename &&
           now.elapsed_s >= stored.elapsed_s;
}

// ChangeTracker

ChangeTracker& ChangeTracker::instance() {
    return helix::lazy_global<ChangeTracker>("TuneChangeTracker");
}

ChangeTracker::~ChangeTracker() = default;

void ChangeTracker::attach() {
    if (lifecycle_observer_) {
        return; // a reconnect: the print and its log go on
    }
    first_look_ = true;
    held_ = false;
    lifecycle_observer_ = helix::ui::observe<int>(
        get_printer_state().print_state().get_print_lifecycle_subject(), this,
        [](ChangeTracker* self, int state) {
            self->on_job_changed(job_holds_machine(static_cast<PrintState>(state)));
        },
        get_printer_state().get_subjects_lifetime());
}

void ChangeTracker::detach() {
    if (store_timer_) {
        store();
    }
    lifecycle_observer_.reset();
    log_ = {};
    if (listener_) {
        listener_();
    }
}

JobStamp ChangeTracker::stamp() const {
    auto& state = get_printer_state();
    JobStamp now;
    now.filename = state.print_state().get_effective_print_filename();
    now.elapsed_s = lv_subject_get_int(state.print_state().get_print_elapsed_subject());
    now.z_live_microns = lv_subject_get_int(state.motion_state().get_gcode_z_offset_subject());
    return now;
}

void ChangeTracker::on_job_changed(bool held) {
    if (held == held_) {
        return;
    }
    held_ = held;
    ChangeLog next;
    if (held && first_look_) {
        // The app came up inside a print: take back what it stored for this one.
        Config* config = Config::get_instance();
        if (const nlohmann::json* stored = config->try_get_json(config->df() + kStoreKey)) {
            JobStamp then;
            then.filename = json_util::read_field<std::string>(*stored, "file").value_or("");
            then.elapsed_s = json_util::read_field<int>(*stored, "elapsed").value_or(0);
            then.z_live_microns = json_util::read_field<int>(*stored, "z_live").value_or(0);
            const JobStamp now = stamp();
            if (same_job(then, now)) {
                next = ChangeLog::from_json(*stored);
                if (then.z_live_microns != now.z_live_microns) {
                    // Something else moved Z since: undoing our steps would land elsewhere.
                    next.forget_z();
                }
                spdlog::info("[TuneChanges] Restored this print's changes");
            }
        }
    }
    first_look_ = false;
    log_ = std::move(next);
    changed();
}

void ChangeTracker::changed() {
    schedule_store();
    if (listener_) {
        listener_();
    }
}

void ChangeTracker::schedule_store() {
    store_timer_.reset(lv_timer_create(
        [](lv_timer_t* timer) {
            static_cast<ChangeTracker*>(lv_timer_get_user_data(timer))->store();
        },
        kStoreDelayMs, this));
}

void ChangeTracker::store() {
    store_timer_.reset();
    Config* config = Config::get_instance();
    const std::string key = config->df() + kStoreKey;
    nlohmann::json out = nlohmann::json::object();
    if (held_ && !log_.empty()) {
        out = log_.to_json();
        const JobStamp now = stamp();
        out["file"] = now.filename;
        out["elapsed"] = now.elapsed_s;
        out["z_live"] = now.z_live_microns;
    }
    const nlohmann::json* stored = config->try_get_json(key);
    if (stored ? *stored == out : out.empty()) {
        return;
    }
    config->set<nlohmann::json>(key, out);
    config->save();
}

} // namespace helix::tune
