// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tune_change_log.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "json_utils.h"
#include "pa_tuning.h"
#include "print_control_buttons.h"
#include "print_control_view.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tool_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>

#include "hv/json.hpp"

namespace helix::tune {

namespace {

constexpr const char* kStoreKey = "tune/print_changes";
/// Taps come in runs; the settings file is written once a run settles.
constexpr uint32_t kStoreDelayMs = 1500;
/// Longer than Moonraker takes to report a value after the command that set it.
constexpr uint32_t kReportMs = 3000;
/// How far two readings of one job's start may differ.
constexpr int64_t kSameStartS = 60;
/// Klipper reports K as a float; below this the two are the same K.
constexpr float kSameK = 0.00005f;
/// Bounds for a stored record. Wider than the steppers: another client may have set the value.
constexpr int kStoredPercentMax = 1000;
constexpr int kStoredZMovedMaxMicrons = 2000;

PrinterMotionState& motion() {
    return get_printer_state().motion_state();
}

int reported_speed() {
    return lv_subject_get_int(motion().get_speed_factor_subject());
}

int reported_flow() {
    return lv_subject_get_int(motion().get_flow_factor_subject());
}

std::optional<float> reported_k(const std::string& extruder) {
    // The mounted extruder's K is the one on screen, which steps start from.
    auto& temps = get_printer_state().temperature_state();
    return extruder == temps.active_extruder_name()
               ? pressure_advance_from_subject(
                     lv_subject_get_int(temps.get_active_extruder_pressure_advance_subject()))
               : temps.extruder_pressure_advance(extruder);
}

/// Whether the offset may be about to change under a command sent now: a tool change picks
/// another head, and RESUME restores the offset from before the pause. Both report it only
/// once they are through. While a print is paused, a busy Klipper is running such a macro.
bool z_about_to_change() {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend && backend->tool_change_running()) {
        return true;
    }
    auto& state = get_printer_state();
    if (state.print_state().get_print_lifecycle() != PrintState::Paused) {
        return false;
    }
    auto* pending = helix::ui::PrintControlButtons::instance().pending_action_subject();
    return lv_subject_get_int(state.calibration_state().get_idle_timeout_printing_subject()) != 0 ||
           lv_subject_get_int(pending) == static_cast<int>(helix::ui::PendingAction::Resuming);
}

/// The mounted head, where heads have Z offsets of their own.
int z_head() {
    auto& tools = ToolState::instance();
    const bool own_offsets =
        get_printer_state().profile_state().z_offset_reapplied_per_head() ||
        lv_subject_get_int(tools.get_per_tool_axis_supported_subject(Axis::Z)) == 1;
    return own_offsets ? tools.offset_tool_for(tools.active_tool_index()) : -1;
}

/// The offset the printer reported, never the one adjust() publishes ahead of it.
bool holds_z(const ZChange& change) {
    return motion().z_offset_reported() && z_head() == change.head &&
           lv_subject_get_int(motion().get_reported_z_offset_subject()) == change.left;
}

bool holds_tool_z(int offset_tool, const ZChange& change) {
    auto& tools = ToolState::instance();
    return tools.tool_offset_known(offset_tool, Axis::Z) &&
           std::lround(tools.tool_offset_mm(offset_tool, Axis::Z) * 1000.0) == change.left;
}

/// Follow a change from @p from to @p to. Back at the start there is nothing left to undo.
template <typename T> void follow(std::optional<Change<T>>& record, T from, T to) {
    record = Change<T>{record ? record->before : from, to};
    if (record->before == record->left) {
        record.reset();
    }
}

nlohmann::json pair_json(const nlohmann::json& before, const nlohmann::json& left) {
    nlohmann::json out = nlohmann::json::object();
    out["before"] = before;
    out["left"] = left;
    return out;
}

std::optional<Change<int>> read_percent(const nlohmann::json& stored, const char* key) {
    const nlohmann::json* entry = json_util::find_object(stored, key);
    if (!entry) {
        return std::nullopt;
    }
    const auto before = json_util::read_field<int>(*entry, "before");
    const auto left = json_util::read_field<int>(*entry, "left");
    const auto sane = [](const std::optional<int>& pct) {
        return pct && *pct >= 1 && *pct <= kStoredPercentMax;
    };
    return sane(before) && sane(left) ? std::optional(Change<int>{*before, *left}) : std::nullopt;
}

} // namespace

