// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_happy_hare.h"

#include "ams_fault_event.h"
#include "ams_state.h"
#include "core/text_io.h"
#include "fault_path_position.h"
#include "gcode_response_lines.h"
#if HELIX_HAS_AMS_STATISTICS
#include "happy_hare_statistics.h"
#endif
#include "happy_hare_status_parse.h"
#include "humidity_sensor_types.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "notice.h"
#include "printer_discovery.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix {

namespace tio = ::helix::text_io;

namespace {

/// HH's reasons carry raw newlines (it swaps them for ". " only in its own
/// dialog); one-line UI text needs the same.
std::string display_reason(std::string reason) {
    for (auto at = reason.find('\n'); at != std::string::npos; at = reason.find('\n', at)) {
        reason.replace(at, 1, ". ");
    }
    return reason;
}

/// The line HH appends to a clog or tangle reason when FlowGuard raised it
/// (extras/mmu/mmu_controller.py, the clog/tangle handler).
constexpr std::string_view kFlowguardTripLine = "\nFlowGuard trip reason: ";

/// Why FlowGuard tripped, from a fault reason; "" when FlowGuard did not raise it.
std::string flowguard_trip(const std::string& reason) {
    const auto at = reason.find(kFlowguardTripLine);
    if (at == std::string::npos) {
        return {};
    }
    std::string trip = reason.substr(at + kFlowguardTripLine.size());
    if (const auto end = trip.find('\n'); end != std::string::npos) {
        trip.resize(end);
    }
    return trip;
}

/// A fault reason for the recovery popup: one line, with FlowGuard's own
/// account of the trip on a line of its own under it.
std::string fault_detail(const std::string& reason) {
    const std::string trip = flowguard_trip(reason);
    if (trip.empty()) {
        return display_reason(reason);
    }
    std::string rest = reason;
    const auto at = rest.find(kFlowguardTripLine);
    rest.erase(at, kFlowguardTripLine.size() + trip.size());
    return fmt::format("{}\n{}: {}", display_reason(rest), lv_tr("FlowGuard tripped"), trip);
}

/// The console handler that reads MMU_HEATER's drying reports.
constexpr const char* kDryReportHandler = "hh_drying_report";

} // namespace

int AmsBackendHappyHare::unit_index_for_gate(const AmsSystemInfo& info, int gate) {
    const AmsUnit* unit = info.unit_for_slot(gate);
    return unit ? unit->unit_index : -1;
}

nlohmann::json AmsBackendHappyHare::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() != AmsType::HAPPY_HARE) {
        return objects;
    }
    // endless_spool_enabled is the ENABLE bit for endless_spool_groups. Happy Hare
    // ignores a GROUPS= write while it is 0, so an edit sent without reading it first
    // fails silently.
    objects["mmu"] = helix::json_util::string_array(
        {"gate", "tool", "filament", "action", "reason_for_pause", "pause_hint"});
#if HELIX_HAS_PAUSE_COUNTDOWN
    // A pause's deadlines (4.3): when the heater goes off and when the idle timeout fires.
    objects["mmu"].push_back("hotend_off_time");
    objects["mmu"].push_back("idle_timeout_time");
#endif
    for (auto& field : helix::json_util::string_array(
             {"filament_pos", "gate_status", "gate_color_rgb", "gate_color", "gate_material",
              "gate_name", "gate_vendor", "gate_filament_name", "gate_spool_id", "gate_temperature",
              "has_bypass", "num_units", "num_gates", "unit_gate_counts", "unit", "ttg_map",
              "endless_spool_groups", "endless_spool_enabled", "sensors", "bowden_progress",
              "clog_detection_enabled", "encoder", "flowguard", "drying_state",
              "sync_feedback_state", "sync_feedback_bias_modelled", "sync_feedback_bias_raw",
              "sync_feedback_flow_rate", "sync_feedback_enabled", "fans", "sync_drive",
              "spoolman_support", "pending_spool_id", "pending_spool_id_timeout", "gate_td",
              "gate_td1_color", "espooler_active", "espooler", "tangle_prevention",
              "num_toolchanges", "slicer_tool_map", "toolchange_purge_volume", "leds",
              // Gate weights (4.2+), each unit's drying
              // cycle (4.3), MMU_ENABLE, selector homing,
              // the tool a change is loading, and whether
              // a print holds it.
              "gate_remaining_weight", "gate_initial_weight", "drying", "enabled", "is_homed",
              "next_tool", "print_state"})) {
        objects["mmu"].push_back(std::move(field));
    }
#if HELIX_HAS_PATH_SENSORS
    // Path sensors: the sensor a homing move seeks (4.3). The sensors' own readings come
    // from `sensors` and the filament_switch_sensor objects every switch sensor subscribes.
    objects["mmu"].push_back("homing");
#endif
#if HELIX_HAS_AMS_STATISTICS
    // Happy Hare persists its statistics and counters in save_variables and
    // publishes them nowhere else.
    objects["save_variables"] = nullptr;
#endif
    return objects;
}

AmsBackendHappyHare::AmsBackendHappyHare(IMoonrakerAPI* api, IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::HAPPY_HARE;
    system_info_.type_name = "Happy Hare";
    // The enable bit, false until printer.mmu states it.
    system_info_.endless_spool_enabled = false;
    // False until has_bypass confirms it, so no bypass UI appears and then goes.
    system_info_.supports_bypass = false;
    // Happy Hare bypass is always positional (selector moves to bypass position), never a sensor
    system_info_.has_hardware_bypass_sensor = false;
    // Default to TIP_FORM -- Happy Hare's default macro is _MMU_FORM_TIP.
    // Overridden by apply_tip_method_config() once configfile response arrives.
    system_info_.tip_method = TipMethod::TIP_FORM;

    spdlog::debug("[AMS HappyHare] Backend created");
}

// Sensor Ownership (#1054)

bool AmsBackendHappyHare::owns_filament_sensor(const std::string& bare_name,
                                               const helix::PrinterDiscovery& discovery) {
    (void)discovery; // Happy Hare's named sensors are fixed; no discovery needed.
    // Documented HH sensor names that don't carry the "mmu" substring. The
    // keyword-bearing names (v3 mmu_gate / mmu_pre_gate_N / mmu_gear_N, v4
    // mmu_entry_N / mmu_exit_N) are caught by PrinterHardware's substring path.
    return bare_name == "extruder" || bare_name == "toolhead" || bare_name == "filament_tension" ||
           bare_name == "filament_compression";
}

AmsBackendHappyHare::~AmsBackendHappyHare() {
    // Expire queued callbacks before this class's members are destroyed; the
    // base guard itself outlives them.
    lifetime_.invalidate();
}

// Lifecycle Management

void AmsBackendHappyHare::on_started() {
    // Private namespace: Happy Hare's own plugin writes lane_data, so
    // HelixScreen keeps only what the gate map cannot hold in its own.
    open_lane_record_store("happyhare", kOverrideNamespace);

    // Tip method (cutter vs tip-forming), selector type (topology), filament heater
    // and the speed/distance defaults all come from one configfile query.
    query_config_from_printer();

    // Released Happy Hare states a drying cycle's time and settings only in MMU_HEATER's
    // console report, which reaches every client whoever ran the command.
    if (client_) {
        auto token = lifetime_.token();
        client_->register_method_callback(
            "notify_gcode_response", kDryReportHandler, [this, token](const nlohmann::json& msg) {
                // BG THREAD: only a line that can be a report or an end-of-cycle line
                // goes to the main thread; `this` is touched only inside the deferred body.
                std::string text;
                helix::for_each_gcode_response_line(msg, [&text](const std::string& line) {
                    if (line.find("rying") != std::string::npos) {
                        text = line;
                    }
                });
                if (text.empty()) {
                    return;
                }
                token.defer("AmsBackendHappyHare::drying_report",
                            [this, text = std::move(text)] { on_console_text(text); });
            });
    }
}

void AmsBackendHappyHare::on_stopping() {
    if (client_) {
        client_->unregister_method_callback("notify_gcode_response", kDryReportHandler);
    }
}

// stop(), release_subscriptions(), is_running() provided by AmsSubscriptionBackend

// Event System

// set_event_callback() and emit_event() provided by AmsSubscriptionBackend

// State Queries

