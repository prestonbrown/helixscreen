// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AmsBackendHappyHare: drying cycles, the heaters and sensors behind them, and MMU_HEATER.

#include "ams_backend_happy_hare.h"
#include "dryer_request.h"
#include "happy_hare_status_parse.h"
#include "humidity_sensor_types.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "print_lifecycle_state.h" // job_holds_machine
#include "printer_print_state.h"
#include "printer_state.h" // PrinterState: mid-print clear guard

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <map>

namespace helix {

namespace {

/// How long a cycle that appears undescribed waits for its own start's report before
/// HelixScreen asks for one: a console start's report and the frame showing its gates
/// drying arrive within moments of each other, in either order.
constexpr std::time_t kDryReportGraceS = 3;

/// A report query that fails to send is tried this many times in all.
constexpr int kDryReportSendAttempts = 2;

/// How long after a start of ours a frame or an end line may still be about the cycle it
/// replaced.
constexpr std::time_t kOwnStartSettleS = 10;

/// " GATES=<list>", empty for none.
std::string gates_param(const std::vector<int>& gates) {
    std::string csv;
    for (const int gate : gates) {
        csv += (csv.empty() ? " GATES=" : ",") + std::to_string(gate);
    }
    return csv;
}

bool zone_state_live(const std::string& firmware_state) {
    const auto st = helix::printer::zone_drying_state_from_firmware(firmware_state);
    return st == helix::printer::ZoneDryingState::Active ||
           st == helix::printer::ZoneDryingState::Queued;
}

} // namespace

void AmsBackendHappyHare::apply_mmu_drying_locked(const happy_hare::DryingDelta& drying) {
    if (drying.object) {
        const auto& d = *drying.object;
        dryer_info_.supported = true;
        if (d.active) {
            dryer_info_.active = *d.active;
        }
        if (d.current_temp_c) {
            dryer_info_.current_temp_c = *d.current_temp_c;
        }
        if (d.target_temp_c) {
            dryer_info_.target_temp_c = *d.target_temp_c;
        }
        if (d.remaining_min) {
            dryer_info_.remaining_min = *d.remaining_min;
        }
        if (d.duration_min) {
            dryer_info_.duration_min = *d.duration_min;
        }
        if (d.fan_pct) {
            dryer_info_.fan_pct = *d.fan_pct;
        }
        spdlog::trace("[AMS HappyHare] Dryer state (object): active={}, temp={:.1f}°C",
                      dryer_info_.active, dryer_info_.current_temp_c);
    } else if (drying.per_gate) {
        // One word per gate. The array is there with the environment manager, which always
        // loads, so only a configured heater says there is a dryer.
        gate_drying_states_ = *drying.per_gate;
        dryer_info_.active =
            std::any_of(gate_drying_states_.begin(), gate_drying_states_.end(), zone_state_live);
        track_drying_live_locked();
        spdlog::trace("[AMS HappyHare] Dryer state (array): active={}", dryer_info_.active);
    }
}

void AmsBackendHappyHare::track_drying_live_locked() {
    const std::time_t now = now_fn_();
    std::set<int> live_units;
    for (size_t g = 0; g < gate_drying_states_.size(); ++g) {
        if (zone_state_live(gate_drying_states_[g])) {
            live_units.insert(std::max(slots_.unit_for_slot(static_cast<int>(g)), 0));
        }
    }

    const auto gates_live = [this, &live_units](const std::vector<int>& gates) {
        if (gates.empty()) {
            return !live_units.empty();
        }
        return std::any_of(gates.begin(), gates.end(), [this](int g) {
            return g >= 0 && g < static_cast<int>(gate_drying_states_.size()) &&
                   zone_state_live(gate_drying_states_[static_cast<size_t>(g)]);
        });
    };
    for (auto it = reported_dry_cycles_.begin(); it != reported_dry_cycles_.end();) {
        if (gates_live(it->second.report.gates)) {
            it->second.seen_live = true;
            ++it;
        } else if (it->second.seen_live && !own_start_settling_locked(it->first, now)) {
            it = reported_dry_cycles_.erase(it);
        } else {
            ++it;
        }
    }

    for (const int unit : live_units) {
        const auto [watch, began] = dry_units_.try_emplace(unit);
        if (began) {
            watch->second.undescribed_since = now;
            // A cycle nobody here just started is not the one we started before it.
            if (!own_start_settling_locked(unit, now)) {
                forget_own_dry_cycle_locked(unit);
            }
        }
    }
    for (auto it = dry_units_.begin(); it != dry_units_.end();) {
        if (live_units.count(it->first) != 0) {
            ++it;
            continue;
        }
        if (!own_start_settling_locked(it->first, now)) {
            forget_dry_cycle_locked(it->first);
        }
        it = dry_units_.erase(it);
    }
}

bool AmsBackendHappyHare::own_start_settling_locked(int unit, std::time_t now) const {
    const OwnDryClock* own = own_dry_clock_locked(unit);
    return own && now < own->settles_at;
}

const AmsBackendHappyHare::OwnDryClock* AmsBackendHappyHare::own_dry_clock_locked(int unit) const {
    const auto it = unit < 0 ? own_dry_clocks_.begin() : own_dry_clocks_.find(unit);
    return it == own_dry_clocks_.end() ? nullptr : &it->second;
}

void AmsBackendHappyHare::forget_own_dry_cycle_locked(int unit) {
    own_dry_clocks_.erase(unit);
    watch_dryer_locked(unit, DryerInfo{});
}

void AmsBackendHappyHare::forget_dry_cycle_locked(int unit) {
    reported_dry_cycles_.erase(unit);
    reported_dry_cycles_.erase(-1);
    forget_own_dry_cycle_locked(unit);
}

bool AmsBackendHappyHare::dry_cycle_described_locked(int unit) const {
    return reported_dry_cycles_.count(unit) != 0 || reported_dry_cycles_.count(-1) != 0 ||
           own_dry_clocks_.count(unit) != 0;
}

void AmsBackendHappyHare::on_console_text(std::string_view text) {
    if (happy_hare::parse_drying_cycle_ended(text)) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const std::time_t now = now_fn_();
            if (own_start_settling_locked(-1, now)) {
                // The cycle HelixScreen just stopped to start again.
                spdlog::debug("[AMS HappyHare] Drying end while restarting: {}", text);
                return;
            }
            if (dry_units_.size() <= 1) {
                // Ended, so not one to ask about; its drying_state follows.
                for (auto& [unit, w] : dry_units_) {
                    w.undescribed_since = 0;
                }
                reported_dry_cycles_.clear();
                while (!own_dry_clocks_.empty()) {
                    forget_own_dry_cycle_locked(own_dry_clocks_.begin()->first);
                }
            } else {
                // The line names no unit. Forget every report and ask again about the units
                // still drying once drying_state has said which one ended.
                reported_dry_cycles_.clear();
                for (auto& [unit, w] : dry_units_) {
                    w = DryUnitWatch{};
                    w.undescribed_since = now;
                }
            }
        }
        spdlog::info("[AMS HappyHare] Drying cycle ended: {}", text);
        emit_event(EVENT_STATE_CHANGED);
        return;
    }
    const auto report = happy_hare::parse_drying_report(text);
    // A report with nothing readable but its opening line describes nothing.
    if (!report || (!report->remaining_min && !report->time_min && !report->temp_c &&
                    !report->humidity_target)) {
        return;
    }
    const int unit =
        report->gates.empty() ? -1 : unit_index_for_gate(get_system_info(), report->gates.front());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ReportedDryCycle cycle;
        cycle.report = *report;
        if (report->remaining_min) {
            cycle.end_epoch = now_fn_() + static_cast<std::time_t>(*report->remaining_min) * 60;
        }
        // A report that follows the frame showing its gates drying describes a cycle
        // already seen running.
        cycle.seen_live =
            std::any_of(gate_drying_states_.begin(), gate_drying_states_.end(), zone_state_live);
        reported_dry_cycles_[unit] = std::move(cycle);
    }
    spdlog::info("[AMS HappyHare] Drying report (unit {}): {} min left of {}, {}°C, "
                 "humidity target {}",
                 unit, report->remaining_min ? std::to_string(*report->remaining_min) : "?",
                 report->time_min ? std::to_string(*report->time_min) : "?",
                 report->temp_c ? fmt::format("{:.0f}", *report->temp_c) : "?",
                 report->humidity_target ? fmt::format("{:.0f}%", *report->humidity_target)
                                         : "none");
    emit_event(EVENT_STATE_CHANGED);
}