// ChangeLog

bool ChangeLog::empty() const {
    return !speed && !flow && pressure_advance.empty() && !z && tool_z.empty();
}

nlohmann::json ChangeLog::to_json() const {
    nlohmann::json out = nlohmann::json::object();
    if (speed) {
        out["speed"] = pair_json(speed->before, speed->left);
    }
    if (flow) {
        out["flow"] = pair_json(flow->before, flow->left);
    }
    for (const auto& [extruder, k] : pressure_advance) {
        out["pa"][extruder] = pair_json(k.before, k.left);
    }
    if (z) {
        nlohmann::json entry = nlohmann::json::object();
        entry["moved"] = z->moved;
        entry["left"] = z->left;
        entry["head"] = z->head;
        out["z"] = std::move(entry);
    }
    return out;
}

ChangeLog ChangeLog::from_json(const nlohmann::json& stored) {
    ChangeLog log;
    log.speed = read_percent(stored, "speed");
    log.flow = read_percent(stored, "flow");
    if (const nlohmann::json* pa = json_util::find_object(stored, "pa")) {
        for (const auto& [extruder, k] : pa->items()) {
            const auto before = json_util::read_field<float>(k, "before");
            const auto left = json_util::read_field<float>(k, "left");
            if (before && left && pa::clamp_k(*before) == *before) {
                log.pressure_advance[extruder] = {*before, *left};
            }
        }
    }
    if (const nlohmann::json* z = json_util::find_object(stored, "z")) {
        const auto moved = json_util::read_field<int>(*z, "moved");
        const auto left = json_util::read_field<int>(*z, "left");
        const auto head = json_util::read_field<int>(*z, "head");
        if (moved && left && head && std::abs(*moved) <= kStoredZMovedMaxMicrons) {
            log.z = ZChange{*moved, *left, *head};
        }
    }
    return log;
}

bool same_job(const JobStamp& stored, const JobStamp& now) {
    return !stored.filename.empty() && stored.filename == now.filename &&
           std::abs(now.started_s - stored.started_s) <= kSameStartS;
}

// ChangeTracker: what is on its way to the printer

SendReply ChangeTracker::expect(Value value) {
    Sent& last = sent(value);
    last.timer.reset();
    last.stage = Sent::Stage::Queued;
    const uint32_t serial = ++last.serial;
    // The answer arrives on the network thread.
    return [this, token = lifetime_.token(), value, serial](SendResult result) {
        token.defer("TuneChanges::reply",
                    [this, value, serial, result]() { on_reply(value, serial, result); });
    };
}

SendReply ChangeTracker::expect(Value value, float reported, float to) {
    std::vector<float>& ours = sent(value).ours;
    if (settled(value)) {
        ours.assign(1, reported);
    }
    ours.push_back(to);
    return expect(value);
}

bool ChangeTracker::set_elsewhere(Value value, float now, float left) const {
    const auto same = [now](float mine) { return std::abs(mine - now) < kSameK; };
    const std::vector<float>& ours = sent(value).ours;
    return settled(value) ? !same(left) : std::none_of(ours.begin(), ours.end(), same);
}

void ChangeTracker::on_reply(Value value, uint32_t serial, SendResult result) {
    Sent& last = sent(value);
    if (serial != last.serial || last.stage != Sent::Stage::Queued) {
        return; // a later command decides
    }
    if (result == SendResult::Failed) {
        last.stage = Sent::Stage::Settled;
        forget(value);
        changed();
        return;
    }
    last.stage = result == SendResult::Done ? Sent::Stage::Reporting : Sent::Stage::Unanswered;
    start_timer(value);
    review();
}