AmsSystemInfo AmsBackendHappyHare::system_info_locked() const {
    if (!slots_.is_initialized()) {
        AmsSystemInfo bare = system_info_;
#if HELIX_HAS_AMS_DEVICE_EXTRAS
        bare.pending_spool_expires_at = pending_spool_expires_at_locked();
#endif
        return bare;
    }

    auto info = slots_.build_system_info(system_info_);
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    info.pending_spool_expires_at = pending_spool_expires_at_locked();
#endif

    // drying_state is one entry per gate across every unit; a short list leaves the
    // gates past its end Idle.
    for (auto& unit : info.units) {
        for (auto& slot : unit.slots) {
            const int gate = unit.first_slot_global_index + slot.slot_index;
            if (gate >= 0 && gate < static_cast<int>(gate_drying_states_.size())) {
                slot.drying_state =
                    helix::printer::zone_drying_state_from_firmware(gate_drying_states_[gate]);
            }
        }
    }

    // Each unit's own box heater and sensor: the shared one, or the one at its first gate. A unit
    // with a sensor per lane (EMU) shows its active lane's, else its last used lane's. A box may
    // have a sensor and no heater, or the other way round.
    for (auto& unit : info.units) {
        const int gi = unit.first_slot_global_index;

        std::string heater = filament_heater_name_;
        if (heater.empty() && gi >= 0 && gi < static_cast<int>(filament_heaters_.size())) {
            heater = filament_heaters_[gi];
        }
        std::string sensor = environment_sensor_name_;
        if (sensor.empty() && gi >= 0 && gi < static_cast<int>(environment_sensors_.size())) {
            sensor = environment_sensors_[gi];
        }
        // Its configured heater or sensor says the unit reports its climate before any reading.
        unit.reports_climate = !heater.empty() || !sensor.empty();

        // Temperature: prefer a live heater reading, then the env sensor's own
        // ambient temperature (heater-less enclosures), then the global dryer
        // temp (scalar/shared, object-form drying_state).
        float temp = 0.0f;
        bool have_temp = false;
        if (auto t = heater_temp_.find(heater); t != heater_temp_.end()) {
            temp = t->second;
            have_temp = true;
        } else if (auto st = sensor_temp_.find(sensor); st != sensor_temp_.end()) {
            temp = st->second;
            have_temp = true;
        } else if (dryer_info_.current_temp_c > 0.0f) {
            temp = dryer_info_.current_temp_c;
            have_temp = true;
        }

        float humidity = 0.0f;
        bool have_humidity = false;
        if (auto h = sensor_humidity_.find(sensor); h != sensor_humidity_.end()) {
            humidity = h->second;
            have_humidity = true;
        }

        // Surface the unit's environment whenever ANY reading is present: an
        // enclosure can be monitored without a heater at all, and a heater's
        // temperature can arrive after its humidity does.
        if (!have_temp && !have_humidity) {
            continue;
        }

        EnvironmentData env;
        env.temperature_c = temp; // 0 only if humidity-only and no temp source
        if (have_humidity) {
            env.humidity_pct = humidity;
            env.has_humidity = true;
        }
        unit.environment = env;
    }

    // A gate sealed in its own box (EMU) carries its own sensor's reading.
    for (auto& unit : info.units) {
        for (auto& slot : unit.slots) {
            const size_t gate =
                static_cast<size_t>(std::max(unit.first_slot_global_index + slot.slot_index, 0));
            if (gate >= lane_environment_sensors_.size() ||
                lane_environment_sensors_[gate].empty()) {
                continue;
            }
            const std::string& sensor = lane_environment_sensors_[gate];
            const auto t = sensor_temp_.find(sensor);
            const auto h = sensor_humidity_.find(sensor);
            if (t == sensor_temp_.end() && h == sensor_humidity_.end()) {
                continue;
            }
            EnvironmentData env;
            if (t != sensor_temp_.end()) {
                env.temperature_c = t->second;
            }
            if (h != sensor_humidity_.end()) {
                env.humidity_pct = h->second;
                env.has_humidity = true;
            }
            slot.environment = env;
        }
    }

    // A unit whose gates each have their own sensor has no one climate: its chip shows
    // the lane feeding from it, else the lane last used. Neither known shows no reading.
    for (auto& unit : info.units) {
        const int first = unit.first_slot_global_index;
        const int count = static_cast<int>(unit.slots.size());
        const auto has_own_sensor = [&](int gate) {
            return gate >= 0 && gate < static_cast<int>(lane_environment_sensors_.size()) &&
                   !lane_environment_sensors_[gate].empty();
        };
        bool per_lane = false;
        for (int g = first; g < first + count; ++g) {
            per_lane = per_lane || has_own_sensor(g);
        }
        if (!per_lane) {
            continue;
        }
        int shown = -1;
        const int active = system_info_.current_slot;
        if (active >= first && active < first + count) {
            shown = active;
        } else {
            uint64_t newest = 0;
            for (int g = first; g < first + count; ++g) {
                const auto it = gate_selected_order_.find(g);
                if (it != gate_selected_order_.end() && it->second > newest) {
                    newest = it->second;
                    shown = g;
                }
            }
        }
        unit.environment.reset();
        if (const SlotInfo* lane = shown >= 0 ? info.get_slot_global(shown) : nullptr) {
            unit.environment = lane->environment;
            // A lane with its own heater reports that heater's temperature.
            if (unit.environment && shown < static_cast<int>(filament_heaters_.size())) {
                const auto h = heater_temp_.find(filament_heaters_[shown]);
                if (h != heater_temp_.end()) {
                    unit.environment->temperature_c = h->second;
                }
            }
        }
    }

    return info;
}

AmsType AmsBackendHappyHare::get_type() const {
    return AmsType::HAPPY_HARE;
}

bool AmsBackendHappyHare::manages_active_spool() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.spoolman_mode != SpoolmanMode::OFF;
}

SlotInfo* AmsBackendHappyHare::cached_slot_locked(int slot_index) {
    auto* entry = slots_.get_mut(slot_index);
    return entry ? &entry->info : nullptr;
}

void AmsBackendHappyHare::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto it = overrides_.find(slot_index);
    helix::ams::clear_lane_only_identity(slot, it == overrides_.end() ? nullptr : &it->second);
    slot.bed_temp = 0; // only a record states one
}

// get_current_action(), get_current_tool(), get_current_slot(), is_filament_loaded()
// provided by AmsSubscriptionBackend

PathTopology AmsBackendHappyHare::get_topology() const {
    // Type B (VirtualSelector) uses HUB topology (3MS, Box Turtle, Night Owl)
    // Type A (LinearSelector, RotarySelector, ServoSelector) uses LINEAR (ERCF, Tradrack)
    std::lock_guard<std::mutex> lock(mutex_);
    return is_type_b() ? PathTopology::HUB : PathTopology::LINEAR;
}

PathTopology AmsBackendHappyHare::get_unit_topology(int unit_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (unit_index >= 0 && unit_index < static_cast<int>(system_info_.units.size())) {
        return system_info_.units[unit_index].topology;
    }
    return is_type_b() ? PathTopology::HUB : PathTopology::LINEAR;
}

bool AmsBackendHappyHare::is_type_b() const {
    return selector_type_ == "VirtualSelector";
}

bool AmsBackendHappyHare::unit_is_type_b_locked(int unit_index) const {
    if (unit_index >= 0 && unit_index < static_cast<int>(machine_units_.size()) &&
        !machine_units_[unit_index].selector_type.empty()) {
        return machine_units_[unit_index].selector_type == "VirtualSelector";
    }
    return is_type_b();
}

void AmsBackendHappyHare::update_unit_topologies() {
    for (auto& unit : system_info_.units) {
        unit.topology =
            unit_is_type_b_locked(unit.unit_index) ? PathTopology::HUB : PathTopology::LINEAR;
        unit.has_encoder = unit_supports_locked(unit.unit_index, happy_hare::UnitFeature::Encoder);
    }
}

PathSegment AmsBackendHappyHare::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return path_segment_from_happy_hare_pos(filament_pos_);
}

PathSegment AmsBackendHappyHare::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (slot_index == system_info_.current_slot && system_info_.filament_loaded) {
        return path_segment_from_happy_hare_pos(filament_pos_);
    }

    // For non-active slots, check pre-gate sensor first for better visualization
    const auto* entry = slots_.get(slot_index);
    if (entry) {
        const auto* gate = gate_sensor(slot_index);
        if (gate && gate->has_pre_gate_sensor && gate->pre_gate_triggered) {
            return PathSegment::PREP; // Filament detected at pre-gate sensor
        }

        // Fall back to gate_status for slots without pre-gate sensors
        if (entry->info.status == SlotStatus::AVAILABLE ||
            entry->info.status == SlotStatus::FROM_BUFFER) {
            return PathSegment::SPOOL; // Filament at spool ready position
        }
    }

    return PathSegment::NONE;
}

PathSegment AmsBackendHappyHare::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_segment_;
}

bool AmsBackendHappyHare::slot_has_prep_sensor(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* gate = gate_sensor(slot_index);
    return gate != nullptr && gate->has_pre_gate_sensor;
}

// Moonraker Status Update Handling

void AmsBackendHappyHare::handle_status(const nlohmann::json& params) {
    spdlog::trace("[AMS HappyHare] Received status update");

    // Per-gate entry sensor objects are sibling keys. Their presence is known
    // before printer.mmu is applied, so the sensors dict there never treats its
    // selected-gate reading as the only one; their readings are applied after
    // it, once a first frame's gate_status has sized the slots.
    const auto entry_sensors = happy_hare::parse_entry_sensor_objects(params);
    if (!entry_sensors.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        entry_sensor_objects_seen_ = true;
    }
    const nlohmann::json* mmu = json_util::find_object(params, "mmu");
    const bool mmu_present = mmu != nullptr;
    if (mmu_present) {
        const happy_hare::MmuStatusDelta delta = happy_hare::parse_mmu_status(*mmu);
        MmuFrame frame;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            apply_mmu_status_locked(delta, frame);
        }
    }

    if (!entry_sensors.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        apply_entry_sensor_objects_locked(entry_sensors);
    }
#if HELIX_HAS_PATH_SENSORS
    // Every path sensor's own object, after printer.mmu so a bare name reads against the
    // gate this frame selected.
    const auto sensor_objects = happy_hare::parse_path_sensor_objects(params);
    const bool sensor_objects_read = !sensor_objects.empty();
    if (sensor_objects_read) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& r : sensor_objects) {
            // A frame names only the fields that changed: the other is the object's last.
            auto& raw = sensor_object_raw_[r.name];
            raw.detected = r.detected.value_or(raw.detected);
            raw.enabled = r.enabled.value_or(raw.enabled);
            apply_sensor_object_locked(r.name, raw);
        }
    }
#else
    constexpr bool sensor_objects_read = false;
#endif

#if HELIX_HAS_AMS_STATISTICS
    const bool statistics_updated = apply_save_variables(params) | apply_bowden_lengths(params);
#else
    const bool statistics_updated = apply_bowden_lengths(params);
#endif

    // Parse live heater_generic temp/target even when mmu key is absent —
    // Moonraker sends heater updates as sibling keys in the same notification.
    const bool heater_updated = apply_filament_heater_status(params);

    // Parse box humidity from the environment sensor chip (sibling key too).
    const bool humidity_updated = apply_environment_sensor_status(params);

    // Only re-pump downstream sync when this frame actually carried AMS-relevant
    // data; notify_status_update fires for every Klipper object (toolhead, temps,
    // ...), so an unconditional emit here would be a per-frame event storm.
    if (mmu_present || !entry_sensors.empty() || sensor_objects_read || heater_updated ||
        humidity_updated || statistics_updated) {
        emit_event(EVENT_STATE_CHANGED);
    }
    if (mmu_present || heater_updated || humidity_updated) {
        request_dry_report_if_undescribed();
    }
}

bool AmsBackendHappyHare::apply_bowden_lengths(const nlohmann::json& status) {
    const auto* variables = json_util::find_path(status, "save_variables", "variables");
    if (!variables) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<float> lengths = happy_hare::read_bowden_lengths(*variables, machine_units_);
    if (lengths == bowden_lengths_) {
        return false;
    }
    bowden_lengths_ = std::move(lengths);
    spdlog::debug("[AMS HappyHare] Calibrated bowden lengths for {} gates", bowden_lengths_.size());
    return true;
}