const ReportedDryCycle* AmsBackendHappyHare::reported_dry_cycle_locked(int unit) const {
    if (auto it = reported_dry_cycles_.find(unit); it != reported_dry_cycles_.end()) {
        return &it->second;
    }
    if (auto it = reported_dry_cycles_.find(-1); it != reported_dry_cycles_.end()) {
        return &it->second;
    }
    if (unit < 0 && !reported_dry_cycles_.empty()) {
        return &reported_dry_cycles_.begin()->second;
    }
    return nullptr;
}

void AmsBackendHappyHare::request_dry_report_if_undescribed() {
    std::vector<int> units;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A Happy Hare that publishes `drying` describes every cycle in its status.
        if (!drying_cycles_.empty()) {
            return;
        }
        const std::time_t now = now_fn_();
        for (auto& [unit, w] : dry_units_) {
            if (w.undescribed_since == 0 || w.asked || dry_cycle_described_locked(unit) ||
                now - w.undescribed_since < kDryReportGraceS) {
                continue;
            }
            w.asked = true;
            units.push_back(unit);
        }
    }
    if (units.empty()) {
        return;
    }
    // MMU_HEATER with only a target changes nothing: it prints the running cycle in every
    // console. Not during a print, where some setups run macros on any G-code.
    lifetime_.token().defer("AmsBackendHappyHare::request_dry_report", [this, units] {
        const bool job_running =
            job_running_fn_
                ? job_running_fn_()
                : api_ &&
                      job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
        const auto ask_again = [this](int unit) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (auto it = dry_units_.find(unit); it != dry_units_.end()) {
                it->second.asked = false;
                it->second.undescribed_since = now_fn_();
            }
        };
        for (const int unit : units) {
            if (job_running) {
                ask_again(unit);
                continue;
            }
            spdlog::info("[AMS HappyHare] A drying cycle started elsewhere; asking for its "
                         "report (unit {})",
                         unit);
            std::string target;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                target = heater_suffix_locked(unit);
            }
            if (execute_gcode("MMU_HEATER" + target).success()) {
                continue;
            }
            bool retry = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (auto it = dry_units_.find(unit); it != dry_units_.end()) {
                    retry = ++it->second.failed_sends < kDryReportSendAttempts;
                }
            }
            if (retry) {
                ask_again(unit);
            }
        }
    });
}