void ChangeTracker::start_timer(Value value) {
    sent(value).timer.reset(lv_timer_create(
        [](lv_timer_t* timer) {
            ChangeTracker& self = instance();
            const auto* mine = static_cast<const Sent*>(lv_timer_get_user_data(timer));
            self.on_timer(static_cast<Value>(mine - self.sent_.data()));
        },
        kReportMs, &sent(value)));
}

void ChangeTracker::on_timer(Value value) {
    Sent& last = sent(value);
    if (last.stage == Sent::Stage::Unanswered) {
        auto& state = get_printer_state();
        if (!state.is_external_blocking_operation_active() &&
            !state.print_state().is_in_print_start()) {
            last.stage = Sent::Stage::Reporting; // free to run it now: one more round to report
        }
        return;
    }
    last.timer.reset();
    last.stage = Sent::Stage::Settled;
    review();
    changed(); // the reported value shows now, whatever it is
}

void ChangeTracker::settle_if_reported(Value value, bool holds) {
    Sent& last = sent(value);
    // While Queued a match can be an older report of the same number.
    if (holds && (last.stage == Sent::Stage::Reporting || last.stage == Sent::Stage::Unanswered)) {
        last.timer.reset();
        last.stage = Sent::Stage::Settled;
    }
}

void ChangeTracker::settle_all() {
    for (Sent& last : sent_) {
        last.timer.reset();
        last.stage = Sent::Stage::Settled;
    }
}

void ChangeTracker::forget(Value value) {
    switch (value) {
    case Value::Speed:
        log_.speed.reset();
        break;
    case Value::Flow:
        log_.flow.reset();
        break;
    case Value::PressureAdvance:
        log_.pressure_advance.clear();
        break;
    case Value::Z:
        log_.z.reset();
        break;
    case Value::ToolZ:
        log_.tool_z.clear();
        break;
    case Value::Count:
        break;
    }
}

// ChangeTracker: changing values

int ChangeTracker::speed_now() const {
    return settled(Value::Speed) ? reported_speed() : sent(Value::Speed).percent;
}

int ChangeTracker::flow_now() const {
    return settled(Value::Flow) ? reported_flow() : sent(Value::Flow).percent;
}

void ChangeTracker::change_speed(IMoonrakerAPI* api, int from, int to) {
    review();
    SendReply reply = expect(Value::Speed, reported_speed(), to);
    sent(Value::Speed).percent = to;
    follow(log_.speed, from, to);
    changed();
    set_speed_percent(api, to, std::move(reply));
}

void ChangeTracker::change_flow(IMoonrakerAPI* api, int from, int to) {
    review();
    SendReply reply = expect(Value::Flow, reported_flow(), to);
    sent(Value::Flow).percent = to;
    follow(log_.flow, from, to);
    changed();
    set_flow_percent(api, to, std::move(reply));
}

void ChangeTracker::change_pressure_advance(IMoonrakerAPI* api, const std::string& extruder,
                                            float from, float to) {
    review();
    const float left = pa::clamp_k(to);
    SendReply reply = expect(Value::PressureAdvance, reported_k(extruder).value_or(from), left);
    pa_sent_to_ = extruder;
    const auto known = log_.pressure_advance.find(extruder);
    const float before = known == log_.pressure_advance.end() ? from : known->second.before;
    if (std::abs(before - left) < kSameK) {
        log_.pressure_advance.erase(extruder);
    } else {
        log_.pressure_advance[extruder] = {before, left};
    }
    changed();
    set_pressure_advance(api, extruder, to, std::move(reply));
}

SendReply ChangeTracker::note_z(int from, int to) {
    review();
    const int head = z_head();
    const bool chained = log_.z && log_.z->head == head;
    // Mid-run the live offset can be an older report; the steps add up from where the last ended.
    const int base = chained && !settled(Value::Z) ? log_.z->left : from;
    const int moved = (chained ? log_.z->moved : 0) + to - from;
    SendReply reply = expect(Value::Z);
    log_.z = ZChange{moved, base + to - from, head};
    if (moved == 0) {
        log_.z.reset();
    }
    changed();
    return reply;
}