#if HELIX_HAS_AMS_STATISTICS
bool AmsBackendHappyHare::apply_save_variables(const nlohmann::json& status) {
    const auto* store = json_util::find_object(status, "save_variables");
    const auto* variables = store ? json_util::find_object(*store, "variables") : nullptr;
    if (!variables) {
        return false; // save_variables is delta-only: no variables member, no news
    }
    // Only Happy Hare's statistics entries: the rest of the file (calibration,
    // gate maps) is not ours to keep a copy of.
    nlohmann::json kept = nlohmann::json::object();
    for (const auto& [key, value] : variables->items()) {
        if (key.rfind("mmu_", 0) == 0 && key.find("statistics") != std::string::npos) {
            kept[key] = value;
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (kept == statistics_variables_) {
        return false;
    }
    statistics_variables_ = std::move(kept);
    return true;
}

helix::AmsStatistics AmsBackendHappyHare::get_statistics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return happy_hare::read_statistics(statistics_variables_, machine_units_);
}

AmsError AmsBackendHappyHare::reset_counter(const std::string& id) {
    const std::string gcode = happy_hare::counter_reset_gcode(id);
    if (gcode.empty()) {
        return AmsErrorHelper::not_supported("Counter reset");
    }
    return execute_gcode(gcode);
}

#endif // HELIX_HAS_AMS_STATISTICS

#if HELIX_HAS_PAUSE_COUNTDOWN
// ESP32_STUB_OK: declared only with HELIX_HAS_PAUSE_COUNTDOWN, which the firmware sets to 0
helix::PauseCountdown AmsBackendHappyHare::get_pause_countdown() const {
    std::lock_guard<std::mutex> lock(mutex_);
    helix::PauseCountdown out;
    out.heater_off_s = helix::whole_seconds_left(reactor_seconds_until_locked(hotend_off_time_));
    out.idle_timeout_s =
        helix::whole_seconds_left(reactor_seconds_until_locked(idle_timeout_time_));
    return out;
}
#endif // HELIX_HAS_PAUSE_COUNTDOWN

void AmsBackendHappyHare::apply_mmu_status_locked(const happy_hare::MmuStatusDelta& delta,
                                                  MmuFrame& frame) {
    // reason_for_pause is empty exactly when no fault stands, so the fault edge
    // at the tail needs the state this frame started from, before the selector
    // step rewrites it.
    frame.was_faulted = !reason_for_pause_.empty();
    // Only v4 publishes tangle_prevention: the frame names the layout before
    // the connect-time query answers.
    if (delta.telemetry.v4_marker && !machine_layout_.v4) {
        machine_layout_.v4 = true;
        sync_extras_fields_locked();
    }

    apply_mmu_selector_locked(delta.core);
    apply_mmu_path_locked(delta.core);
    apply_mmu_topology_locked(delta.topology);
    apply_gate_status_locked(delta.identity);
    apply_gate_appearance_locked(delta.identity);
    apply_gate_binding_locked(delta);
    apply_mmu_telemetry_locked(delta.telemetry);
    apply_mmu_sensors_locked(delta);
#if HELIX_HAS_PAUSE_COUNTDOWN
    if (delta.hotend_off_time) {
        hotend_off_time_ = *delta.hotend_off_time;
    }
    if (delta.idle_timeout_time) {
        idle_timeout_time_ = *delta.idle_timeout_time;
    }
#endif
    converge_mmu_locked(frame);
    show_action_locked(delta.core.action);
    refresh_lane_motion_locked(); // from the action word just taken
    refresh_bowden_travel_locked();
}

void AmsBackendHappyHare::show_action_locked(const std::optional<std::string>& word) {
    AmsAction action = job_.reported();
    if (word) {
        bool recognized = true;
        action = ams_action_from_string(*word, &recognized);
        action_word_ = *word;
        // A known word leaves the detail empty, so AmsState shows it translated.
        system_info_.operation_detail = recognized ? std::string() : *word;
        spdlog::trace("[AMS HappyHare] Action: {} ({})", ams_action_to_string(action), *word);
        sync_narration_step(action);
        if (job_.running()) {
            job_moved_ = job_moved_ || action != AmsAction::IDLE;
            if (ams_action_is_filament_operation(action)) {
                job_phase_ = action;
            } else if (action == AmsAction::IDLE || action == AmsAction::SELECTING ||
                       action == AmsAction::RESETTING || action == AmsAction::CHECKING) {
                // Happy Hare goes Idle between the phases of one command and homes, selects
                // and checks inside it, so the filament's own phase stands through those.
                action = job_phase_;
            }
        }
    }

    // next_tool names the change under way; its gate is where that load is headed. In a
    // print Happy Hare clears it when the change completes and at the print's start, so it
    // stands through the park and the Idle between a change's phases. Outside a print a
    // failed change leaves it set while the MMU sits idle, so there the target shows only
    // while the firmware moves filament or selects a gate.
    const std::vector<int>& ttg = system_info_.tool_to_slot_map;
    const bool moving = ams_action_is_filament_operation(action) || action == AmsAction::SELECTING;
    const bool changing =
        (hh_in_print_ || moving) && next_tool_ >= 0 && next_tool_ < static_cast<int>(ttg.size());
    system_info_.pending_target_tool = changing ? next_tool_ : -1;
    report_action_locked(action, changing ? ttg[static_cast<size_t>(next_tool_)] : -1,
                         action_word_);
}

void AmsBackendHappyHare::refresh_bowden_travel_locked() {
    // bowden_progress is Happy Hare's own share of the bowden holding filament during
    // a bowden move: it counts up on a load and down on an unload.
    const int gate = system_info_.current_slot;
    const bool moving =
        job_.reported() == AmsAction::LOADING || job_.reported() == AmsAction::UNLOADING;
    const float length = gate >= 0 && gate < static_cast<int>(bowden_lengths_.size())
                             ? bowden_lengths_[static_cast<size_t>(gate)]
                             : -1.0F;
    if (!moving || bowden_progress_ < 0 || length <= 0.0F) {
        system_info_.bowden_travel.reset();
        return;
    }
    system_info_.bowden_travel = AmsSystemInfo::BowdenTravel{
        static_cast<int>(std::lround(length * static_cast<float>(bowden_progress_) / 100.0F)),
        static_cast<int>(std::lround(length))};
}

AmsError AmsBackendHappyHare::link_refusal() const {
    if (!mmu_enabled_.load()) {
        return AmsErrorHelper::system_disabled("Happy Hare disabled (MMU ENABLE=0)");
    }
    return AmsErrorHelper::success();
}

bool AmsBackendHappyHare::unit_enable_offered() const {
    return !mmu_enabled_.load();
}

AmsError AmsBackendHappyHare::enable_unit() {
    // ENABLE=1 reinitializes the MMU and runs its bootup tasks, which can recover the
    // filament position, home the selector and select a gate: never under a job, paused
    // included, since the reinit also resets the tool and gate it has selected.
    if (auto refused = refuse_if_printing(/*paused_blocks=*/true); !refused.success()) {
        return refused;
    }
    spdlog::info("[AMS HappyHare] Enabling the MMU");
    return execute_gcode("MMU ENABLE=1");
}

void AmsBackendHappyHare::refresh_lane_motion_locked() {
    // Happy Hare moves a gate's filament on its own while it preloads a spool just inserted
    // (MMU_PRELOAD, the gate sensor's insert) or checks its gates: both drive the selected gate
    // toward the gate sensor. A load or unload is the operation, not this.
    const bool drives = action_word_ == "Preload" || action_word_ == "Checking";
    for (int i = 0; i < slots_.slot_count(); ++i) {
        auto* entry = slots_.get_mut(i);
        if (!entry)
            continue;
        const LaneDrive drive =
            drives && i == system_info_.current_slot ? LaneDrive::Feeding : LaneDrive::Idle;
        entry->info.motion = lane_motion_for(drive, entry->info.status != SlotStatus::EMPTY);
    }
}

ams::Observation& AmsBackendHappyHare::gate_reading_locked(int gate) {
    // One gate's standing identity record, created on first mention. Every
    // block of the parse amends a record that outlives the frame and the tail
    // files it once, because one ingest replaces that source's record whole.
    auto it = gate_readings_.find(gate);
    if (it == gate_readings_.end()) {
        it = gate_readings_.emplace(gate, ams::Observation(ams::ObservationSource::Firmware)).first;
    }
    return it->second;
}

void AmsBackendHappyHare::apply_mmu_selector_locked(const happy_hare::MmuCoreDelta& core) {
    // printer.mmu.gate: -1 = no gate selected, -2 = bypass
    if (core.gate) {
        system_info_.current_slot = *core.gate;
        if (*core.gate >= 0) {
            gate_selected_order_[*core.gate] = ++gate_selected_counter_;
        }
        spdlog::trace("[AMS HappyHare] Current slot: {}", system_info_.current_slot);
    }

    if (core.tool) {
        system_info_.current_tool = *core.tool;
        spdlog::trace("[AMS HappyHare] Current tool: {}", system_info_.current_tool);
    }

    if (core.enabled) {
        if (mmu_enabled_.exchange(*core.enabled) != *core.enabled) {
            spdlog::info("[AMS HappyHare] MMU {}", *core.enabled ? "enabled" : "disabled");
        }
    }
    if (core.is_homed) {
        system_info_.selector_homed = *core.is_homed;
    }
    if (core.next_tool) {
        next_tool_ = *core.next_tool;
    }
    if (core.in_print) {
        hh_in_print_ = *core.in_print;
    }

    // printer.mmu.filament: "Loaded" or "Unloaded"
    if (core.filament_loaded) {
        system_info_.filament_loaded = *core.filament_loaded;
        spdlog::trace("[AMS HappyHare] Filament loaded: {}", system_info_.filament_loaded);
    }

    // reason_for_pause: descriptive error message from Happy Hare. HH publishes
    // it only while print_state is pause_locked or paused and "" once the pause
    // ends (resume or cancel), so its emptiness is the fault state.
    if (core.reason_for_pause) {
        reason_for_pause_ = *core.reason_for_pause;
        spdlog::trace("[AMS HappyHare] Reason for pause: {}", reason_for_pause_);
    }
    // pause_hint: what to do next about that reason (v4.2+). It describes the
    // pause, so it ends with the reason even in a frame that leaves it out.
    if (core.pause_hint) {
        pause_hint_ = *core.pause_hint;
    }
    if (reason_for_pause_.empty()) {
        pause_hint_.clear();
    }
}

void AmsBackendHappyHare::apply_mmu_path_locked(const happy_hare::MmuCoreDelta& core) {
    // filament_pos: Happy Hare's 0-10 path state (path_segment_from_happy_hare_pos())
    if (core.filament_pos) {
        filament_pos_ = *core.filament_pos;
        spdlog::trace("[AMS HappyHare] Filament pos: {} -> {}", filament_pos_,
                      path_segment_to_string(path_segment_from_happy_hare_pos(filament_pos_)));

        refresh_hub_sensors_locked();
    }

    // bowden_progress (v4): 0-100 = loading progress percentage, -1 = not
    // applicable
    if (core.bowden_progress) {
        bowden_progress_ = *core.bowden_progress;
        spdlog::trace("[AMS HappyHare] Bowden progress: {}%", bowden_progress_);
    }

    // has_bypass: not all MMU types support bypass (e.g., ERCF/Tradrack do,
    // BoxTurtle does not)
    if (core.has_bypass) {
        status_has_bypass_ = *core.has_bypass;
        apply_bypass_support_locked();
    } else if (!bypass_support_seen_ && !is_v4_locked()) {
        // No version we know leaves the field out; one that does keeps its bypass.
        bypass_support_seen_ = true;
        system_info_.supports_bypass = true;
        spdlog::warn("[AMS HappyHare] No has_bypass field in mmu status; assuming supported");
    }
}

void AmsBackendHappyHare::refresh_hub_sensors_locked() {
    // The unit's exit sensor reads filament from the moment it homes there, on
    // the unit whose range holds the current gate.
    const bool past_hub = path_segment_from_happy_hare_pos(filament_pos_) >= PathSegment::OUTPUT;
    const int slot = system_info_.current_slot;
    for (auto& unit : system_info_.units) {
        unit.hub_sensor_triggered = past_hub && slot >= unit.first_slot_global_index &&
                                    slot < unit.first_slot_global_index + unit.slot_count;
    }
}

void AmsBackendHappyHare::apply_bypass_support_locked() {
    // v3 derives has_bypass from [mmu_machine] has_bypass, 0 for mmu_vendor "Other", and on
    // type-A selectors also wants a calibrated bypass offset, so a machine with a bypass can say
    // false. v4 publishes a constant true and puts each unit's answer on mmu_machine, so until
    // the connect-time query names its units a v4 frame asserts nothing. Logged at info: this
    // flag alone removes the bypass UI.
    const std::optional<bool> has_bypass =
        is_v4_locked() ? machine_layout_.has_bypass : status_has_bypass_;
    if (!has_bypass) {
        return;
    }
    if (!bypass_support_seen_ || *has_bypass != system_info_.supports_bypass) {
        spdlog::info("[AMS HappyHare] Bypass supported: {}", *has_bypass);
        bypass_support_seen_ = true;
    }
    system_info_.supports_bypass = *has_bypass;
}

void AmsBackendHappyHare::apply_mmu_topology_locked(const happy_hare::MmuTopologyDelta& topology) {
    // num_units, for multi-unit Happy Hare setups
    if (topology.num_units) {
        num_units_ = *topology.num_units;
        spdlog::trace("[AMS HappyHare] Number of units: {}", num_units_);
    }

    // Per-unit gate counts: a dissimilar multi-unit setup such as a 6-gate ERCF
    // plus a 4-gate Box Turtle names them as a "6,4" string, a single unit as an
    // integer, the config format as an array.
    if (topology.gate_counts) {
        per_unit_gate_counts_ = *topology.gate_counts;
        spdlog::debug("[AMS HappyHare] Per-unit gate counts: {}", per_unit_gate_counts_.size());
    }

    // Active unit (v4)
    if (topology.active_unit) {
        active_unit_ = *topology.active_unit;
        spdlog::trace("[AMS HappyHare] Active unit: {}", active_unit_);
    }
}

void AmsBackendHappyHare::apply_gate_status_locked(const happy_hare::GateIdentityDelta& identity) {
    // gate_status: -1 = unknown, 0 = empty, 1 = available, 2 = from_buffer
    if (!identity.gate_status) {
        return;
    }
    const auto& gate_status = *identity.gate_status;
    const int gate_count = static_cast<int>(gate_status.size());

    if (!slots_.is_initialized() && gate_count > 0) {
        initialize_slots(gate_count);
    }

    if (gate_status_raw_.size() != gate_status.size()) {
        gate_status_raw_.assign(gate_status.size(), -1);
    }
    for (size_t i = 0; i < gate_status.size(); ++i) {
        if (gate_status[i]) {
            gate_status_raw_[i] = *gate_status[i];
        }
    }
}

void AmsBackendHappyHare::apply_gate_appearance_locked(
    const happy_hare::GateIdentityDelta& identity) {
    // gate_color_rgb wins over the gate_color hex fallback whenever it painted
    // a gate.
    bool colors_parsed = false;
    if (identity.color_rgb) {
        const auto& colors = *identity.color_rgb;
        for (size_t i = 0; i < colors.size(); ++i) {
            auto* entry = slots_.get_mut(static_cast<int>(i));
            if (!entry || !colors[i]) {
                continue;
            }
            const uint32_t rgb = *colors[i];
            entry->info.color_rgb = rgb;
            gate_reading_locked(static_cast<int>(i)).color_rgb = rgb;
            colors_parsed = true;
        }
    }

    // gate_color hex strings. An empty entry is a gate with no color; one that will not read
    // leaves the last readable word.
    if (!colors_parsed && identity.color) {
        const auto& colors = *identity.color;
        for (size_t i = 0; i < colors.size(); ++i) {
            auto* entry = slots_.get_mut(static_cast<int>(i));
            if (!entry || !colors[i]) {
                continue;
            }
            const auto& color = *colors[i];
            const int gate = static_cast<int>(i);
            if (color.kind == ams::ColorReadingKind::Observed) {
                entry->info.color_rgb = color.rgb;
                gate_reading_locked(gate).color_rgb = color.rgb;
            } else if (color.kind == ams::ColorReadingKind::Cleared) {
                entry->info.color_rgb = kAmsDefaultSlotColor;
                gate_reading_locked(gate).color_rgb.reset();
            }
        }
    }

    // gate_material: strings like "PLA", "PETG", "ABS"
    if (identity.material) {
        const auto& materials = *identity.material;
        for (size_t i = 0; i < materials.size(); ++i) {
            auto* entry = slots_.get_mut(static_cast<int>(i));
            if (!entry || !materials[i]) {
                continue;
            }
            const std::string& material = *materials[i];
            const int gate = static_cast<int>(i);
            entry->info.material = material;
            auto& reading = gate_reading_locked(gate);
            if (material.empty()) {
                reading.material.reset();
            } else {
                reading.material = material;
            }
        }
    }

    // gate_vendor (v4): the gate map's filament vendor, which lands on the
    // lane as its brand.
    if (identity.vendor) {
        const auto& vendors = *identity.vendor;
        for (size_t i = 0; i < vendors.size(); ++i) {
            if (!slots_.get(static_cast<int>(i)) || !vendors[i]) {
                continue;
            }
            const std::string& vendor = *vendors[i];
            const int gate = static_cast<int>(i);
            auto& reading = gate_reading_locked(gate);
            if (vendor.empty()) {
                reading.brand.reset();
            } else {
                reading.brand = vendor;
            }
        }
    }
}

void AmsBackendHappyHare::apply_gate_binding_locked(const happy_hare::MmuStatusDelta& delta) {
    const auto& identity = delta.identity;

    // gate_spool_id (v4): per-gate Spoolman spool IDs, which enable weight
    // polling and fill gauges
    if (identity.spool_id) {
        const auto& spool_ids = *identity.spool_id;
        for (size_t i = 0; i < spool_ids.size(); ++i) {
            auto* entry = slots_.get_mut(static_cast<int>(i));
            if (!entry || !spool_ids[i]) {
                continue;
            }
            const int id = *spool_ids[i];
            entry->info.spoolman_id = (id > 0) ? id : 0;
            auto& reading = gate_reading_locked(static_cast<int>(i));
            // A gate moved to another spool keeps nothing the previous one's
            // details stated.
            const int previous = reading.spoolman_id.value_or(0);
            if (previous > 0 && previous != std::max(id, 0)) {
                retire_departed_weights_locked(static_cast<int>(i));
            }
            // Happy Hare writes 0 for a gate with no spool, which unlinks the
            // gate rather than naming a spool numbered zero.
            if (id > 0) {
                reading.spoolman_id = id;
            } else {
                reading.spoolman_id.reset();
            }
        }
        spdlog::trace("[AMS HappyHare] Parsed gate_spool_id for {} gates", spool_ids.size());
    }

    // gate_remaining_weight / gate_initial_weight (4.2): the gate map's own
    // weights in net grams. -1 is Happy Hare not knowing, which leaves the
    // weight to whatever else knows it.
    const auto file_weights = [this](const happy_hare::GateArray<int>& weights,
                                     std::optional<float> ams::Observation::*field) {
        if (!weights) {
            return;
        }
        for (size_t i = 0; i < weights->size(); ++i) {
            const auto& grams = (*weights)[i];
            if (!grams || !slots_.get(static_cast<int>(i))) {
                continue;
            }
            auto& reading = gate_reading_locked(static_cast<int>(i));
            if (*grams >= 0) {
                reading.*field = static_cast<float>(*grams);
            } else {
                (reading.*field).reset();
            }
        }
    };
    file_weights(identity.remaining_weight, &ams::Observation::remaining_weight_g);
    file_weights(identity.initial_weight, &ams::Observation::total_weight_g);
    const auto keep_raw = [](const happy_hare::GateArray<int>& weights, std::vector<int>& raw) {
        if (!weights) {
            return;
        }
        raw.resize(std::max(raw.size(), weights->size()), -1);
        for (size_t i = 0; i < weights->size(); ++i) {
            if ((*weights)[i]) {
                raw[i] = *(*weights)[i];
            }
        }
    };
    keep_raw(identity.remaining_weight, gate_map_remaining_raw_);
    keep_raw(identity.initial_weight, gate_map_initial_raw_);
    if (identity.remaining_weight || identity.initial_weight) {
        migrate_record_weights_locked();
    }

    // gate_temperature (v4): per-gate nozzle temperature recommendations
    if (identity.temperature) {
        const auto& gate_temps = *identity.temperature;
        for (size_t i = 0; i < gate_temps.size(); ++i) {
            auto* entry = slots_.get_mut(static_cast<int>(i));
            if (entry && gate_temps[i]) {
                entry->info.nozzle_temp_min = *gate_temps[i];
                entry->info.nozzle_temp_max = *gate_temps[i];
            }
        }
        spdlog::trace("[AMS HappyHare] Parsed gate_temperature for {} gates", gate_temps.size());
    }

    // gate_td / gate_td1_color: the TD-1 scanner's measurement, advisory only.
    if (identity.td1_color) {
        const auto& colors = *identity.td1_color;
        for (size_t i = 0; i < colors.size(); ++i) {
            auto* entry = slots_.get_mut(static_cast<int>(i));
            if (!entry || !colors[i]) {
                continue;
            }
            if (colors[i]->kind == ams::ColorReadingKind::Observed) {
                entry->info.scanned_color_rgb = colors[i]->rgb;
            } else if (colors[i]->kind == ams::ColorReadingKind::Cleared) {
                entry->info.scanned_color_rgb.reset();
            }
        }
    }
    if (identity.td) {
        const auto& tds = *identity.td;
        for (size_t i = 0; i < tds.size(); ++i) {
            if (auto* entry = slots_.get_mut(static_cast<int>(i))) {
                entry->info.scanned_td = tds[i].value_or(-1.0f);
            }
        }
    }

    // A gate's name is its gate_name, else its gate_filament_name (all EMU and 4.x publish), an
    // empty one clearing it. Never judged on SlotInfo::color_name, which holds a user's edit.
    std::set<int> named;
    const auto keep_names = [&](const happy_hare::GateArray<std::string>& names,
                                std::vector<std::string>& kept) {
        if (!names) {
            return;
        }
        kept.resize(std::max(kept.size(), names->size()));
        for (size_t i = 0; i < names->size(); ++i) {
            if ((*names)[i]) {
                kept[i] = *(*names)[i];
                named.insert(static_cast<int>(i));
            }
        }
    };
    keep_names(identity.name, gate_name_raw_);
    keep_names(identity.filament_name, gate_filament_name_raw_);
    for (int gate : named) {
        auto* entry = slots_.get_mut(gate);
        if (!entry) {
            continue;
        }
        const auto kept = [gate](const std::vector<std::string>& names) {
            return static_cast<size_t>(gate) < names.size() ? names[static_cast<size_t>(gate)]
                                                            : std::string();
        };
        const std::string gate_name = kept(gate_name_raw_);
        const std::string name = gate_name.empty() ? kept(gate_filament_name_raw_) : gate_name;
        entry->info.color_name = name;
        auto& reading = gate_reading_locked(gate);
        if (name.empty()) {
            reading.spool_name.reset();
        } else {
            reading.spool_name = name;
        }
    }

    if (delta.topology.ttg_map) {
        system_info_.tool_to_slot_map = *delta.topology.ttg_map;
        slots_.set_tool_map(*delta.topology.ttg_map,
                            helix::printer::SlotRegistry::MappingSource::Firmware);
    }

    // endless_spool_groups, when the MMU names them
    if (identity.endless_spool_group) {
        const auto& groups = *identity.endless_spool_group;
        for (size_t i = 0; i < groups.size(); ++i) {
            auto* entry = slots_.get_mut(static_cast<int>(i));
            if (entry && groups[i]) {
                entry->info.endless_spool_group = *groups[i];
            }
        }
    }
}

void AmsBackendHappyHare::apply_mmu_telemetry_locked(const happy_hare::MmuTelemetryDelta& t) {
    // Happy Hare v4 extended status fields

    // v4's per-gate list wins over the deprecated single value; the selected
    // gate may move without it. v3's list holds only the gates fitted with an
    // eSpooler, so there it lines up with gate numbers only when every gate is.
    if (t.espooler) {
        espooler_per_gate_ = *t.espooler;
    }
    const bool list_is_per_gate =
        !espooler_per_gate_.empty() &&
        (is_v4_locked() || static_cast<int>(espooler_per_gate_.size()) == slots_.slot_count());
    if (list_is_per_gate) {
        const int gate = system_info_.current_slot;
        system_info_.espooler_state =
            (gate >= 0 && gate < static_cast<int>(espooler_per_gate_.size()))
                ? espooler_per_gate_[gate]
                : std::string{};
        espooler_active_ = system_info_.espooler_state;
    } else if (t.espooler_active) {
        system_info_.espooler_state = *t.espooler_active;
        espooler_active_ = system_info_.espooler_state;
        spdlog::trace("[AMS HappyHare] eSpooler state: {}", system_info_.espooler_state);
    }
    system_info_.spool_motor = happy_hare::spool_motor_action(system_info_.espooler_state);

    if (t.sync_feedback_state) {
        system_info_.sync_feedback_state = *t.sync_feedback_state;
        system_info_.system_buffer_motion =
            happy_hare::sync_feedback_motion(system_info_.sync_feedback_state);
        system_info_.buffer_feedback =
            happy_hare::sync_feedback_control(system_info_.sync_feedback_state);
        spdlog::trace("[AMS HappyHare] Sync feedback: {}", system_info_.sync_feedback_state);
    }

    if (t.sync_feedback_bias) {
        system_info_.sync_feedback_bias = *t.sync_feedback_bias;
        spdlog::trace("[AMS HappyHare] Sync feedback bias (modelled): {:.3f}",
                      system_info_.sync_feedback_bias);
    }

    if (t.sync_feedback_bias_raw) {
        system_info_.sync_feedback_bias_raw = *t.sync_feedback_bias_raw;
        spdlog::trace("[AMS HappyHare] Sync feedback bias (raw): {:.3f}",
                      system_info_.sync_feedback_bias_raw);
    }

    // v4 publishes null for the selected unit's missing buffer: no reading, so
    // the "unavailable" sentinel rather than the last unit's value.
    constexpr float kBiasUnavailable = -2.0f;
    if (t.sync_feedback_bias_null) {
        system_info_.sync_feedback_bias = kBiasUnavailable;
    }
    if (t.sync_feedback_bias_raw_null) {
        system_info_.sync_feedback_bias_raw = kBiasUnavailable;
    }
    // Null while the selected unit has no buffer: its controls go with it.
    if (t.sync_feedback_enabled) {
        sync_feedback_enabled_ = *t.sync_feedback_enabled;
    } else if (t.sync_feedback_enabled_null) {
        sync_feedback_enabled_.reset();
    }
    if (t.fans) {
        fan_units_ = *t.fans;
    }

    if (t.sync_drive) {
        system_info_.sync_drive = *t.sync_drive;
        spdlog::trace("[AMS HappyHare] Sync drive: {}", system_info_.sync_drive);
    }

    // Clog detection mode: 0=off, 1=manual, 2=auto. v3 publishes it as
    // clog_detection_enabled; v4 sends that as a constant false and carries the
    // configured mode as flowguard.encoder_mode on any unit with an encoder.
    // encoder.detection_mode is not it: that is the encoder's runtime state,
    // static until FlowGuard activates.
    std::optional<int> clog_mode = t.clog_detection_enabled;
    if (!clog_mode && t.flowguard) {
        clog_mode = t.flowguard->encoder_mode;
    }
    if (clog_mode) {
        system_info_.clog_detection = *clog_mode;
        system_info_.encoder_info.detection_mode = system_info_.clog_detection;
        system_info_.encoder_info.enabled = (system_info_.clog_detection > 0);
        spdlog::trace("[AMS HappyHare] Clog detection: {}", system_info_.clog_detection);
    }

    if (t.encoder) {
        const auto& encoder = *t.encoder;
        if (encoder.flow_rate) {
            system_info_.encoder_info.flow_rate = *encoder.flow_rate;
            // encoder_flow_rate mirrors encoder_info.flow_rate for readers of the top-level
            // field, such as the buffer status modal.
            system_info_.encoder_flow_rate = system_info_.encoder_info.flow_rate;
            spdlog::trace("[AMS HappyHare] Encoder flow rate: {}", system_info_.encoder_flow_rate);
        }
        if (encoder.desired_headroom) {
            system_info_.encoder_info.desired_headroom = *encoder.desired_headroom;
        }
        if (encoder.detection_length) {
            system_info_.encoder_info.detection_length = *encoder.detection_length;
        }
        if (encoder.headroom) {
            system_info_.encoder_info.headroom = *encoder.headroom;
        }
        if (encoder.min_headroom) {
            system_info_.encoder_info.min_headroom = *encoder.min_headroom;
        }
        spdlog::trace("[AMS HappyHare] Encoder: headroom={:.1f}/{:.1f} min={:.1f}",
                      system_info_.encoder_info.headroom,
                      system_info_.encoder_info.detection_length,
                      system_info_.encoder_info.min_headroom);
    }

    if (t.flowguard) {
        const auto& fg = *t.flowguard;
        auto& info = system_info_.flowguard_info;
        if (!fg.buffer_data) {
            info.enabled = false;
        } else if (fg.enabled) {
            info.enabled = *fg.enabled;
        }
        if (fg.active) {
            info.active = *fg.active;
        }
        if (fg.trigger) {
            info.trigger = *fg.trigger;
        }
        if (fg.level) {
            info.level = *fg.level;
        }
        if (fg.max_clog) {
            info.max_clog = *fg.max_clog;
        }
        if (fg.max_tangle) {
            info.max_tangle = *fg.max_tangle;
        }
        if (fg.reason) {
            info.reason = *fg.reason;
        } else if (fg.trigger && fg.trigger->empty()) {
            info.reason.clear();
        }
        if (fg.encoder_mode) {
            flowguard_encoder_mode_ = *fg.encoder_mode;
        }
        if (fg.enabled) {
            flowguard_setting_ = *fg.enabled;
        }
        flowguard_has_encoder_ = fg.encoder_mode.has_value();
        spdlog::trace("[AMS HappyHare] Flowguard: enabled={} active={} trigger={} level={:.2f}",
                      info.enabled, info.active, info.trigger, info.level);
    }

    if (t.tangle_prevention) {
        auto& tp = system_info_.tangle_prevention;
        const auto& d = *t.tangle_prevention;
        tp.present = true;
        tp.enabled = d.enabled.value_or(tp.enabled);
        tp.active = d.active.value_or(tp.active);
        tp.boosted = d.boosted.value_or(tp.boosted);
        tp.threshold = d.threshold.value_or(tp.threshold);
        tp.release = d.release.value_or(tp.release);
    } else if (t.v4_marker) {
        // null: the selected unit has no buffer
        system_info_.tangle_prevention = {};
    }

    // A null flowguard or encoder is a selected unit without that hardware; the
    // clog meter picks its source on these flags.
    if (t.flowguard_null) {
        system_info_.flowguard_info.enabled = false;
        flowguard_setting_.reset();
        flowguard_has_encoder_ = false;
    }
    if (t.encoder_null) {
        system_info_.encoder_info.enabled = false;
    }

    // leds.unit0.exit_effect (v4)
    if (t.led_exit_effect) {
        led_exit_effect_ = *t.led_exit_effect;
        spdlog::trace("[AMS HappyHare] LED exit effect: {}", led_exit_effect_);
    }

    if (t.sync_feedback_flow_rate) {
        system_info_.sync_feedback_flow_rate = *t.sync_feedback_flow_rate;
        spdlog::trace("[AMS HappyHare] Sync feedback flow rate: {:.1f}",
                      system_info_.sync_feedback_flow_rate);
    }

    if (t.toolchange_purge_volume) {
        system_info_.toolchange_purge_volume = *t.toolchange_purge_volume;
        spdlog::trace("[AMS HappyHare] Toolchange purge volume: {:.1f}",
                      system_info_.toolchange_purge_volume);
    }

    if (t.current_toolchange) {
        system_info_.current_toolchange = *t.current_toolchange;
        spdlog::trace("[AMS HappyHare] Toolchange index: {}", system_info_.current_toolchange);
    }

    // The slicer's total, from the metadata the MMU parsed for the print
    if (t.number_of_toolchanges) {
        system_info_.number_of_toolchanges = *t.number_of_toolchanges;
        spdlog::trace("[AMS HappyHare] Total toolchanges from slicer: {}",
                      system_info_.number_of_toolchanges);
    }

    if (t.spoolman_mode) {
        system_info_.spoolman_mode = *t.spoolman_mode;
        spdlog::trace("[AMS HappyHare] Spoolman mode: {}",
                      spoolman_mode_to_string(system_info_.spoolman_mode));
    }

    if (t.pending_spool_id) {
        system_info_.pending_spool_id = *t.pending_spool_id;
        spdlog::trace("[AMS HappyHare] Pending spool ID: {}", system_info_.pending_spool_id);
    }
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    // 4.3 pending_spool_id_timeout is a reactor time, sent once; it turns
    // into wall time when read, once some frame has carried the clock.
    if (t.pending_spool_id_timeout) {
        pending_spool_deadline_ = *t.pending_spool_id_timeout;
    } else if (t.pending_spool_id_timeout_null) {
        pending_spool_deadline_.reset();
    }
#endif
}

#if HELIX_HAS_AMS_DEVICE_EXTRAS
int64_t AmsBackendHappyHare::pending_spool_expires_at_locked() const {
    if (system_info_.pending_spool_id <= 0) {
        return 0;
    }
    const auto left = reactor_seconds_until_locked(pending_spool_deadline_);
    return left ? static_cast<int64_t>(now_fn_()) + static_cast<int64_t>(std::lround(*left)) : 0;
}
#endif // HELIX_HAS_AMS_DEVICE_EXTRAS

void AmsBackendHappyHare::apply_mmu_sensors_locked(const happy_hare::MmuStatusDelta& delta) {
    // sensors: keys "mmu_pre_gate_X" are the pre-gate sensors per gate; values
    // are true (triggered/filament present), false (not triggered), null
    // (error/unknown)
    if (delta.sensors) {
        const auto& sensors = *delta.sensors;
        bool any_sensor = false;
        toolhead_sensor_fitted_ = sensors.has_toolhead_sensor;
        extruder_sensor_fitted_ = sensors.has_extruder_sensor;

        for (const auto& [gate_idx, triggered] : sensors.pre_gate) {
            auto* gate = gate_sensor_mut(gate_idx);
            if (!gate) {
                continue;
            }
            gate->has_pre_gate_sensor = true;
            gate->pre_gate_triggered = triggered;
            any_sensor = true;

            spdlog::trace("[AMS HappyHare] Pre-gate sensor {}: present=true, triggered={}",
                          gate_idx, gate->pre_gate_triggered);
        }

        // If no per-gate sensors found, check for aggregate format (EMU, and v4
        // while a gate is selected). It reports "mmu_pre_gate" (bool) and
        // "mmu_gear" (bool) for the active gate only.
        if (!any_sensor && !entry_sensor_objects_seen_ && sensors.aggregate_pre_gate) {
            const bool pre_gate_val = *sensors.aggregate_pre_gate;
            // Note: mmu_gear sensor reading is available but not stored — UI only
            // displays pre-gate sensor status. Add to HappyHareGateSensor if needed later.

            // Mark all gates as having sensors, clear stale trigger readings
            // (we only know the current gate's state from aggregate format)
            for (int i = 0; i < slots_.slot_count(); ++i) {
                auto* gate = gate_sensor_mut(i);
                if (gate) {
                    gate->has_pre_gate_sensor = true;
                    gate->pre_gate_triggered = false;
                }
            }

            if (system_info_.current_slot >= 0) {
                auto* gate = gate_sensor_mut(system_info_.current_slot);
                if (gate) {
                    gate->pre_gate_triggered = pre_gate_val;
                }
            }

            any_sensor = true;
            spdlog::trace("[AMS HappyHare] Aggregate sensors: pre_gate={}", pre_gate_val);
        }

        for (auto& unit : system_info_.units) {
            unit.has_slot_sensors = any_sensor || entry_sensor_objects_seen_;
            unit.has_toolhead_sensor = sensors.has_toolhead_sensor;
        }

#if HELIX_HAS_PATH_SENSORS
        for (const auto& [name, value] : sensors.readings) {
            apply_path_sensor_reading_locked(name, !value   ? PathSensorState::Disabled
                                                   : *value ? PathSensorState::Triggered
                                                            : PathSensorState::Empty);
        }
#endif
    }
#if HELIX_HAS_PATH_SENSORS
    if (delta.homing) {
        homing_endstops_ = delta.homing->endstops;
    }
#endif

    if (delta.drying) {
        apply_mmu_drying_locked(*delta.drying);
    }
    if (delta.drying_cycles) {
        drying_cycles_ = *delta.drying_cycles;
    }

    if (delta.endless_spool_enabled) {
        system_info_.endless_spool_enabled = *delta.endless_spool_enabled;
    }
}

void AmsBackendHappyHare::apply_entry_sensor_objects_locked(
    const std::vector<happy_hare::EntrySensorReading>& readings) {
    bool any = false;
    for (const auto& r : readings) {
        auto* gate = gate_sensor_mut(r.gate);
        if (!gate) {
            continue;
        }
        if (r.detected) {
            gate->object_detected = *r.detected;
        }
        if (r.enabled) {
            gate->object_enabled = *r.enabled;
        }
        gate->has_pre_gate_sensor = true;
        gate->pre_gate_triggered = gate->object_detected && gate->object_enabled;
        any = true;
        spdlog::trace("[AMS HappyHare] Entry sensor {}: detected={} enabled={}", r.gate,
                      gate->object_detected, gate->object_enabled);
    }
    if (any) {
        entry_sensor_objects_seen_ = true;
        for (auto& unit : system_info_.units) {
            unit.has_slot_sensors = true;
        }
    }
}

#if HELIX_HAS_PATH_SENSORS
// Path sensors (IPathSensors)

namespace {

/// Happy Hare's own expectation of a sensor at each filament_pos (mmu_sensor_manager's
/// _get_sensors()): the gate's shared exit reads from HOMED_GATE, the extruder entry from
/// HOMED_ENTRY, the toolhead sensor from HOMED_TS.
constexpr int kPosHomedGate = 1;
constexpr int kPosHomedEntry = 5;
constexpr int kPosHomedToolheadSensor = 8;

/// A path sensor's key and where it stands, for any Happy Hare spelling of its name. A bare
/// per-gate name is @p selected_gate's. A unit's shared exit belongs to the unit whose
/// `[mmu_unit <name>]` its prefix is, or, unprefixed, to the selected gate's unit; a prefix no
/// unit carries names no sensor this can place.
struct PathSensorKey {
    std::string id;
    PathSensorPlace place = PathSensorPlace::LaneEntry;
    int gate = -1;
    int unit = -1;
};

std::optional<PathSensorKey> path_sensor_key(const std::string& name, const AmsSystemInfo& info,
                                             const std::vector<happy_hare::MachineUnit>& units,
                                             int selected_gate, int active_unit) {
    const auto parsed = happy_hare::classify_sensor_name(name);
    if (!parsed) {
        return std::nullopt;
    }
    PathSensorKey key;
    key.place = parsed->place;
    switch (parsed->place) {
    case PathSensorPlace::LaneEntry:
    case PathSensorPlace::LaneExit: {
        key.gate = parsed->gate >= 0 ? parsed->gate : selected_gate;
        if (key.gate < 0) {
            return std::nullopt;
        }
        key.unit = AmsBackendHappyHare::unit_index_for_gate(info, key.gate);
        key.id = fmt::format("{}_{}",
                             parsed->place == PathSensorPlace::LaneEntry ? "mmu_entry" : "mmu_exit",
                             key.gate);
        return key;
    }
    case PathSensorPlace::HubOutput: {
        int unit = -1;
        if (!parsed->prefix.empty()) {
            const auto it = std::find_if(units.begin(), units.end(), [&](const auto& u) {
                return !u.name.empty() && tio::equals_ignore_case(u.name, parsed->prefix);
            });
            if (it == units.end()) {
                return std::nullopt;
            }
            unit = static_cast<int>(it - units.begin());
        } else {
            unit = AmsBackendHappyHare::unit_index_for_gate(info, selected_gate);
            if (unit < 0) {
                unit = std::max(active_unit, 0);
            }
        }
        key.unit = unit;
        key.id =
            unit == 0 ? std::string("mmu_shared_exit") : fmt::format("mmu_shared_exit@{}", unit);
        return key;
    }
    case PathSensorPlace::ExtruderEntry:
        key.id = "extruder";
        return key;
    case PathSensorPlace::Toolhead:
        key.id = "toolhead";
        return key;
    case PathSensorPlace::ToolEnd:
        break;
    }
    return std::nullopt;
}

} // namespace

void AmsBackendHappyHare::apply_sensor_object_locked(const std::string& name,
                                                     const SensorObjectRaw& raw) {
    apply_path_sensor_reading_locked(name, !raw.enabled   ? PathSensorState::Disabled
                                           : raw.detected ? PathSensorState::Triggered
                                                          : PathSensorState::Empty);
}

void AmsBackendHappyHare::apply_path_sensor_reading_locked(const std::string& name,
                                                           PathSensorState state) {
    const auto key = path_sensor_key(name, system_info_, machine_units_, system_info_.current_slot,
                                     active_unit_);
    if (!key) {
        return;
    }
    PathSensorRecord& rec = path_sensor_records_[key->id];
    rec.place = key->place;
    rec.gate = key->gate;
    rec.unit = key->unit;
    rec.state = state;
}

std::optional<bool> AmsBackendHappyHare::path_sensor_expected_locked(PathSensorPlace place) const {
    if (filament_pos_ < 0) {
        return std::nullopt;
    }
    switch (place) {
    case PathSensorPlace::HubOutput:
        return filament_pos_ >= kPosHomedGate;
    case PathSensorPlace::ExtruderEntry:
        return filament_pos_ >= kPosHomedEntry;
    case PathSensorPlace::Toolhead:
        return filament_pos_ >= kPosHomedToolheadSensor;
    default:
        // A parked gate's position says nothing about its own entry and exit sensors.
        return std::nullopt;
    }
}

std::vector<PathSensor> AmsBackendHappyHare::path_sensors() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> homing_ids;
    for (const auto& endstop : homing_endstops_) {
        if (const auto key = path_sensor_key(endstop, system_info_, machine_units_,
                                             system_info_.current_slot, active_unit_)) {
            homing_ids.push_back(key->id);
        }
    }
    // The selected gate's sensors are the active route's; others carry no expectation.
    const int gate = system_info_.current_slot;
    std::vector<PathSensor> out;
    for (const auto& [id, rec] : path_sensor_records_) {
        if (rec.gate >= slots_.slot_count()) {
            continue;
        }
        PathSensor s;
        s.id = id;
        s.place = rec.place;
        s.slot = rec.gate;
        s.unit = rec.unit;
        s.state = rec.state;
        const bool on_route = rec.gate < 0 || rec.gate == gate;
        if (on_route && gate >= 0) {
            s.expected = path_sensor_expected_locked(rec.place);
        }
        s.can_toggle = is_v4_locked();
        s.homing_target = std::find(homing_ids.begin(), homing_ids.end(), id) != homing_ids.end();
        out.push_back(std::move(s));
    }
    // Lanes in gate order, then the shared sensors, each in path order.
    std::stable_sort(out.begin(), out.end(), [](const PathSensor& a, const PathSensor& b) {
        const bool a_shared = a.slot < 0;
        const bool b_shared = b.slot < 0;
        if (a_shared != b_shared) {
            return b_shared;
        }
        if (a.slot != b.slot) {
            return a.slot < b.slot;
        }
        if (a.place != b.place) {
            return a.place < b.place;
        }
        return a.unit < b.unit;
    });
    return out;
}