bool AmsBackendHappyHare::apply_filament_heater_status(const nlohmann::json& params) {
    // Gather every configured heater object: the scalar primary (shared enclosure)
    // plus any per-gate heaters (EMU). The primary also drives the global dryer
    // model; all of them populate heater_temp_ for per-unit resolution.
    std::vector<std::string> heaters;
    std::string primary;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!filament_heater_name_.empty()) {
            primary = filament_heater_name_;
            heaters.push_back(filament_heater_name_);
        }
        for (const auto& h : filament_heaters_) {
            if (!h.empty())
                heaters.push_back(h);
        }
    }
    if (heaters.empty()) {
        return false;
    }

    bool any = false;
    for (const auto& hname : heaters) {
        // Happy Hare stores the full Klipper object name (e.g. "heater_generic
        // MMU_heater"), which is exactly the Moonraker status key. Use it verbatim so
        // any heater object type HH permits resolves — not only heater_generic.
        const std::string& status_key = hname;
        auto* h_it = helix::json_util::find_object(params, status_key);
        if (h_it == nullptr) {
            continue;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto t = helix::json_util::read_field<float>(*h_it, "temperature")) {
            const float temp = *t;
            heater_temp_[hname] = temp;
            if (hname == primary)
                dryer_info_.current_temp_c = temp;
            any = true;
        }
        if (const auto tg = helix::json_util::read_field<float>(*h_it, "target")) {
            if (hname == primary)
                dryer_info_.target_temp_c = *tg;
        }
    }
    return any;
}