SendReply ChangeTracker::note_tool_z(int offset_tool, int from, int to) {
    review();
    SendReply reply = expect(Value::ToolZ);
    const auto known = log_.tool_z.find(offset_tool);
    const int moved = (known == log_.tool_z.end() ? 0 : known->second.moved) + to - from;
    if (moved == 0) {
        log_.tool_z.erase(offset_tool);
    } else {
        log_.tool_z[offset_tool] = ZChange{moved, to, offset_tool};
    }
    changed();
    return reply;
}

// ChangeTracker: undoing them

void ChangeTracker::review() {
    bool dropped = false;
    const auto check = [&](auto& record, Value value, int now) {
        // With no record a value can still be on its way: a Reset's own.
        settle_if_reported(value, now == sent(value).percent);
        if (record && set_elsewhere(value, now, record->left)) {
            record.reset();
            dropped = true;
        }
    };
    check(log_.speed, Value::Speed, reported_speed());
    check(log_.flow, Value::Flow, reported_flow());

    for (auto it = log_.pressure_advance.begin(); it != log_.pressure_advance.end();) {
        const auto now = reported_k(it->first);
        settle_if_reported(Value::PressureAdvance,
                           now && std::abs(*now - it->second.left) < kSameK);
        // A command on its way says nothing about another extruder's K.
        const bool waits = !settled(Value::PressureAdvance) && (!now || it->first != pa_sent_to_);
        const bool gone =
            !waits && (!now || set_elsewhere(Value::PressureAdvance, *now, it->second.left));
        dropped |= gone;
        it = gone ? log_.pressure_advance.erase(it) : std::next(it);
    }

    if (log_.z) {
        const bool holds = holds_z(*log_.z);
        settle_if_reported(Value::Z, holds);
        // Another head carries its own offset, so the steps are gone whatever is on its way.
        if (log_.z->head != z_head() || (!holds && settled(Value::Z))) {
            log_.z.reset();
            dropped = true;
        }
    }
    for (auto it = log_.tool_z.begin(); it != log_.tool_z.end();) {
        const bool holds = holds_tool_z(it->first, it->second);
        settle_if_reported(Value::ToolZ, holds);
        const bool gone = !holds && settled(Value::ToolZ);
        dropped |= gone;
        it = gone ? log_.tool_z.erase(it) : std::next(it);
    }
    if (dropped) {
        spdlog::debug("[TuneChanges] Something else set a changed value; Reset leaves it alone");
        changed();
    }
}

std::optional<int> ChangeTracker::speed_to_restore() {
    review();
    return log_.speed ? std::optional<int>(log_.speed->before) : std::nullopt;
}

std::optional<int> ChangeTracker::flow_to_restore() {
    review();
    return log_.flow ? std::optional<int>(log_.flow->before) : std::nullopt;
}

std::optional<Change<float>>
ChangeTracker::pressure_advance_to_restore(const std::string& extruder) {
    review();
    const auto it = log_.pressure_advance.find(extruder);
    if (it == log_.pressure_advance.end() || !settled(Value::PressureAdvance)) {
        return std::nullopt;
    }
    return it->second;
}

int ChangeTracker::z_to_undo() {
    review();
    return log_.z && settled(Value::Z) && !z_about_to_change() ? log_.z->moved : 0;
}

int ChangeTracker::tool_z_to_undo(int offset_tool) {
    review();
    const auto it = log_.tool_z.find(offset_tool);
    return it != log_.tool_z.end() && settled(Value::ToolZ) ? it->second.moved : 0;
}

// ChangeTracker: the print it belongs to

ChangeTracker& ChangeTracker::instance() {
    return helix::lazy_global<ChangeTracker>("TuneChangeTracker");
}

ChangeTracker::~ChangeTracker() = default;