AmsError AmsBackendHappyHare::set_path_sensor_enabled(const std::string& id, bool enabled) {
    std::string cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = path_sensor_records_.find(id);
        if (it == path_sensor_records_.end()) {
            return AmsErrorHelper::invalid_parameter("unknown sensor " + id);
        }
        if (!is_v4_locked()) {
            return AmsErrorHelper::not_supported("sensor enable");
        }
        const PathSensorRecord& rec = it->second;
        // MMU_SENSORS resolves a gate's sensor by its suffixed name, and a unit or toolhead
        // sensor by its bare name within the UNIT it names.
        switch (rec.place) {
        case PathSensorPlace::LaneEntry:
        case PathSensorPlace::LaneExit:
            cmd = fmt::format("MMU_SENSORS SENSOR={} ENABLE={}", id, enabled ? 1 : 0);
            break;
        case PathSensorPlace::HubOutput: {
            // MMU_SENSORS matches the unit-qualified name, as the sensor publishes it, before
            // any other spelling: exactly that unit's sensor.
            const int unit = std::max(rec.unit, 0);
            if (unit < static_cast<int>(machine_units_.size()) &&
                !machine_units_[unit].name.empty()) {
                cmd = fmt::format("MMU_SENSORS SENSOR={}:mmu_shared_exit ENABLE={}",
                                  machine_units_[unit].name, enabled ? 1 : 0);
            } else {
                cmd = fmt::format("MMU_SENSORS SENSOR=mmu_shared_exit UNIT={} ENABLE={}", unit,
                                  enabled ? 1 : 0);
            }
            break;
        }
        default: {
            const int unit = std::max(unit_index_for_gate(system_info_, system_info_.current_slot),
                                      std::max(active_unit_, 0));
            cmd = fmt::format("MMU_SENSORS SENSOR={} UNIT={} ENABLE={}", id, unit, enabled ? 1 : 0);
            break;
        }
        }
    }
    spdlog::info("[AMS HappyHare] {} sensor {}", enabled ? "Enabling" : "Disabling", id);
    return execute_gcode(cmd);
}
#endif // HELIX_HAS_PATH_SENSORS