bool AmsBackendHappyHare::apply_environment_sensor_status(const nlohmann::json& params) {
    // Gather every configured env sensor: the scalar shared sensor plus any
    // per-gate sensors (EMU). Each updates sensor_humidity_ keyed by its object
    // name for per-unit resolution in get_system_info().
    std::vector<std::string> sensors;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!environment_sensor_name_.empty())
            sensors.push_back(environment_sensor_name_);
        for (const auto& s : environment_sensors_) {
            if (!s.empty())
                sensors.push_back(s);
        }
    }
    if (sensors.empty()) {
        return false;
    }

    bool any = false;
    for (const auto& sname : sensors) {
        // Candidate object keys carrying temperature/humidity, mirroring Happy Hare's
        // _get_environment_status(): the sensor object itself (it may be a humidity
        // chip directly), plus "<chip> <name>" for each humidity-capable chip, where
        // <name> is the bare second token (e.g. "temperature_sensor box" -> "box").
        std::vector<std::string> candidates;
        candidates.push_back(sname);
        if (auto sp = sname.find(' '); sp != std::string::npos) {
            const std::string bare = sname.substr(sp + 1);
            if (!bare.empty()) {
                for (const auto& chip : helix::sensors::humidity_sensor_chips()) {
                    candidates.push_back(std::string(chip.config_id) + " " + bare);
                }
            }
        }
        bool have_temp = false;
        bool have_hum = false;
        float temp_val = 0.0f;
        float hum_val = 0.0f;
        for (const auto& key : candidates) {
            auto* it = helix::json_util::find_object(params, key);
            if (it == nullptr) {
                continue;
            }
            // Ambient temperature is what HH surfaces for the enclosure when no
            // heater is fitted; capture it so humidity-only enclosures still show a
            // temperature and so the readout never gates humidity on a heater.
            if (!have_temp) {
                if (const auto t = helix::json_util::read_field<float>(*it, "temperature")) {
                    temp_val = *t;
                    have_temp = true;
                }
            }
            if (!have_hum) {
                if (const auto h = helix::json_util::read_field<float>(*it, "humidity")) {
                    hum_val = *h;
                    have_hum = true;
                }
            }
            if (have_temp && have_hum) {
                break;
            }
        }
        if (have_temp || have_hum) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (have_temp) {
                sensor_temp_[sname] = temp_val;
            }
            if (have_hum) {
                sensor_humidity_[sname] = hum_val;
            }
            spdlog::trace("[AMS HappyHare] Env sensor {}: temp={:.1f} (have={}) humidity={:.1f} "
                          "(have={})",
                          sname, temp_val, have_temp, hum_val, have_hum);
            any = true;
        }
    }
    return any;
}