void ChangeTracker::attach() {
    const std::string key = Config::get_instance()->df() + kStoreKey;
    if (lifecycle_observer_ && key == store_key_) {
        return; // a reconnect: the print and its log go on
    }
    // Another printer with no detach() between: its values are already in the subjects.
    store_timer_.reset();
    settle_all();
    log_ = {};
    store_key_ = key;
    first_look_ = true;
    held_ = false;
    auto& state = get_printer_state();
    const auto lifetime = state.get_subjects_lifetime();
    lifecycle_observer_ = helix::ui::observe_print_lifecycle(
        state.print_state().get_print_lifecycle_subject(), this,
        [](ChangeTracker* self, PrintState now) { self->on_job_changed(job_holds_machine(now)); },
        lifetime);
    const auto look = [](ChangeTracker* self, int /*value*/) { self->review(); };
    speed_observer_ =
        helix::ui::observe<int>(motion().get_speed_factor_subject(), this, look, lifetime);
    flow_observer_ =
        helix::ui::observe<int>(motion().get_flow_factor_subject(), this, look, lifetime);
    z_observer_ =
        helix::ui::observe<int>(motion().get_reported_z_offset_subject(), this, look, lifetime);
    pa_observer_ = helix::ui::observe<int>(
        state.temperature_state().get_active_extruder_pressure_advance_subject(), this, look,
        lifetime);
    auto& tools = ToolState::instance();
    tool_observer_ = helix::ui::observe<int>(tools.get_active_tool_subject(), this, look,
                                             tools.get_subjects_lifetime());
    tools_version_observer_ = helix::ui::observe<int>(tools.get_tools_version_subject(), this, look,
                                                      tools.get_subjects_lifetime());
}

void ChangeTracker::detach() {
    if (store_timer_) {
        store();
    }
    lifecycle_observer_.reset();
    speed_observer_.reset();
    flow_observer_.reset();
    pa_observer_.reset();
    z_observer_.reset();
    tool_observer_.reset();
    tools_version_observer_.reset();
    lifetime_.invalidate();
    settle_all();
    log_ = {};
    store_key_.clear();
    if (listener_) {
        listener_();
    }
}

JobStamp ChangeTracker::stamp() const {
    auto& print = get_printer_state().print_state();
    return {print.get_effective_print_filename(),
            static_cast<int64_t>(std::time(nullptr)) -
                lv_subject_get_int(print.get_print_elapsed_subject())};
}

void ChangeTracker::on_job_changed(bool held) {
    if (held == held_) {
        return;
    }
    held_ = held;
    settle_all();
    ChangeLog next;
    if (held && first_look_) {
        // The app came up inside a print: take back what it stored for this one.
        if (const nlohmann::json* stored = Config::get_instance()->try_get_json(store_key_)) {
            const JobStamp then{json_util::read_field<std::string>(*stored, "file").value_or(""),
                                json_util::read_field<int64_t>(*stored, "started").value_or(0)};
            if (same_job(then, stamp())) {
                next = ChangeLog::from_json(*stored);
                spdlog::info("[TuneChanges] Restored this print's changes");
            }
        }
    }
    first_look_ = false;
    log_ = std::move(next);
    review();
    changed();
}

void ChangeTracker::changed() {
    schedule_store();
    if (listener_) {
        listener_();
    }
}

void ChangeTracker::schedule_store() {
    if (store_key_.empty()) {
        return;
    }
    store_timer_.reset(lv_timer_create(
        [](lv_timer_t* timer) {
            static_cast<ChangeTracker*>(lv_timer_get_user_data(timer))->store();
        },
        kStoreDelayMs, this));
}

void ChangeTracker::store() {
    store_timer_.reset();
    Config* config = Config::get_instance();
    nlohmann::json out = nlohmann::json::object();
    if (held_ && !log_.empty()) {
        out = log_.to_json();
        const JobStamp now = stamp();
        out["file"] = now.filename;
        out["started"] = now.started_s;
    }
    const nlohmann::json* stored = config->try_get_json(store_key_);
    if (stored ? *stored == out : out.empty()) {
        return;
    }
    config->set<nlohmann::json>(store_key_, out);
    config->save();
}

} // namespace helix::tune