void AmsBackendHappyHare::converge_mmu_locked(MmuFrame& frame) {
    file_gate_readings_locked();

    // Every gate, not only the ones this frame names: a lane also resolves records no key of
    // Happy Hare's mentions.
    for (int gate = 0; gate < slots_.slot_count(); ++gate) {
        if (auto* entry = slots_.get_mut(gate)) {
            paint_lane_locked(gate, entry->info);
        }
    }

    // Re-derive every gate's status from the cached gate_status array plus the
    // gate/filament pair this frame may have moved. Unconditional, and last, so
    // no ordering between the three keys can leave a stale stamp behind.
    refresh_gate_statuses_locked();

    apply_fault_edge_locked(frame);
}

void AmsBackendHappyHare::file_gate_readings_locked() {
    // gate_status is the only thing Happy Hare senses. The rest of the gate map is what
    // somebody once declared, kept in mmu_vars.cfg, so the two are filed apart.
    for (int gate = 0; gate < static_cast<int>(gate_status_raw_.size()); ++gate) {
        // A longer array later names gates this backend has no slot for.
        if (!slots_.get(gate)) {
            continue;
        }
        ams::Observation sensed(ams::ObservationSource::Sensed);
        sensed.present = slot_status_reports_filament(
            slot_status_from_happy_hare(gate_status_raw_[static_cast<size_t>(gate)]));
        ams::ingest(lane_id(gate), sensed);

        // The gate's spool id is the only word on what went in: a gate with one keeps its
        // details or has them swapped, and one without asks.
        const auto binding = gate_readings_.find(gate);
        const bool names_spool =
            binding != gate_readings_.end() && binding->second.spoolman_id.value_or(0) > 0;
        if (spool_put_in_locked(gate, sensed.present) && !names_spool) {
            offer_same_spool(gate);
        }
    }
    for (const auto& [gate, reading] : gate_readings_) {
        ams::ingest(lane_id(gate), reading);
    }
}