void AmsBackendHappyHare::apply_heater_config(const nlohmann::json& settings,
                                              const nlohmann::json& live_mmu_machine,
                                              const happy_hare::MachineLayout& layout) {
    const auto units = happy_hare::read_machine_units(settings, live_mmu_machine);
    const auto heaters =
        happy_hare::collect_unit_objects(units, happy_hare::UnitObjectKind::Heater);
    const auto sensors =
        happy_hare::collect_unit_objects(units, happy_hare::UnitObjectKind::EnvironmentSensor);
    const bool any_per_gate_heater = std::any_of(heaters.per_gate.begin(), heaters.per_gate.end(),
                                                 [](const std::string& h) { return !h.empty(); });
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!heaters.shared.empty() || any_per_gate_heater) {
            filament_heater_name_ = heaters.shared;
            filament_heaters_ = any_per_gate_heater ? heaters.per_gate : std::vector<std::string>{};
            // A named heater is what a dryer IS, on the shared-enclosure form exactly as
            // on the per-gate one.
            dryer_info_.supported = true;
            spdlog::info("[AMS HappyHare] Filament heater: '{}', per-gate heaters: {}",
                         filament_heater_name_, filament_heaters_.size());
        }
        if (!sensors.shared.empty()) {
            environment_sensor_name_ = sensors.shared;
            spdlog::info("[AMS HappyHare] Environment sensor: {}", environment_sensor_name_);
        }
        lane_environment_sensors_ = sensors.own_per_gate;
        if (std::any_of(sensors.per_gate.begin(), sensors.per_gate.end(),
                        [](const std::string& n) { return !n.empty(); })) {
            environment_sensors_ = sensors.per_gate;
            spdlog::info("[AMS HappyHare] Per-gate environment sensors: {}",
                         environment_sensors_.size());
        }
    }

    // heater_max_temp: [mmu] on v3, the unit's parameters on v4. A number or a
    // numeric string.
    if (const nlohmann::json* v =
            happy_hare::find_config_param(settings, layout, "heater_max_temp")) {
        if (const auto max_temp = happy_hare::read_config_number(v)) {
            std::lock_guard<std::mutex> lock(mutex_);
            // A ceiling, not a capability: Klipper reports configured defaults, so
            // this key is present whether or not a heater is fitted.
            dryer_info_.max_temp_c = *max_temp;
            spdlog::info("[AMS HappyHare] Heater max temp: {:.1f}°C", *max_temp);
            if (*max_temp <= 0.0) {
                spdlog::warn("[AMS HappyHare] heater_max_temp {:.1f}°C is not a ceiling; "
                             "drying is held to {:.0f}°C",
                             *max_temp, DryerInfo{}.max_temp_c);
            } else if (*max_temp < dryer_info_.min_temp_c) {
                spdlog::warn("[AMS HappyHare] heater_max_temp {:.1f}°C is below the {:.0f}°C "
                             "drying floor; any target up to it is accepted",
                             *max_temp, dryer_info_.min_temp_c);
            }
        } else {
            spdlog::warn("[AMS HappyHare] Could not parse heater_max_temp");
        }
    }

    // heater_default_dry_humidity: v4's unit parameters only. Klipper reports the
    // configured default too, so a v4 install always carries it.
    if (const auto humidity = happy_hare::read_config_number(
            happy_hare::find_config_param(settings, layout, "heater_default_dry_humidity"))) {
        std::lock_guard<std::mutex> lock(mutex_);
        dryer_info_.default_humidity_target = *humidity;
        spdlog::info("[AMS HappyHare] Default drying humidity target: {:.1f}%", *humidity);
    }
}

bool AmsBackendHappyHare::unit_has_per_gate_heaters_locked(int unit) const {
    auto per_gate = [](const std::vector<std::string>& heaters) {
        return std::any_of(heaters.begin(), heaters.end(),
                           [](const std::string& h) { return !h.empty(); });
    };
    if (machine_units_.empty()) {
        return filament_heater_name_.empty() && per_gate(filament_heaters_);
    }
    for (int u = 0; u < static_cast<int>(machine_units_.size()); ++u) {
        if ((unit < 0 || u == unit) && per_gate(machine_units_[u].filament_heaters)) {
            return true;
        }
    }
    return false;
}