void AmsBackendHappyHare::apply_fault_edge_locked(const MmuFrame& frame) {
    // After gate and filament_pos, so the marks land where this frame says.
    const bool faulted = !reason_for_pause_.empty();
    if (faulted && !frame.was_faulted) {
        error_segment_ = path_segment_from_happy_hare_pos(filament_pos_);
        if (auto* entry = slots_.get_mut(system_info_.current_slot)) {
            entry->info.error = SlotError{
                display_reason(reason_for_pause_), SlotError::ERROR,
                faultpath::lane_sensor_at(reason_for_pause_,
                                          slots_.name_of(system_info_.current_slot), true, {})};
            spdlog::debug("[AMS HappyHare] Error on slot {}: {}", system_info_.current_slot,
                          reason_for_pause_);
        }
    } else if (!faulted && frame.was_faulted) {
        error_segment_ = PathSegment::NONE;
        for (int i = 0; i < slots_.slot_count(); ++i) {
            if (auto* entry = slots_.get_mut(i)) {
                entry->info.error.reset();
            }
        }
    }
}

void AmsBackendHappyHare::retire_departed_weights_locked(int gate) {
    auto* entry = slots_.get_mut(gate);
    if (!entry) {
        return;
    }
    entry->info.remaining_weight_g = -1.0F;
    entry->info.total_weight_g = -1.0F;
}

void AmsBackendHappyHare::refresh_gate_statuses_locked() {
    for (size_t i = 0; i < gate_status_raw_.size(); ++i) {
        auto* entry = slots_.get_mut(static_cast<int>(i));
        if (!entry) {
            continue;
        }

        SlotStatus status = slot_status_from_happy_hare(gate_status_raw_[i]);

        // The loaded gate reads LOADED whatever its fill, except gate_status 0: a runout, where the
        // filament at the toolhead is the last of it and nothing is left to load.
        if (system_info_.filament_loaded && static_cast<int>(i) == system_info_.current_slot &&
            status != SlotStatus::EMPTY) {
            status = SlotStatus::LOADED;
        }

        entry->info.status = status;
    }
}

// Error Classification

std::vector<helix::RecoveryAction> AmsBackendHappyHare::build_recovery_actions() const {
    return recovery_actions_locked(/*print_paused=*/true, reason_for_pause_);
}

std::vector<helix::RecoveryAction>
AmsBackendHappyHare::recovery_actions_locked(bool print_paused, const std::string& reason) const {
    // Caller holds mutex_.
    std::vector<helix::RecoveryAction> actions;

    // Resume after the user clears the fault, primary while a print is paused.
    // A fault outside a print (a failed load or home) has nothing to resume, so
    // Recover leads there. Resuming extrudes on the next move: needs the hotend.
    if (print_paused) {
        actions.push_back({lv_tr("Resume"), "RESUME", "hh::resume", "primary",
                           /*needs_hot_nozzle=*/true});
    }

    // Bare MMU_RECOVER: Happy Hare finds the filament with its own sensors. Our loaded flag is
    // false for every position it calls Unknown, and would assert "unloaded" mid-bowden.
    const bool loaded = system_info_.filament_loaded;
    actions.push_back(
        {lv_tr("Recover"), "MMU_RECOVER", "hh::recover", print_paused ? "" : "primary"});

    // If filament is at the toolhead, offer an explicit unload. Pulls filament
    // back out through the melt zone, so it needs heat.
    if (loaded) {
        actions.push_back({lv_tr("Unload"), "MMU_UNLOAD", "hh::unload", "",
                           /*needs_hot_nozzle=*/true});
    }

    // A FlowGuard trip names the setting that tripped it; its sensitivity
    // lives with the clog detection settings.
    if (!flowguard_trip(reason).empty()) {
        helix::RecoveryAction settings{lv_tr("Clog Settings"), "", "hh::clog_settings", ""};
        settings.guided_flow = helix::kClogSettingsFlowId;
        actions.push_back(std::move(settings));
    }

    // Force-clear the MMU pause lock (last resort). Lock state only, no motion.
    actions.push_back({lv_tr("Unlock"), "MMU_UNLOCK", "hh::unlock", "danger"});
    return actions;
}