bool AmsBackendHappyHare::unit_turns_spools_locked(int unit) const {
    // printer.mmu.espooler fills a unit with no eSpooler with '' for each of its gates.
    for (size_t g = 0; g < espooler_per_gate_.size(); ++g) {
        if (espooler_per_gate_[g].empty()) {
            continue;
        }
        if (unit < 0 || unit_index_for_gate(system_info_, static_cast<int>(g)) == unit) {
            return true;
        }
    }
    return false;
}

bool AmsBackendHappyHare::unit_gear_rotates_spool_locked(int unit) const {
    for (int u = 0; u < static_cast<int>(machine_units_.size()); ++u) {
        if ((unit < 0 || u == unit) && machine_units_[u].gear_rotates_spool) {
            return true;
        }
    }
    return false;
}

namespace {
/// Happy Hare 4.2 rotates every empty gate on a shared heater without GATES=,
/// and counts a gear that turns its spool as able to rotate.
constexpr double kSharedHeaterRotationSince = 4.2;
} // namespace

std::optional<DryerInfo> AmsBackendHappyHare::dryer_locked(int unit) const {
    if (!dryer_info_.supported) {
        return std::nullopt;
    }
    DryerInfo out = dryer_info_;
    // A heater_max_temp below the usual floor leaves every target up to it open.
    if (out.max_temp_c > 0.0f && out.max_temp_c < out.min_temp_c) {
        out.min_temp_c = 0.0f;
    }
    // MMU_HEATER TEMP= alone moves a running cycle's target. TIMER= is read only with DRY=1,
    // which a running cycle refuses.
    out.supports_live_temp = true;
    // MMU_HEATER takes HUMIDITY= from Happy Hare 4 on.
    out.supports_humidity_target = is_v4_locked();
    if (!out.supports_humidity_target) {
        out.default_humidity_target.reset();
    }
    // GATES= picks what heats only with a heater per gate. Before 4.2 ROTATE=1 needs that list
    // and an eSpooler; from 4.2 a gear that turns its spool counts, and a shared heater turns
    // the spool of every empty gate with no list.
    out.supports_gate_selection = is_v4_locked() && unit_has_per_gate_heaters_locked(unit);
    if (machine_layout_.since(kSharedHeaterRotationSince)) {
        out.supports_rotation =
            unit_turns_spools_locked(unit) || unit_gear_rotates_spool_locked(unit);
    } else {
        out.supports_rotation = out.supports_gate_selection && unit_turns_spools_locked(unit);
    }

    const OwnDryClock* own = own_dry_clock_locked(unit);
    // Happy Hare's own cycle, when it publishes one, covers a cycle started anywhere.
    if (const auto left = firmware_dry_seconds_left_locked(unit)) {
        out.remaining_min = std::max(static_cast<int>(*left / 60.0), 0);
        if (unit >= 0) {
            const auto& cycle = drying_cycles_[static_cast<size_t>(unit)];
            if (cycle && cycle->time_min) {
                out.duration_min = *cycle->time_min;
            }
            if (cycle) {
                out.cycle_humidity_target = cycle->humidity_target;
            }
        }
    } else if (const ReportedDryCycle* reported = reported_dry_cycle_locked(unit)) {
        // What a report leaves out falls back to the cycle we started, if we did.
        const auto& r = reported->report;
        const std::time_t end = reported->end_epoch > 0 ? reported->end_epoch : own ? own->end : 0;
        out.remaining_min = end > 0 ? dryer_countdown(end, now_fn_()).remaining_min : 0;
        if (r.time_min) {
            out.duration_min = *r.time_min;
        }
        if (!(out.target_temp_c > 0.0f) && r.temp_c) {
            out.target_temp_c = *r.temp_c;
        }
        out.cycle_humidity_target = r.humidity_target ? r.humidity_target
                                    : own             ? own->humidity_target
                                                      : std::nullopt;
    } else if (own) {
        out.remaining_min = dryer_countdown(own->end, now_fn_()).remaining_min;
        out.cycle_humidity_target = own->humidity_target;
    }
    return out;
}