std::optional<helix::ErrorEvent>
AmsBackendHappyHare::classify_error(const std::string& raw_line,
                                    const helix::ClassifyContext& ctx) const {
    // Only `!!` emergency lines are candidates (matches AFC).
    if (!helix::is_bang_line(raw_line)) {
        return std::nullopt;
    }

    // Happy Hare sends notices as errors: `!! Alert: ...` (the heater warmed up for a gate) and
    // `!! Warning: Klipper reported out of range gcode position ...`. Neither stops anything. Any
    // other `!! Warning:` is a macro's own and reaches the generic rule.
    const std::string notice = helix::strip_bang_prefix(raw_line);
    if (notice.rfind("Alert:", 0) == 0 ||
        notice.rfind("Warning: Klipper reported out of range gcode position", 0) == 0) {
        helix::ErrorEvent ev;
        ev.source = helix::ErrorSource::HAPPY_HARE;
        ev.severity = helix::ErrorSeverity::WARNING;
        ev.notice = true;
        ev.raw_detail = notice;
        ev.detail = std::string(helix::text_io::trim(notice.substr(notice.find(':') + 1)));
        return ev;
    }
    // The first line of a failed load's reason: the fault itself arrives as
    // `MMU issue...` with the recovery actions, and that one is the dialog.
    if (helix::text_io::trim(notice) == "Load sequence failed because:") {
        helix::ErrorEvent ev;
        ev.source = helix::ErrorSource::HAPPY_HARE;
        ev.severity = helix::ErrorSeverity::INFO;
        ev.raw_detail = notice;
        ev.detail = notice;
        return ev;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    // Every HH fault goes through its log_error as `!! MMU issue...`: in a print
    // "MMU issue detected. <msg>\nReason: <reason>", outside one (a load or home
    // the user asked for) "MMU issue: <reason>" with no pause at all. A line
    // naming no reason while HH holds a pause is still HH's while it is paused.
    const std::string bare = helix::strip_bang_prefix(raw_line);
    std::string reason;
    if (bare.rfind("MMU issue", 0) == 0) {
        if (const auto at = bare.find("\nReason: "); at != std::string::npos) {
            reason = bare.substr(at + 9);
        } else if (bare.rfind("MMU issue: ", 0) == 0) {
            reason = bare.substr(11);
        } else {
            reason = !reason_for_pause_.empty() ? reason_for_pause_ : bare;
        }
    } else if (ctx.is_paused && !reason_for_pause_.empty()) {
        reason = reason_for_pause_;
    } else {
        return std::nullopt;
    }

    const std::string detail = fault_detail(reason);
    auto ev = helix::make_ams_fault_event(helix::ErrorSource::HAPPY_HARE,
                                          helix::text_io::contains_ignore_case(detail, "runout")
                                              ? lv_tr("Filament Runout")
                                              : lv_tr("Filament System Error"),
                                          detail, recovery_actions_locked(ctx.is_paused, reason));
    // HH's own dialog shows the hint under the reason, and the recovery popup
    // closes that dialog, so the hint goes here. It belongs to the first
    // reason only: a later fault while paused names a reason of its own.
    if (!pause_hint_.empty() && reason == reason_for_pause_) {
        ev.raw_detail = detail;
        ev.detail = detail + "\n" + display_reason(pause_hint_);
    }
    return ev;
}

bool AmsBackendHappyHare::duplicates_firmware_prompt(const std::string& title) const {
    // HH's own pause dialog, shown for the same pause the recovery popup covers.
    // v3 to v4.1 title it from the _MMU_ERROR_DIALOG macro; v4.2 builds it in
    // Python (mmu_dialog.py ERROR_DIALOG_TITLE) under a fixed new title.
    return title == "Happy Hare Error Notice" || title == "Happy Hare Pause Notice";
}

bool AmsBackendHappyHare::firmware_prompt_button_is_own(const std::string& gcode) const {
    const std::string command = helix::text_io::to_upper(std::string(helix::text_io::trim(gcode)));
    return command == "RESUME" || command == "MMU_UNLOCK" || command == "CANCEL_PRINT";
}

std::vector<AmsBackend::ToolchangePhase>
AmsBackendHappyHare::toolchange_phase_template(StepOperationType op) const {
    switch (op) {
    case StepOperationType::LOAD_SWAP:
        return {
            {"heat", "Heat nozzle", false},  {"form_tip", "Form tip", true},
            {"cut", "Cut tip", true},        {"unload", "Unload", false},
            {"select", "Select gate", true}, {"feed", "Load filament", false},
            {"purge", "Purge", true},        {"load", "Load complete", false},
        };
    case StepOperationType::LOAD_FRESH:
        return {
            {"heat", "Heat nozzle", false},   {"select", "Select gate", true},
            {"feed", "Load filament", false}, {"purge", "Purge", true},
            {"load", "Load complete", false},
        };
    case StepOperationType::UNLOAD:
        return {
            {"heat", "Heat nozzle", false},
            {"form_tip", "Form tip", true},
            {"cut", "Cut tip", true},
            {"unload", "Unload", false},
        };
    }
    return {};
}

void AmsBackendHappyHare::sync_narration_step(AmsAction action) {
    // Caller holds mutex_. Map the reported action to a phase id.
    const char* phase_id = nullptr;
    switch (action) {
    case AmsAction::HEATING:
        phase_id = "heat";
        break;
    case AmsAction::FORMING_TIP:
        phase_id = "form_tip";
        break;
    case AmsAction::CUTTING:
        phase_id = "cut";
        break;
    case AmsAction::UNLOADING:
        phase_id = "unload";
        break;
    case AmsAction::SELECTING:
        phase_id = "select";
        break;
    case AmsAction::LOADING:
        phase_id = "feed";
        break;
    case AmsAction::PURGING:
        phase_id = "purge";
        break;
    default:
        break; // IDLE / CHECKING / ERROR / etc. → no step movement
    }
    if (!phase_id)
        return;

    // Resolved on the main thread, against the operation the step bar holds then.
    auto tok = lifetime_.token();
    tok.defer("AmsBackendHappyHare::sync_narration_step", [id = std::string(phase_id)]() {
        auto& ams = AmsState::instance();
        // Heat is the bar's first step, and Happy Hare heats again inside its
        // extruder load: a Heating past that step is the same operation, not a
        // restart, so the bar stays where it is.
        if (id == AmsBackend::kHeatPhaseId &&
            lv_subject_get_int(ams.get_toolchange_step_subject()) > 0) {
            return;
        }
        ams.apply_narration_phase_id(id);
    });
}

const HappyHareGateSensor* AmsBackendHappyHare::gate_sensor(int slot_index) const {
    auto it = gate_sensors_.find(slot_index);
    return it != gate_sensors_.end() ? &it->second : nullptr;
}

HappyHareGateSensor* AmsBackendHappyHare::gate_sensor_mut(int slot_index) {
    if (!slots_.is_valid_index(slot_index)) {
        return nullptr;
    }
    return &gate_sensors_[slot_index];
}

void AmsBackendHappyHare::initialize_slots(int gate_count) {
    // A second call (mmu_machine arriving after the first gate_status frame)
    // re-splits the registry and keeps every gate's state, sensors and tool map.
    const bool resplit = slots_.is_initialized();

    // Determine per-unit gate counts:
    // 1. mmu_machine's own units, when they name counts covering every gate
    // 2. per_unit_gate_counts_ from printer.mmu (v3 dissimilar multi-MMU)
    // 3. Fall back to even split (v3 or identical units)
    std::vector<int> unit_counts;
    if (!machine_units_.empty()) {
        int total = 0;
        for (const auto& u : machine_units_) {
            unit_counts.push_back(u.num_gates);
            total += u.num_gates;
        }
        if (total != gate_count ||
            std::any_of(machine_units_.begin(), machine_units_.end(),
                        [](const happy_hare::MachineUnit& u) { return u.num_gates <= 0; })) {
            unit_counts.clear();
        } else {
            num_units_ = static_cast<int>(unit_counts.size());
        }
    }
    if (unit_counts.empty() && !per_unit_gate_counts_.empty() &&
        static_cast<int>(per_unit_gate_counts_.size()) == num_units_) {
        int total = 0;
        for (int c : per_unit_gate_counts_)
            total += c;
        if (total == gate_count) {
            unit_counts = per_unit_gate_counts_;
            spdlog::info("[AMS HappyHare] Using dissimilar per-unit gate counts");
        } else {
            spdlog::warn(
                "[AMS HappyHare] Per-unit gate counts sum ({}) != gate_count ({}), falling back",
                total, gate_count);
        }
    }

    // Fallback: even split
    if (unit_counts.empty()) {
        int gates_per_unit = (num_units_ > 1) ? (gate_count / num_units_) : gate_count;
        int remaining = gate_count;
        for (int u = 0; u < num_units_; ++u) {
            int count = (u == num_units_ - 1) ? remaining : gates_per_unit;
            unit_counts.push_back(count);
            remaining -= count;
        }
    }

    auto unit_name = [this](int u) {
        const std::string display_name = u < static_cast<int>(machine_units_.size())
                                             ? machine_units_[u].display_name
                                             : std::string{};
        return !display_name.empty() ? display_name
               : num_units_ > 1      ? "Unit " + std::to_string(u + 1)
                                     : std::string("MMU");
    };

    // A unit Happy Hare runs as "Other" reports the hardware its config shows it to be.
    auto unit_model = [this](int u) {
        if (u >= static_cast<int>(machine_units_.size()))
            return std::string{};
        const happy_hare::MachineUnit& unit = machine_units_[u];
        return unit.family.empty() ? unit.vendor : unit.family;
    };

    // The split mmu_machine names usually matches the one already built; only
    // the topologies can still change then.
    if (resplit && static_cast<int>(system_info_.units.size()) == num_units_) {
        bool same = true;
        for (int u = 0; u < num_units_; ++u) {
            same = same && system_info_.units[u].slot_count == unit_counts[u] &&
                   system_info_.units[u].name == unit_name(u);
        }
        if (same) {
            for (int u = 0; u < num_units_; ++u)
                system_info_.units[u].model = unit_model(u);
            update_unit_topologies();
            return;
        }
    }

    spdlog::info("[AMS HappyHare] {} {} slots across {} units",
                 resplit ? "Re-splitting" : "Initializing", gate_count, num_units_);

    const bool had_slot_sensors =
        !system_info_.units.empty() && system_info_.units[0].has_slot_sensors;
    system_info_.units.clear();
    if (!resplit) {
        gate_sensors_.clear();
    }

    int global_offset = 0;
    for (int u = 0; u < num_units_; ++u) {
        int unit_gates = unit_counts[u];

        AmsUnit unit;
        unit.unit_index = u;
        unit.name = unit_name(u);
        // Only a name the config gives is one to show; "MMU" and "Unit N" are fallbacks.
        if (u < static_cast<int>(machine_units_.size()))
            unit.display_name = machine_units_[u].display_name;
        unit.model = unit_model(u);
        unit.slot_count = unit_gates;
        unit.first_slot_global_index = global_offset;
        unit.connected = true;
        unit.has_encoder = unit_supports_locked(u, happy_hare::UnitFeature::Encoder);
        // Unknown until the first sensors map arrives; apply_mmu_sensors_locked() sets it.
        unit.has_toolhead_sensor = toolhead_sensor_fitted_.value_or(false);
        unit.topology = unit_is_type_b_locked(u) ? PathTopology::HUB : PathTopology::LINEAR;
        // has_slot_sensors starts false; updated when sensor data arrives in
        // apply_mmu_sensors_locked()
        unit.has_slot_sensors = resplit && had_slot_sensors;
        unit.has_hub_sensor = true; // HH selector functions as hub equivalent

        for (int i = 0; i < unit_gates; ++i) {
            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = global_offset + i;
            slot.status = SlotStatus::UNKNOWN;
            slot.mapped_tool = global_offset + i;
            slot.color_rgb = kAmsDefaultSlotColor;
            unit.slots.push_back(slot);
        }

        system_info_.units.push_back(unit);
        global_offset += unit_gates;
    }

    system_info_.total_slots = gate_count;

    if (!resplit) {
        system_info_.tool_to_slot_map.clear();
        system_info_.tool_to_slot_map.reserve(gate_count);
        for (int i = 0; i < gate_count; ++i) {
            system_info_.tool_to_slot_map.push_back(i);
        }
    }

    // Initialize SlotRegistry alongside legacy state (uses same unit_counts).
    // Slots are named by global gate number, which is what reorganize() keys
    // the preserved entries on.
    std::vector<std::pair<std::string, std::vector<std::string>>> sr_units;
    int sr_offset = 0;
    for (int u = 0; u < num_units_; ++u) {
        int count = unit_counts[u];
        std::vector<std::string> names;
        for (int g = 0; g < count; ++g) {
            names.push_back(std::to_string(sr_offset + g));
        }
        sr_units.push_back({system_info_.units[u].name, names});
        sr_offset += count;
    }
    if (resplit) {
        slots_.reorganize(sr_units);
    } else {
        slots_.initialize_units(sr_units);
    }
    // filament_pos may have arrived before these units existed.
    refresh_hub_sensors_locked();
}

} // namespace helix