std::optional<double> AmsBackendHappyHare::firmware_dry_seconds_left_locked(int unit) const {
    for (int u = 0; u < static_cast<int>(drying_cycles_.size()); ++u) {
        const auto& cycle = drying_cycles_[static_cast<size_t>(u)];
        if ((unit < 0 || u == unit) && cycle && cycle->end_time) {
            return reactor_seconds_until_locked(cycle->end_time);
        }
    }
    return std::nullopt;
}

std::vector<helix::printer::EnvironmentZone>
AmsBackendHappyHare::get_environment_zones(int unit) const {
    std::vector<std::string> heaters;
    std::vector<std::string> sensors;
    std::vector<std::string> gate_states;
    std::map<std::string, float> heater_temps;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        heaters = filament_heaters_;
        sensors = environment_sensors_;
        gate_states = gate_drying_states_;
        heater_temps = heater_temp_;
    }

    // The scalar form names one heater and one sensor for the whole machine, which the
    // generic walk already models correctly as one zone per unit.
    if (heaters.empty() && sensors.empty()) {
        return AmsBackend::get_environment_zones(unit);
    }

    const AmsSystemInfo info = get_system_info();
    int gate_count = 0;
    for (const AmsUnit& u : info.units) {
        gate_count += u.slot_count;
    }

    auto zones =
        helix::printer::derive_environment_zones(heaters, sensors, gate_count, gate_states);

    // Happy Hare has one target and one clock per cycle, not one per box, so those stay the
    // unit's.
    for (auto& z : zones) {
        z.unit_index = unit_index_for_gate(info, z.gates.empty() ? -1 : z.gates.front());
        if (!z.heater_name.empty()) {
            z.dryer = dryer_info_of(z.unit_index);
            z.dryer.supported = true;
            z.dryer.active = z.state == helix::printer::ZoneDryingState::Active;
            if (auto it = heater_temps.find(z.heater_name); it != heater_temps.end()) {
                z.dryer.current_temp_c = it->second;
            }
        }
    }

    if (unit >= 0) {
        zones.erase(std::remove_if(zones.begin(), zones.end(),
                                   [unit](const helix::printer::EnvironmentZone& z) {
                                       return z.unit_index != unit;
                                   }),
                    zones.end());
    }
    return zones;
}

std::vector<int> AmsBackendHappyHare::unit_gates_locked(int unit) const {
    std::vector<int> gates;
    for (const AmsUnit& u : system_info_.units) {
        for (int i = 0; u.unit_index == unit && i < u.slot_count; ++i) {
            gates.push_back(u.first_slot_global_index + i);
        }
    }
    return gates;
}

std::string AmsBackendHappyHare::heater_suffix_locked(int unit) const {
    // With one unit, no GATES= means every gate that holds a spool.
    const std::vector<int> gates =
        system_info_.units.size() > 1 ? unit_gates_locked(unit) : std::vector<int>{};
    return unit_suffix_locked(unit) + gates_param(gates);
}

AmsError AmsBackendHappyHare::heater_gates_suffix_locked(int unit, const std::vector<int>& gates,
                                                         std::string& suffix) const {
    const std::vector<int> on_unit = unit_gates_locked(unit);
    std::vector<int> named;
    std::copy_if(on_unit.begin(), on_unit.end(), std::back_inserter(named), [&gates](int g) {
        return std::find(gates.begin(), gates.end(), g) != gates.end();
    });
    if (named.empty()) {
        return AmsError{AmsResult::WRONG_STATE, "None of the selected gates exist", "No such gate",
                        "Select a gate on this unit."};
    }
    suffix = unit_suffix_locked(unit) + gates_param(named);
    return AmsErrorHelper::success();
}

AmsError AmsBackendHappyHare::dryer_start_gcode_locked(const DryingRequest& request,
                                                       std::string& gcode) const {
    if (request.unit < 0 && !unit_suffix_locked(kAllUnits).empty()) {
        // UNIT=ALL stops at the first unit with no heater.
        return AmsErrorHelper::not_supported("Drying every unit at once");
    }
    std::string target = heater_suffix_locked(request.unit);
    if (request.rotate && !unit_has_per_gate_heaters_locked(request.unit)) {
        // A shared heater turns the spool of every empty gate only without GATES=.
        target = unit_suffix_locked(request.unit);
    } else if (request.rotate || !request.gates.empty()) {
        // With a heater per gate, ROTATE=1 needs its gates named.
        const std::vector<int> gates =
            request.gates.empty() ? unit_gates_locked(request.unit) : request.gates;
        if (AmsError refused = heater_gates_suffix_locked(request.unit, gates, target);
            !refused.success()) {
            return refused;
        }
    }
    // Happy Hare has no fan speed, and applies its own humidity target when none is named.
    gcode =
        fmt::format("MMU_HEATER DRY=1 TEMP={:.0f} TIMER={}", request.temp_c, request.duration_min);
    if (request.humidity_pct) {
        gcode += fmt::format(" HUMIDITY={:.0f}", *request.humidity_pct);
    }
    if (request.rotate) {
        gcode += " ROTATE=1";
    }
    gcode += target;
    return AmsErrorHelper::success();
}

AmsError AmsBackendHappyHare::dryer_stop_gcode_locked(int unit, std::string& gcode) const {
    if (unit < 0 && !unit_suffix_locked(kAllUnits).empty()) {
        return AmsErrorHelper::not_supported("Drying every unit at once");
    }
    gcode = "MMU_HEATER STOP=1" + heater_suffix_locked(unit);
    return AmsErrorHelper::success();
}

AmsError AmsBackendHappyHare::dryer_stop_gates_gcode_locked(int unit, const std::vector<int>& gates,
                                                            std::string& gcode) const {
    std::string target;
    AmsError named = heater_gates_suffix_locked(unit, gates, target);
    gcode = "MMU_HEATER STOP=1" + target;
    return named;
}

AmsError AmsBackendHappyHare::dryer_retarget_gcode_locked(int unit, float temp_c,
                                                          std::string& gcode) const {
    // TEMP= is raw heater control: it turns on every heater it names, and nothing ends that
    // for a gate no cycle is drying. So it names only the gates drying now.
    std::string target = heater_suffix_locked(unit);
    if (!gate_drying_states_.empty()) {
        std::vector<int> drying;
        for (const int gate : unit_gates_locked(unit)) {
            if (gate < static_cast<int>(gate_drying_states_.size()) &&
                zone_state_live(gate_drying_states_[static_cast<size_t>(gate)])) {
                drying.push_back(gate);
            }
        }
        if (drying.empty()) {
            return AmsError(AmsResult::WRONG_STATE, "No gate of the unit is drying",
                            lv_tr("Dryer is not running"));
        }
        if (is_v4_locked() && unit_has_per_gate_heaters_locked(unit)) {
            target = unit_suffix_locked(unit) + gates_param(drying);
        }
    }
    gcode = fmt::format("MMU_HEATER TEMP={:.0f}", temp_c) + target;
    return AmsErrorHelper::success();
}

void AmsBackendHappyHare::on_dryer_settled_locked(int unit,
                                                  const std::optional<DryingRequest>& start) {
    if (!start) {
        forget_dry_cycle_locked(unit);
        return;
    }
    const std::time_t now = now_fn_();
    own_dry_clocks_[unit] = {now + static_cast<std::time_t>(start->duration_min) * 60,
                             now + kOwnStartSettleS, start->humidity_pct};
}

} // namespace helix
