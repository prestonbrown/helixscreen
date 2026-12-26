// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_happy_hare.h"

#include "ams_bypass_policy.h"
#include "ams_device_action_value.h"
#include "ams_fault_event.h"
#include "ams_state.h"
#include "config.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "dryer_request.h"
#include "fault_path_position.h"
#include "gcode_response_lines.h"
#if HELIX_HAS_AMS_STATISTICS
#include "happy_hare_statistics.h"
#endif
#include "happy_hare_status_parse.h"
#include "hh_defaults.h"
#include "humidity_sensor_types.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "notice.h"
#include "print_lifecycle_state.h" // job_holds_machine
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h" // PrinterState: mid-print clear guard
#include "settings_manager.h"
#include "translation_loader.h" // TR_NOOP

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>

namespace helix {

namespace tio = ::helix::text_io;

namespace {

constexpr const char* kBlobifierMargin = "variable_skew_correction";

/// The range a drying request is judged against. Happy Hare states only
/// heater_max_temp; the floor is DryerInfo's default. A ceiling configured below that
/// floor drops the floor, so every target up to the heater's own ceiling stays open.
DryerLimits heater_dryer_limits(const DryerInfo& dryer) {
    DryerLimits limits = DryerLimits::of(dryer);
    if (limits.max_temp_c > 0.0f && limits.max_temp_c < limits.min_temp_c) {
        limits.min_temp_c = 0.0f;
    }
    return limits;
}

/// The two printer.mmu filament_pos values Happy Hare's own check_if_loaded()
/// treats as "not loaded" (mmu.py FILAMENT_POS_UNKNOWN / FILAMENT_POS_UNLOADED).
/// Every other position, including the intermediate ones, is refused.
constexpr int kHappyHarePosUnknown = -1;
constexpr int kHappyHarePosUnloaded = 0;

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

/// Shared empty object so the resolver can be handed a missing source without
/// every caller minting its own temporary.
const nlohmann::json& hh_empty_object() {
    static const nlohmann::json empty = nlohmann::json::object();
    return empty;
}

/// Which unit a global gate index falls in, or -1 when it falls in none.
int unit_index_for_gate(const AmsSystemInfo& info, int gate) {
    if (gate < 0) {
        return -1;
    }
    for (const AmsUnit& u : info.units) {
        if (gate >= u.first_slot_global_index && gate < u.first_slot_global_index + u.slot_count) {
            return u.unit_index;
        }
    }
    return -1;
}

/// The console handler that reads MMU_HEATER's drying reports.
constexpr const char* kDryReportHandler = "hh_drying_report";

/// How long a cycle that appears undescribed waits for its own start's report before
/// HelixScreen asks for one: a console start's report and the frame showing its gates
/// drying arrive within moments of each other, in either order.
constexpr std::time_t kDryReportGraceS = 3;

/// A report query that fails to send is tried this many times in all.
constexpr int kDryReportSendAttempts = 2;

/// How long after HelixScreen starts a cycle its own stop-and-start may still be settling:
/// the old cycle's end line and the frame between the two commands arrive within it.
constexpr std::time_t kOwnStartSettleS = 10;

bool zone_state_live(const std::string& firmware_state) {
    const auto st = helix::printer::zone_drying_state_from_firmware(firmware_state);
    return st == helix::printer::ZoneDryingState::Active ||
           st == helix::printer::ZoneDryingState::Queued;
}

} // namespace

// Construction / Destruction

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
    : AmsSubscriptionBackend(api, client) {
    system_info_.type = AmsType::HAPPY_HARE;
    system_info_.type_name = "Happy Hare";
    // Endless spool AVAILABILITY is unconditional for Happy Hare and lives in
    // get_endless_spool_capabilities(). This is the ENABLE bit, and it starts
    // false so nothing claims the feature is running before mmu.
    // endless_spool_enabled arrives (see handle_status).
    system_info_.endless_spool_enabled = false;
    // Bypass support is determined at runtime from mmu.has_bypass status field.
    // Starts false so the bypass UI stays absent until the firmware confirms it:
    // an optimistic default shows the toggle, the Device Operations section and
    // the path node on every connect, then withdraws all three a moment later on
    // any machine that has no bypass. A control arriving late reads as loading;
    // one that appears and vanishes reads as a bug.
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
    {
        std::lock_guard<std::mutex> lock(mutex_);
        release_filament_op_hold_locked();
    }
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
    release_filament_op_hold_locked();
    if (client_) {
        client_->unregister_method_callback("notify_gcode_response", kDryReportHandler);
    }
}

// stop(), release_subscriptions(), is_running() provided by AmsSubscriptionBackend

// Event System

// set_event_callback() and emit_event() provided by AmsSubscriptionBackend

// State Queries

AmsSystemInfo AmsBackendHappyHare::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);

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

    // Surface per-unit environment data (box heater temp + humidity) so the AMS
    // panel indicator (heat-waves icon, live temp) and the dryer overlay show a
    // reading. Each unit resolves its OWN heater + env sensor: a scalar shared
    // sensor/heater applies to every unit (QIDI Box, common case); a per-gate
    // list maps each unit to the object at its first gate, so multi-MMU rigs with
    // distinct box sensors read correctly. A unit with a sensor per lane (EMU) is
    // then overridden below: its active lane, else its last used lane, else nothing. Happy Hare
    // keeps one setpoint and one end-of-cycle clock, so the countdown stays global even where gates
    // dry one by one. Environment is independent of dryer support: a passive enclosure has a sensor
    // and no heater, and a heater reports a temperature with no sensor configured. Each unit below
    // is skipped on its own when it has neither, so no outer gate is needed.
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
    // A repaint needs no refresh_gate_statuses_locked() after it. The lane's
    // presence is the sensed record this backend files from gate_status_raw_,
    // the same array that refresh reads, so the status a repaint narrows is
    // already the one the refresh derived.
    auto* entry = slots_.get_mut(slot_index);
    return entry ? &entry->info : nullptr;
}

void AmsBackendHappyHare::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto it = overrides_.find(slot_index);
    helix::ams::clear_lane_only_identity(slot, it == overrides_.end() ? nullptr : &it->second);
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
        // An insert nothing vouches for asks whether the stored record still
        // describes the spool that went in. The notice re-checks its own guards
        // on the UI thread.
        for (const int gate : frame.unverified_insert_gates) {
            helix::ui::queue_update("AmsBackendHappyHare::handle_status", [gate] {
                helix::publish_ui_request(
                    {helix::UiRequestKind::OfferClearAfterUnverifiedInsert, gate});
            });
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
    refresh_lane_motion_locked();
    refresh_bowden_travel_locked();
    // next_tool names the change under way; its gate is where that load is headed. In a
    // print Happy Hare clears it when the change completes and at the print's start, so it
    // stands through the park and the Idle between a change's phases. Outside a print a
    // failed change leaves it set while the MMU sits idle, so there the target shows only
    // while the firmware moves filament or selects a gate.
    const std::vector<int>& ttg = system_info_.tool_to_slot_map;
    const bool moving = ams_action_is_filament_operation(firmware_action_) ||
                        firmware_action_ == AmsAction::SELECTING;
    const bool changing =
        (hh_in_print_ || moving) && next_tool_ >= 0 && next_tool_ < static_cast<int>(ttg.size());
    system_info_.pending_target_slot = changing ? ttg[static_cast<size_t>(next_tool_)] : -1;
    system_info_.pending_target_tool = changing ? next_tool_ : -1;
}

void AmsBackendHappyHare::refresh_bowden_travel_locked() {
    // bowden_progress is Happy Hare's own share of the bowden holding filament during
    // a bowden move: it counts up on a load and down on an unload.
    const int gate = system_info_.current_slot;
    const bool moving =
        firmware_action_ == AmsAction::LOADING || firmware_action_ == AmsAction::UNLOADING;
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

    // printer.mmu.action: a known word leaves the detail empty so AmsState shows it translated.
    if (core.action) {
        bool recognized = true;
        firmware_action_ = ams_action_from_string(*core.action, &recognized);
        if (firmware_action_ != AmsAction::IDLE) {
            filament_op_left_idle_ = true;
        }
        if (hh_op_unanswered_ && ams_action_is_filament_operation(firmware_action_)) {
            filament_op_action_ = firmware_action_;
        }
        system_info_.action = published_for_locked(firmware_action_);
        action_word_ = *core.action;
        system_info_.operation_detail = recognized ? std::string() : *core.action;
        spdlog::trace("[AMS HappyHare] Action: {} ({}), published {}",
                      ams_action_to_string(firmware_action_), *core.action,
                      ams_action_to_string(system_info_.action));

        // Drive the toolchange step bar from the action transition (HH has no
        // narration). Deferred to main thread inside the helper.
        sync_narration_step(firmware_action_);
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
        // Field absent entirely. Every Happy Hare we know of publishes it, so this
        // is a fork or a version we have not seen; assume supported rather than
        // silently removing a control the machine may well have. Deliberately not
        // the same as the pre-status default, which is false so that a system
        // without a bypass never flashes the UI up and then withdraws it.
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
    // Logged at info rather than trace, and on every change rather than never:
    // false here removes the entire bypass UI (sidebar toggle, Device Operations
    // section, path node) and this flag is the sole reason. v3 derives
    // printer.mmu.has_bypass from [mmu_machine] has_bypass, which defaults to 0
    // for mmu_vendor "Other", and on type-A selectors ANDs it with the calibrated
    // bypass offset, so an owner with a physical bypass can legitimately see
    // false and have no way to tell that from a bug in us. v4 publishes
    // printer.mmu.has_bypass as a constant true and puts each unit's answer on
    // mmu_machine.
    // Until the connect-time query names v4's units, a v4 frame asserts nothing.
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

    // Cache the raw values. The LOADED stamp is applied by
    // refresh_gate_statuses_locked() at the end of the frame rather than here,
    // because it depends on gate/filament — which arrive in their own deltas,
    // without gate_status (#1199).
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

    // Fallback: gate_color hex strings ["ffffff", "000000", ...]
    //
    // An empty entry is Happy Hare stating this gate has no colour. Anything
    // else that will not read is a value we cannot make sense of rather than a
    // gate with nothing in it, so the last readable word stands.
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

    // gate_name and gate_filament_name (EMU and 4.x publish only the latter)
    // name a gate together: its gate_name where that is set, else its
    // gate_filament_name, an empty one clearing it. Each key's last word per
    // gate is kept, since a frame carries only the keys that changed.
    //
    // The precedence is decided on what the MMU states, never on
    // SlotInfo::color_name: a user's own name is merged into that field, so
    // asking it would let a person's edit choose which of the MMU's two keys
    // the vendor-cache record believes.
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

    // ttg_map (tool-to-gate mapping): update both legacy and registry tool maps.
    // Firmware-sourced: HH publishes the whole ttg_map in get_status() (mmu.py
    // get_status), so this array IS what the MMU currently believes, not our
    // intent. The optimistic counterpart is set_tool_mapping()'s own write below,
    // which precedes the MMU_TTG_MAP send (#1270).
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

    // The endless-spool ENABLE bit gates apply_endless_spool_backup() on v3,
    // whose MMU_ENDLESS_SPOOL ignores GROUPS while disabled. A future HH that
    // drops both keys leaves the flag at its last value rather than silently
    // flipping to off.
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
        key.unit = unit_index_for_gate(info, key.gate);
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
            unit = unit_index_for_gate(info, selected_gate);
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

void AmsBackendHappyHare::apply_mmu_drying_locked(const happy_hare::DryingDelta& drying) {
    if (drying.object) {
        // Traditional object format: {active, current_temp, target_temp, ...}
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
        // EMU per-gate array format: ["", "", ...] or ["active", "", ...]
        // Values: "active", "queued" = heater on; "complete", "canceled", "" = off.
        // Presence says the environment manager is loaded, which it always is, so it
        // does NOT imply a heater exists. Only a configured heater sets `supported`.
        bool any_active = false;
        for (const auto& state : *drying.per_gate) {
            if (state == "active" || state == "queued") {
                any_active = true;
            }
        }
        gate_drying_states_ = *drying.per_gate;
        dryer_info_.active = any_active;
        // Once the gates HelixScreen selected have been seen drying, a frame with none of
        // them queued or active is the cycle ending (complete or cancelled at the
        // printer), and a later temperature change must not reach them.
        if (!dry_gates_.empty()) {
            const bool live = std::any_of(dry_gates_.begin(), dry_gates_.end(), [this](int g) {
                const auto st = helix::printer::zone_drying_state_from_firmware(
                    g >= 0 && g < static_cast<int>(gate_drying_states_.size())
                        ? gate_drying_states_[static_cast<size_t>(g)]
                        : std::string{});
                return st == helix::printer::ZoneDryingState::Active ||
                       st == helix::printer::ZoneDryingState::Queued;
            });
            if (live) {
                dry_gates_seen_live_ = true;
            } else if (dry_gates_seen_live_) {
                forget_dry_gates_locked();
            }
        }
        track_drying_live_locked();
        spdlog::trace("[AMS HappyHare] Dryer state (array): active={}", any_active);
    }
}

void AmsBackendHappyHare::track_drying_live_locked() {
    const std::time_t now = now_fn_();
    // HelixScreen's own stop-and-start is settling: the frame between the two commands is
    // not the new cycle ending, nor the new cycle one started elsewhere.
    const bool settling = now < own_start_settles_at_;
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
        } else if (it->second.seen_live && !settling) {
            it = reported_dry_cycles_.erase(it);
        } else {
            ++it;
        }
    }

    const bool was_live = std::any_of(dry_units_.begin(), dry_units_.end(),
                                      [](const auto& u) { return u.second.live; });
    for (const int unit : live_units) {
        DryUnitWatch& w = dry_units_[unit];
        if (!w.live) {
            w = DryUnitWatch{};
            w.live = true;
            w.undescribed_since = now;
        }
    }
    for (auto it = dry_units_.begin(); it != dry_units_.end();) {
        it = live_units.count(it->first) != 0 ? std::next(it) : dry_units_.erase(it);
    }

    if (!was_live && !live_units.empty() && !settling) {
        // A cycle HelixScreen did not just start: whatever HelixScreen started earlier
        // never became this one.
        forget_own_dry_cycle_locked();
    } else if (was_live && live_units.empty() && !settling) {
        forget_dry_cycle_locked();
    }
}

void AmsBackendHappyHare::forget_own_dry_cycle_locked() {
    // The length is HelixScreen's only while it started a cycle; otherwise a firmware that
    // reports its own (the drying_state object) owns it.
    if (dry_end_epoch_ > 0) {
        dryer_info_.duration_min = 0;
        dryer_info_.remaining_min = 0;
    }
    dry_end_epoch_ = 0;
    dry_humidity_target_.reset();
}

void AmsBackendHappyHare::forget_dry_cycle_locked() {
    // The cycle ended, wherever it was started: its clock and targets go with it, so the
    // next cycle never shows them as its own.
    reported_dry_cycles_.clear();
    forget_own_dry_cycle_locked();
}

bool AmsBackendHappyHare::dry_cycle_described_locked(int unit) const {
    return reported_dry_cycles_.count(unit) != 0 || reported_dry_cycles_.count(-1) != 0 ||
           (dry_end_epoch_ > 0 && (dry_unit_ < 0 || dry_unit_ == unit));
}

void AmsBackendHappyHare::on_console_text(std::string_view text) {
    if (happy_hare::parse_drying_cycle_ended(text)) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const std::time_t now = now_fn_();
            if (now < own_start_settles_at_) {
                // The cycle HelixScreen just stopped to start again.
                spdlog::debug("[AMS HappyHare] Drying end while restarting: {}", text);
                return;
            }
            if (dry_units_.size() <= 1) {
                forget_dry_cycle_locked();
                // Ended, so not one to ask about; its drying_state follows.
                for (auto& [unit, w] : dry_units_) {
                    w.undescribed_since = 0;
                }
            } else {
                // The line names no unit. Forget every report and ask again about the units
                // still drying once drying_state has said which one ended.
                reported_dry_cycles_.clear();
                for (auto& [unit, w] : dry_units_) {
                    w = DryUnitWatch{};
                    w.live = true;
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
    // MMU_HEATER with no STOP, TEMP or DRY, only the unit's UNIT= or GATES= target, changes
    // nothing on Happy Hare 3 or 4: it prints the unit's running cycle in every console.
    // Never during a print, where a console line is noise and some setups run macros on
    // any G-code; the query waits for the print to end.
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
            if (send_heater_command("MMU_HEATER", unit).success()) {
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

void AmsBackendHappyHare::converge_mmu_locked(MmuFrame& frame) {
    file_gate_readings_locked(frame);

    // Paint every gate from the lane, after the filing above has put this
    // frame's readings on it. The gate map is the only thing Happy Hare states
    // about a binding, and what it cannot carry - a user's own identity - comes
    // from the lane, so this has to read a model that already holds both. Every
    // gate rather than the ones one key happened to mention: a lane a key is
    // silent about still resolves, and a gate with no records at all resolves
    // to nothing observed and keeps every value the parse set. The clear runs
    // first because the struct persists across frames: without it a field an
    // earlier paint wrote outlives the record that stated it, and the paint
    // below faithfully keeps it there.
    for (int gate = 0; gate < slots_.slot_count(); ++gate) {
        if (auto* entry = slots_.get_mut(gate)) {
            prepare_lane_repaint_locked(gate, entry->info);
            apply_resolved_lane(entry->info, gate);
        }
    }

    // Re-derive every gate's status from the cached gate_status array plus the
    // gate/filament pair this frame may have moved. Unconditional, and last, so
    // no ordering between the three keys can leave a stale stamp behind.
    refresh_gate_statuses_locked();

    apply_fault_edge_locked(frame);
}

void AmsBackendHappyHare::file_gate_readings_locked(MmuFrame& frame) {
    // Gate status is the only thing Happy Hare senses. Everything else in the
    // gate map is mmu_vars.cfg remembering a declaration somebody made once,
    // which is a cache and not a reading, so the two are filed apart.
    //
    // -1 is the MMU saying it does not know, not a gate it found empty, so the
    // record holds no reading rather than an assertion of absence. Reading the
    // cached array rather than SlotInfo::status is what keeps the merged
    // struct out of this: slot_status_from_happy_hare() is the one rule for
    // what a gate_status integer means, and slot_status_reports_filament() the
    // one rule for what a status says about occupancy.
    for (size_t i = 0; i < gate_status_raw_.size(); ++i) {
        // The gate count is fixed by the first gate_status frame, so a longer
        // array later names gates this backend has no slot for. Those are not
        // lanes, and a record on one is a phantom position nothing owns.
        if (!slots_.get(static_cast<int>(i))) {
            continue;
        }
        ams::Observation sensed(ams::ObservationSource::Sensed);
        sensed.present =
            slot_status_reports_filament(slot_status_from_happy_hare(gate_status_raw_[i]));
        ams::ingest(lane_id(static_cast<int>(i)), sensed);

        // An empty gate that now holds filament is an insert. The gate map
        // carries no material or colour the reader read off the spool - those
        // keys are a remembered declaration, not a reading - so the spool_id
        // binding is the only word on what went in: a gate the MMU names keeps
        // its details silently either way (same spool, or the binding verdict
        // swaps them), and an unnamed gate asks. entry->info.status still
        // holds the previous frame's stamp here; refresh_gate_statuses_locked
        // rewrites it after this loop.
        if (sensed.present) {
            const auto* entry = slots_.get(static_cast<int>(i));
            const auto binding = gate_readings_.find(static_cast<int>(i));
            const bool binding_names_spool =
                binding != gate_readings_.end() && binding->second.spoolman_id.value_or(0) > 0;
            if (entry->info.status == SlotStatus::EMPTY && !binding_names_spool) {
                frame.unverified_insert_gates.push_back(static_cast<int>(i));
            }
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

        // The gate Happy Hare reports loaded reads LOADED whatever its fill
        // state is, including gate_status 2 (from_buffer), so a buffered gate
        // reads seated while it feeds the toolhead.
        //
        // gate_status 0 is the deliberate exception. An empty gate that Happy
        // Hare still names as loaded is a runout: the filament it already fed is
        // at the toolhead, but the gate has nothing left, and load_filament()'s
        // "slot not available" refusal keys on EMPTY. That disagreement with the
        // aggregate pair is also why this backend does not claim
        // has_per_slot_loaded_authority() — see the comment there.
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

    // Bare MMU_RECOVER: HH detects the filament position with its own
    // sensors. Our loaded flag reads false for every position HH reports as
    // Unknown, so asserting it would tell HH "unloaded" about filament stuck
    // mid-bowden. State-only, so it stays available on a cold nozzle.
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

    // HH sends notices through log_error on purpose, so a console client shows
    // them: `!! Alert: ...` (the heater auto-heated for a gate) and
    // `!! Warning: Klipper reported out of range gcode position ...` (a park
    // position adjusted). Neither stops anything, so neither is the sticky error
    // the generic `!!`-while-printing rule makes. Only those wordings: a user
    // macro's own `!! Warning:` still reaches the generic rule.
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

AmsAction AmsBackendHappyHare::published_for_locked(AmsAction reported) const {
    if (!hh_op_unanswered_) {
        return reported;
    }
    switch (reported) {
    case AmsAction::IDLE:
    case AmsAction::SELECTING:
    case AmsAction::RESETTING:
    case AmsAction::CHECKING:
        return filament_op_action_;
    default:
        return reported;
    }
}

void AmsBackendHappyHare::end_filament_op_locked(uint64_t op) {
    if (op == filament_op_seq_) {
        release_filament_op_hold_locked();
    }
}

void AmsBackendHappyHare::release_filament_op_hold_locked() {
    if (!hh_op_unanswered_) {
        return;
    }
    hh_op_unanswered_ = false;
    system_info_.action = firmware_action_;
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

namespace {
/// Happy Hare 4.2 reads an empty form_tip_macro as no tip forming; before it,
/// an unload failed looking for a macro named ''.
constexpr double kEmptyTipMacroSkipsSince = 4.2;
} // namespace

void AmsBackendHappyHare::apply_tip_method_config(const nlohmann::json& settings,
                                                  const happy_hare::MachineLayout& layout) {
    // form_tip_macro decides the tip method the way Happy Hare does internally: a macro
    // name containing "cut" (e.g., _MMU_CUT_TIP) is a cutter system, anything else
    // (e.g., _MMU_FORM_TIP) is tip-forming.
    if (!layout.v4 && !json_util::find_object(settings, "mmu")) {
        spdlog::debug("[AMS HappyHare] No mmu section in configfile settings");
        return;
    }

    TipMethod method = TipMethod::NONE;
    const nlohmann::json* macro_value =
        happy_hare::find_config_param(settings, layout, "form_tip_macro");

    if (macro_value && macro_value->is_string()) {
        std::string macro = macro_value->get<std::string>();

        // Convert to lowercase for comparison (same as Happy Hare)
        std::string lower_macro = helix::text_io::to_lower(macro);

        if (lower_macro.empty() && layout.since(kEmptyTipMacroSkipsSince)) {
            method = TipMethod::NONE;
        } else if (lower_macro.find("cut") != std::string::npos) {
            method = TipMethod::CUT;
        } else {
            method = TipMethod::TIP_FORM;
        }

        spdlog::info("[AMS HappyHare] Tip method from config: {} (form_tip_macro={})",
                     tip_method_to_string(method), macro);
    } else {
        // No form_tip_macro configured — default to tip-forming
        // (Happy Hare default macro is _MMU_FORM_TIP, not a cutter)
        method = TipMethod::TIP_FORM;
        spdlog::info("[AMS HappyHare] No form_tip_macro in config, defaulting "
                     "to TIP_FORM");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.tip_method = method;
    }

    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendHappyHare::apply_selector_type_config(const nlohmann::json& settings,
                                                     const nlohmann::json& live_mmu_machine) {
    // VirtualSelector = Type B (hub topology: 3MS, Box Turtle, Night Owl, Angry Beaver)
    // LinearSelector/RotarySelector/ServoSelector = Type A (linear: ERCF, Tradrack)
    // Each unit names its own, so a mixed rig gets one topology per unit.
    auto units = happy_hare::read_machine_units(settings, live_mmu_machine);
    if (units.empty()) {
        spdlog::debug("[AMS HappyHare] No mmu_machine fields for selector type");
        return;
    }
    for (size_t u = 0; u < units.size(); ++u) {
        spdlog::info("[AMS HappyHare] Unit {}: selector {}, gates {}+{} '{}'", u,
                     units[u].selector_type, units[u].first_gate, units[u].num_gates,
                     units[u].display_name);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!units[0].selector_type.empty()) {
            selector_type_ = units[0].selector_type;
        }
        machine_units_ = std::move(units);
#if HELIX_HAS_PATH_SENSORS
        // A unit-prefixed sensor object read before the unit list placed nowhere, and
        // Moonraker resends it only when it changes.
        for (const auto& [name, raw] : sensor_object_raw_) {
            apply_sensor_object_locked(name, raw);
        }
#endif
        if (slots_.is_initialized()) {
            // The first gate_status frame usually lands before this answer, and
            // the machine's own split is the one to show.
            initialize_slots(slots_.slot_count());
        } else {
            update_unit_topologies();
        }
    }

    emit_event(EVENT_STATE_CHANGED);
}

// Heater Config Query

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
    // Enclosure heaters and environment sensors, each either one shared object
    // (filament_heater / environment_sensor) or one per gate (filament_heaters /
    // environment_sensors). A multi-unit rig whose units differ is read as one
    // entry per gate across every unit; get_system_info() maps each unit to its own.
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
            // MMU_HEATER TEMP=<t> with DRY unset re-sends the setpoint and updates the
            // running cycle's tracked target. TIMER is read only on the DRY=1 path, and
            // DRY=1 during a cycle is refused, so the duration needs a stop and restart.
            dryer_info_.supports_live_temp = true;
            dryer_info_.supports_live_duration = false;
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

// Config Defaults Query

void AmsBackendHappyHare::apply_config_defaults(const nlohmann::json& settings,
                                                const happy_hare::MachineLayout& layout) {
    // Initial values of speeds and distances. These serve as defaults until the
    // user overrides them via the UI.
    if (!layout.v4 && !json_util::find_object(settings, "mmu")) {
        spdlog::debug("[AMS HappyHare] No mmu section in configfile for defaults");
        return;
    }

    auto parse_float = [&](const char* key, float& out) {
        if (const auto v = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, key))) {
            out = *v;
        }
    };

    auto parse_int = [&](const char* key, int& out) {
        if (const auto v = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, key))) {
            out = static_cast<int>(*v);
        }
    };

    {
        std::lock_guard<std::mutex> lock(mutex_);

        parse_float("gear_from_buffer_speed", config_defaults_.gear_from_buffer_speed);
        parse_float("gear_from_spool_speed", config_defaults_.gear_from_spool_speed);
        parse_float("gear_unload_speed", config_defaults_.gear_unload_speed);
        parse_float("selector_move_speed", config_defaults_.selector_move_speed);
        parse_float("extruder_load_speed", config_defaults_.extruder_load_speed);
        parse_float("extruder_unload_speed", config_defaults_.extruder_unload_speed);
        parse_float("toolhead_sensor_to_nozzle", config_defaults_.toolhead_sensor_to_nozzle);
        parse_float("toolhead_extruder_to_nozzle", config_defaults_.toolhead_extruder_to_nozzle);
        parse_float("toolhead_entry_to_extruder", config_defaults_.toolhead_entry_to_extruder);
        parse_float("toolhead_ooze_reduction", config_defaults_.toolhead_ooze_reduction);
        parse_int("sync_to_extruder", config_defaults_.sync_to_extruder);
        parse_int("clog_detection", config_defaults_.clog_detection);
        config_defaults_.detection_length = happy_hare::read_config_number(
            happy_hare::find_config_param(settings, layout, "detection_length"));
        if (const auto temp = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, "default_extruder_temp"));
            temp && *temp > 0) {
            config_defaults_.default_extruder_temp = static_cast<int>(std::lround(*temp));
        }
        if (const auto v = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, "autotune_rotation_distance"))) {
            config_defaults_.autotune_rotation_distance = *v != 0.0f;
        }
        // A Klipper restart dropped any AUTOTUNE= sent before it.
        sync_feedback_autotune_sent_.reset();

        config_defaults_.loaded = true;

        spdlog::info("[AMS HappyHare] Config defaults loaded: "
                     "gear_buf={}, gear_spool={}, gear_unload={}, "
                     "ext_load={}, ext_unload={}, "
                     "sensor_to_nozzle={}, extruder_to_nozzle={}",
                     config_defaults_.gear_from_buffer_speed,
                     config_defaults_.gear_from_spool_speed, config_defaults_.gear_unload_speed,
                     config_defaults_.extruder_load_speed, config_defaults_.extruder_unload_speed,
                     config_defaults_.toolhead_sensor_to_nozzle,
                     config_defaults_.toolhead_extruder_to_nozzle);
    }

    load_persisted_overrides();
}

void AmsBackendHappyHare::apply_blobifier_config(const nlohmann::json& settings) {
    const nlohmann::json* vars = json_util::find_object(settings, "gcode_macro _blobifier_vars");
    const bool margin = vars && vars->contains(kBlobifierMargin) &&
                        json_util::find_object(settings, "gcode_macro blobifier");
    std::lock_guard<std::mutex> lock(mutex_);
    blobifier_skew_margin_ = margin;
}

helix::ams::SkewSupport AmsBackendHappyHare::skew_support() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A toolhead cutter drives to its pin with plain moves, which skew would put off target.
    if (!blobifier_skew_margin_ || system_info_.tip_method == TipMethod::CUT)
        return {};
    return {helix::ams::SkewSupport::Kind::NeedsMargin, "gcode_macro _blobifier_vars",
            kBlobifierMargin};
}

void AmsBackendHappyHare::query_config_from_printer() {
    if (!client_) {
        return;
    }

    // One query feeds every connect-time config reader. The live mmu_machine object comes
    // along because v4 keeps selector_type, filament_heater and environment_sensor there,
    // per unit, and leaves configfile carrying only the version.
    nlohmann::json objects = json_util::null_object({"mmu_machine"});
    objects["configfile"] = json_util::string_array({"settings"});
    // Happy Hare keeps its calibrated bowden lengths there.
    objects["save_variables"] = json_util::string_array({"variables"});
    nlohmann::json params = json_util::objects_params(std::move(objects));

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token](nlohmann::json response) {
            // L081 Mechanism C: defer member access (system_info_, selector_type_,
            // dryer_info_, config_defaults_, emit_event) to main thread.
            token.defer("AmsBackendHappyHare::config_apply", [this,
                                                              response = std::move(response)]() {
                const auto* status = json_util::find_path(response, "result", "status");
                if (!status) {
                    spdlog::warn("[AMS HappyHare] configfile query returned no status");
                    return;
                }
                const auto* settings_obj = json_util::find_path(*status, "configfile", "settings");
                if (!settings_obj || !settings_obj->is_object()) {
                    spdlog::warn("[AMS HappyHare] configfile settings unavailable");
                    return;
                }

                const auto& settings = *settings_obj;
                const nlohmann::json* live_mm = &hh_empty_object();
                if (const auto* mmu_machine = json_util::find_member(*status, "mmu_machine")) {
                    live_mm = mmu_machine;
                }

                const happy_hare::MachineLayout layout =
                    happy_hare::read_machine_layout(settings, *live_mm);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    machine_layout_ = layout;
                    endless_spool_auto_groups_ =
                        happy_hare::read_config_number(
                            happy_hare::find_config_param(settings, layout,
                                                          "endless_spool_auto_groups"))
                            .value_or(0.0F) != 0.0F;
#if HELIX_HAS_TOOL_MAP_EDITOR
                    config_default_ttg_map_ = happy_hare::read_config_int_list(
                        happy_hare::find_config_param(settings, layout, "default_ttg_map"));
                    config_default_es_groups_ =
                        happy_hare::read_config_int_list(happy_hare::find_config_param(
                            settings, layout, "default_endless_spool_groups"));
#endif // HELIX_HAS_TOOL_MAP_EDITOR
                    system_info_.version = layout.version;
                    apply_bypass_support_locked();
                    sync_extras_fields_locked();
                    migrate_record_weights_locked();
                }
                spdlog::info("[AMS HappyHare] Happy Hare {} ({} layout)",
                             layout.version.empty() ? "version unknown" : layout.version,
                             layout.v4 ? "v4" : "v3");

                apply_tip_method_config(settings, layout);
                apply_selector_type_config(settings, *live_mm);
                apply_bowden_lengths(*status);
                apply_heater_config(settings, *live_mm, layout);
                apply_blobifier_config(settings);
                emit_event(EVENT_STATE_CHANGED);
                apply_config_defaults(settings, layout);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[AMS HappyHare] Failed to query configfile: {}", err.message);
        });
}

void AmsBackendHappyHare::load_persisted_overrides() {
    if (!api_) {
        adopt_hh_tuning(nlohmann::json::object(), /*writable=*/false);
        return;
    }
    hh_tuning_reading_ = true;
    auto token = lifetime_.token();
    api_->database_get_item(
        kHhTuningNamespace, kHhTuningKey,
        [this, token](const nlohmann::json& value) {
            token.defer("AmsBackendHappyHare::hh_tuning_read", [this, value]() {
                adopt_hh_tuning(value.is_object() ? value : nlohmann::json::object(), true);
            });
        },
        [this, token](const MoonrakerError& err) {
            // Nothing stored yet reads as an empty document; any other
            // failure keeps what is stored there untouched.
            const bool absent = err.is_not_found();
            if (!absent) {
                spdlog::warn("[AMS HappyHare] Couldn't read the tuning values: {}", err.message);
            }
            token.defer("AmsBackendHappyHare::hh_tuning_unread",
                        [this, absent]() { adopt_hh_tuning(nlohmann::json::object(), absent); });
        });
}

void AmsBackendHappyHare::adopt_hh_tuning(nlohmann::json doc, bool writable) {
    bool changed = false;
    hh_tuning_reading_ = false;
    // Tuning kept in the local config before it lived in Moonraker belongs to
    // the printer this screen drives: it moves there, once.
    auto* config = helix::Config::get_instance();
    if (const nlohmann::json* local = config->try_get_json("/hh_overrides");
        writable && doc.empty() && local && local->is_object()) {
        doc = *local;
        config->get_json("").erase("hh_overrides");
        config->save();
        changed = true;
    }
    // A change made before the read lands on what the read found.
    json_util::for_each_member(hh_tuning_unsaved_,
                               [&](const std::string& key, const nlohmann::json& entry) {
                                   doc[key] = entry;
                                   changed = true;
                               });
    if (writable) {
        hh_tuning_read_ = true;
        hh_tuning_unsaved_ = nlohmann::json::object();
    }
    // An override saved against the built-in default, not the printer's own,
    // still applies: the built-ins stood in whenever the printer's config
    // could not be read. Its record is re-pointed at the real default.
    const ConfigDefaults builtin;
    UserOverrides loaded;
    auto load = [&](const std::string& key, auto& field, auto current_default,
                    auto builtin_default) {
        using T = decltype(current_default);
        std::string name = key;
        // Records saved under the action id selector_speed load too.
        if (!json_util::has_member(doc, name) && key == "selector_move_speed") {
            name = "selector_speed";
        }
        auto* entry = helix::json_util::find_object(doc, name);
        if (entry == nullptr) {
            return;
        }
        const T saved_default =
            static_cast<T>(helix::json_util::safe_double(*entry, "config_default", -999.0));
        auto same = [](T a, T b) { return std::abs(static_cast<float>(a - b)) < 0.01f; };
        if (!same(saved_default, current_default)) {
            if (!same(saved_default, builtin_default)) {
                spdlog::info("[AMS HappyHare] Dropping stale override {} "
                             "(config changed: {} -> {})",
                             key, saved_default, current_default);
                return;
            }
            spdlog::info("[AMS HappyHare] Keeping override {} saved against the built-in "
                         "default {} (printer's default {})",
                         key, saved_default, current_default);
            (*entry)["config_default"] = current_default;
            changed = true;
        }
        const auto value = entry->find("value");
        if (value == entry->end() || !(value->is_number() || value->is_boolean())) {
            spdlog::warn("[AMS HappyHare] Failed to load override {}", key);
            return;
        }
        field = value->get<T>();
        spdlog::debug("[AMS HappyHare] Loaded override {}: {}", key, *field);
    };

    // clang-format off
    load("gear_from_buffer_speed", loaded.gear_from_buffer_speed, config_defaults_.gear_from_buffer_speed, builtin.gear_from_buffer_speed);
    load("gear_from_spool_speed", loaded.gear_from_spool_speed, config_defaults_.gear_from_spool_speed, builtin.gear_from_spool_speed);
    load("gear_unload_speed", loaded.gear_unload_speed, config_defaults_.gear_unload_speed, builtin.gear_unload_speed);
    load("selector_move_speed", loaded.selector_move_speed, config_defaults_.selector_move_speed, builtin.selector_move_speed);
    load("extruder_load_speed", loaded.extruder_load_speed, config_defaults_.extruder_load_speed, builtin.extruder_load_speed);
    load("extruder_unload_speed", loaded.extruder_unload_speed, config_defaults_.extruder_unload_speed, builtin.extruder_unload_speed);
    load("toolhead_sensor_to_nozzle", loaded.toolhead_sensor_to_nozzle, config_defaults_.toolhead_sensor_to_nozzle, builtin.toolhead_sensor_to_nozzle);
    load("toolhead_extruder_to_nozzle", loaded.toolhead_extruder_to_nozzle, config_defaults_.toolhead_extruder_to_nozzle, builtin.toolhead_extruder_to_nozzle);
    load("toolhead_entry_to_extruder", loaded.toolhead_entry_to_extruder, config_defaults_.toolhead_entry_to_extruder, builtin.toolhead_entry_to_extruder);
    load("toolhead_ooze_reduction", loaded.toolhead_ooze_reduction, config_defaults_.toolhead_ooze_reduction, builtin.toolhead_ooze_reduction);
    load("sync_to_extruder", loaded.sync_to_extruder, config_defaults_.sync_to_extruder, builtin.sync_to_extruder);
    // clang-format on

    {
        std::lock_guard<std::mutex> lock(mutex_);
        user_overrides_ = loaded;
    }
    hh_tuning_ = std::move(doc);
    if (changed && writable) {
        write_hh_tuning();
    }
    reapply_overrides();
}

void AmsBackendHappyHare::store_hh_tuning_entry(const std::string& key, nlohmann::json entry) {
    if (hh_tuning_read_) {
        hh_tuning_[key] = std::move(entry);
        write_hh_tuning();
        return;
    }
    hh_tuning_unsaved_[key] = std::move(entry);
    if (api_ && !hh_tuning_reading_) {
        load_persisted_overrides();
    }
}

void AmsBackendHappyHare::write_hh_tuning() {
    if (!api_ || !hh_tuning_read_) {
        return;
    }
    api_->database_post_item(
        kHhTuningNamespace, kHhTuningKey, hh_tuning_, nullptr, [](const MoonrakerError& err) {
            spdlog::warn("[AMS HappyHare] Couldn't save the tuning values: {}", err.message);
        });
}

/// Helper to get the config default float for a given action key
float AmsBackendHappyHare::get_config_default_float(const std::string& key) const {
    if (key == "gear_from_buffer_speed")
        return config_defaults_.gear_from_buffer_speed;
    if (key == "gear_from_spool_speed")
        return config_defaults_.gear_from_spool_speed;
    if (key == "gear_unload_speed")
        return config_defaults_.gear_unload_speed;
    if (key == "selector_move_speed" || key == "selector_speed")
        return config_defaults_.selector_move_speed;
    if (key == "extruder_load_speed")
        return config_defaults_.extruder_load_speed;
    if (key == "extruder_unload_speed")
        return config_defaults_.extruder_unload_speed;
    if (key == "toolhead_sensor_to_nozzle")
        return config_defaults_.toolhead_sensor_to_nozzle;
    if (key == "toolhead_extruder_to_nozzle")
        return config_defaults_.toolhead_extruder_to_nozzle;
    if (key == "toolhead_entry_to_extruder")
        return config_defaults_.toolhead_entry_to_extruder;
    if (key == "toolhead_ooze_reduction")
        return config_defaults_.toolhead_ooze_reduction;
    return 0.0f;
}

/// Helper to get the config default int for a given action key
int AmsBackendHappyHare::get_config_default_int(const std::string& key) const {
    if (key == "sync_to_extruder")
        return config_defaults_.sync_to_extruder;
    return 0;
}

void AmsBackendHappyHare::save_override(const std::string& key, float value) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (key == "gear_from_buffer_speed")
            user_overrides_.gear_from_buffer_speed = value;
        else if (key == "gear_from_spool_speed")
            user_overrides_.gear_from_spool_speed = value;
        else if (key == "gear_unload_speed")
            user_overrides_.gear_unload_speed = value;
        else if (key == "selector_move_speed" || key == "selector_speed")
            user_overrides_.selector_move_speed = value;
        else if (key == "extruder_load_speed")
            user_overrides_.extruder_load_speed = value;
        else if (key == "extruder_unload_speed")
            user_overrides_.extruder_unload_speed = value;
        else if (key == "toolhead_sensor_to_nozzle")
            user_overrides_.toolhead_sensor_to_nozzle = value;
        else if (key == "toolhead_extruder_to_nozzle")
            user_overrides_.toolhead_extruder_to_nozzle = value;
        else if (key == "toolhead_entry_to_extruder")
            user_overrides_.toolhead_entry_to_extruder = value;
        else if (key == "toolhead_ooze_reduction")
            user_overrides_.toolhead_ooze_reduction = value;
    } // end mutex scope

    store_hh_tuning_entry(key,
                          {{"value", value}, {"config_default", get_config_default_float(key)}});
}

void AmsBackendHappyHare::save_override(const std::string& key, int value) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (key == "sync_to_extruder")
            user_overrides_.sync_to_extruder = value;
    } // end mutex scope

    store_hh_tuning_entry(key, {{"value", value}, {"config_default", get_config_default_int(key)}});
}

std::string AmsBackendHappyHare::test_config_param_locked(std::string_view key) const {
    return helix::text_io::to_upper(happy_hare::param_name(key, machine_layout_));
}

void AmsBackendHappyHare::reapply_overrides() {
    // Every active override with its value as MMU_TEST_CONFIG spells it.
    std::vector<std::pair<const char*, std::string>> values;
    auto add_float = [&](const char* key, const std::optional<float>& val, bool integer_fmt) {
        if (val) {
            values.emplace_back(key, integer_fmt ? fmt::format("{:.0f}", *val)
                                                 : fmt::format("{:.1f}", *val));
        }
    };
    auto add_int = [&](const char* key, const std::optional<int>& val) {
        if (val) {
            values.emplace_back(key, std::to_string(*val));
        }
    };

    std::vector<std::string> commands;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Speed sliders (integer format)
        add_float("gear_from_buffer_speed", user_overrides_.gear_from_buffer_speed, true);
        add_float("gear_from_spool_speed", user_overrides_.gear_from_spool_speed, true);
        add_float("gear_unload_speed", user_overrides_.gear_unload_speed, true);
        add_float("selector_move_speed", user_overrides_.selector_move_speed, true);
        add_float("extruder_load_speed", user_overrides_.extruder_load_speed, true);
        add_float("extruder_unload_speed", user_overrides_.extruder_unload_speed, true);
        // Toolhead distances (one decimal)
        add_float("toolhead_sensor_to_nozzle", user_overrides_.toolhead_sensor_to_nozzle, false);
        add_float("toolhead_extruder_to_nozzle", user_overrides_.toolhead_extruder_to_nozzle,
                  false);
        add_float("toolhead_entry_to_extruder", user_overrides_.toolhead_entry_to_extruder, false);
        add_float("toolhead_ooze_reduction", user_overrides_.toolhead_ooze_reduction, false);
        // Int toggles
        add_int("sync_to_extruder", user_overrides_.sync_to_extruder);

        // Each override goes alone, to the unit that takes it: v3 refuses a
        // whole MMU_TEST_CONFIG over one name it does not know, and v4 applies
        // the rest but answers with an error. One no unit takes is left out.
        for (const auto& [key, value] : values) {
            if (auto cmd = test_config_command_locked(key, value)) {
                commands.push_back(std::move(*cmd));
            } else {
                spdlog::info("[AMS HappyHare] Not re-applying {}: no unit takes it", key);
            }
        }
    }

    for (const auto& cmd : commands) {
        spdlog::info("[AMS HappyHare] Re-applying override: {}", cmd);
        execute_gcode(cmd);
    }
}

// Filament Operations

// check_preconditions() provided by AmsSubscriptionBackend

// execute_gcode() provided by AmsSubscriptionBackend

AmsError AmsBackendHappyHare::do_load_filament(int slot_index) {
    std::string cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError gate_valid = validate_slot_index_locked(slot_index);
        if (!gate_valid) {
            return gate_valid;
        }

        const auto* entry = slots_.get(slot_index);
        if (entry && entry->info.status == SlotStatus::EMPTY) {
            return AmsErrorHelper::slot_not_available(lane_noun(), slot_index);
        }
        auto planned = load_command_locked(slot_index);
        if (!planned) {
            return gate_feeds_no_tool(slot_index);
        }
        cmd = std::move(*planned);
    }

    spdlog::info("[AMS HappyHare] Loading from slot {}: {}", slot_index, cmd);
    return dispatch_filament_op(cmd);
}

std::optional<std::string> AmsBackendHappyHare::load_command_locked(int gate) const {
    // MMU_LOAD loads the gate the selector is on and reads no GATE parameter.
    // Any other gate loads through a tool change to a tool mapped to it, which
    // selects that gate first: Happy Hare's own route from a gate to a load.
    if (system_info_.current_slot == gate) {
        return std::string("MMU_LOAD");
    }
    const auto& ttg = system_info_.tool_to_slot_map;
    const int tool_count = static_cast<int>(ttg.size());
    const int current_tool = system_info_.current_tool;
    std::optional<int> tool;
    if (current_tool >= 0 && current_tool < tool_count && ttg[current_tool] == gate) {
        tool = current_tool;
    }
    for (int t = 0; !tool && t < tool_count; ++t) {
        if (ttg[t] == gate) {
            tool = t;
        }
    }
    if (!tool) {
        return std::nullopt;
    }
    // HEAD_LABEL_OK: Happy Hare's T<n> is its lane change, not a head choice
    return fmt::format("T{}", *tool);
}

AmsError AmsBackendHappyHare::gate_feeds_no_tool(int gate) const {
    return AmsError(AmsResult::WRONG_STATE,
                    fmt::format("No tool maps to gate {} and the selector is elsewhere", gate),
                    lv_tr("This slot feeds no tool"), "", gate);
}

AmsError AmsBackendHappyHare::can_load_lane(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || load_command_locked(slot_index)) {
        return AmsErrorHelper::success();
    }
    return gate_feeds_no_tool(slot_index);
}

AmsError AmsBackendHappyHare::do_unload_filament(int /*slot_index*/) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!system_info_.filament_loaded) {
            return AmsErrorHelper::not_loaded();
        }
    }

    spdlog::info("[AMS HappyHare] Unloading filament");
    return dispatch_filament_op("MMU_UNLOAD");
}

AmsError AmsBackendHappyHare::dispatch_filament_op(std::string cmd) {
    uint64_t op = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        op = ++filament_op_seq_;
        filament_op_left_idle_ = false;
        hh_op_unanswered_ = true;
        filament_op_action_ = cmd.rfind("MMU_UNLOAD", 0) == 0 || cmd.rfind("MMU_EJECT", 0) == 0
                                  ? AmsAction::UNLOADING
                                  : AmsAction::LOADING;
    }
    // Happy Hare publishes nothing for a command it refuses (paused, disabled,
    // bypass selected, gate mismatch) or for a pre-op G28 that fails, so the
    // gcode error is the only end such an operation gets. A command it ignores
    // answers ok with the action still at Idle, which only the reply shows.
    return ensure_homed_then(
        cmd, [this, op, cmd]() { on_filament_op_answered(op, cmd); },
        [this, op](const MoonrakerError& err) {
            spdlog::error("[AMS HappyHare] Filament operation failed: {}", err.message);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                end_filament_op_locked(op);
            }
            emit_event(kEventError, err.message);
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs, /*skip_homing=*/false, /*silent=*/true,
        // The callback above only logs, so Klipper's `!!` broadcast stays the
        // thing that shows the user why.
        /*caller_surfaces_errors=*/false);
}

void AmsBackendHappyHare::on_filament_op_answered(uint64_t op, const std::string& cmd) {
    bool ignored = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ignored = op == filament_op_seq_ && !filament_op_left_idle_ &&
                  firmware_action_ == AmsAction::IDLE;
        end_filament_op_locked(op);
    }
    if (ignored) {
        spdlog::warn("[AMS HappyHare] '{}' answered ok but never started", cmd);
        emit_event(kEventOperationIgnored, cmd);
    }
    emit_event(EVENT_STATE_CHANGED);
}

AmsError AmsBackendHappyHare::do_select_slot(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError gate_valid = validate_slot_index_locked(slot_index);
        if (!gate_valid) {
            return gate_valid;
        }
    }

    // Send MMU_SELECT GATE={n} command (Happy Hare uses "gate" in its API)
    const std::string cmd = fmt::format("MMU_SELECT GATE={}", slot_index);

    spdlog::info("[AMS HappyHare] Selecting slot {}", slot_index);
    return execute_gcode(cmd);
}

AmsError AmsBackendHappyHare::do_change_tool(int tool_number) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (tool_number < 0 ||
            tool_number >= static_cast<int>(system_info_.tool_to_slot_map.size())) {
            return AmsErrorHelper::tool_out_of_range(tool_number);
        }
    }

    // Send T{n} command for standard tool change
    // HEAD_LABEL_OK: Happy Hare's T<n> is its lane change, not a head choice
    const std::string cmd = fmt::format("T{}", tool_number);

    spdlog::info("[AMS HappyHare] Tool change to T{}", tool_number);
    return dispatch_filament_op(cmd);
}

// Recovery Operations

AmsError AmsBackendHappyHare::recover() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }
    }

    spdlog::info("[AMS HappyHare] Initiating recovery");
    return execute_gcode("MMU_RECOVER");
}

AmsError AmsBackendHappyHare::reset() {
    std::string cmd = "MMU_HOME";
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }
        cmd += unit_suffix_locked(kAllUnits);
    }

    // Happy Hare uses MMU_HOME to reset to a known state
    spdlog::info("[AMS HappyHare] Resetting (homing selector)");
    return execute_gcode(cmd);
}

// MMU_RECOVER re-syncs Happy Hare's idea of gate state. It moves no filament, so
// it is a fault clear rather than a position recovery.
AmsError AmsBackendHappyHare::clear_fault(int slot_index) {
    // -1 means "no particular gate". MMU_RECOVER without GATE re-syncs the whole
    // selector, the natural system-scoped analogue of AFC's RESET_FAILURE, and
    // the base contract documents -1 as valid. Both UI callers pass current_slot,
    // which is -1 whenever nothing is loaded — the state Reset is pressed in.
    const bool all_gates = (slot_index < 0);

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        if (!all_gates) {
            AmsError slot_err = validate_slot_index_locked(slot_index);
            if (!slot_err) {
                return slot_err;
            }
        }
    }

    if (all_gates) {
        spdlog::info("[AMS HappyHare] Recovering all gates");
        return execute_gcode("MMU_RECOVER");
    }

    // MMU_RECOVER with GATE parameter recovers a specific gate's state
    spdlog::info("[AMS HappyHare] Recovering gate {}", slot_index);
    return execute_gcode("MMU_RECOVER GATE=" + std::to_string(slot_index));
}

std::string AmsBackendHappyHare::build_recover_command(const RecoverStateRequest& request) {
    std::string cmd = "MMU_RECOVER";
    if (request.bypass) {
        cmd += " BYPASS=1";
    } else if (request.slot >= 0) {
        cmd += " GATE=" + std::to_string(request.slot);
    }
    if (request.loaded.has_value()) {
        cmd += *request.loaded ? " LOADED=1" : " LOADED=0";
    }
    return cmd;
}

// State-only like clear_fault(): MMU_RECOVER moves nothing, so it is allowed
// while busy or printing, which is when a confused MMU needs correcting.
AmsError AmsBackendHappyHare::recover_with_state(const RecoverStateRequest& request) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }
        if (request.bypass) {
            if (!system_info_.supports_bypass) {
                return AmsErrorHelper::not_supported("Bypass");
            }
        } else if (request.slot >= 0) {
            AmsError slot_err = validate_slot_index_locked(request.slot);
            if (!slot_err) {
                return slot_err;
            }
        }
    }

    const std::string cmd = build_recover_command(request);
    spdlog::info("[AMS HappyHare] Recovering with asserted state: {}", cmd);
    return execute_gcode(cmd);
}

AmsError AmsBackendHappyHare::preload_lane(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Happy Hare's MMU_PRELOAD refuses while printing, so ours does too.
        AmsError precondition = check_preconditions(/*requires_toolhead_motion=*/true);
        if (!precondition) {
            return precondition;
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    spdlog::info("[AMS HappyHare] Preloading gate {}", slot_index);
    return execute_gcode("MMU_PRELOAD GATE=" + std::to_string(slot_index));
}

bool AmsBackendHappyHare::gate_marked_empty(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_index >= 0 && slot_index < static_cast<int>(gate_status_raw_.size()) &&
           slots_.is_valid_index(slot_index) && gate_status_raw_[slot_index] == 0;
}

std::string AmsBackendHappyHare::mark_available_command(int gate) {
    return fmt::format("MMU_GATE_MAP GATE={} AVAILABLE=1 TEMP=0 QUIET=1", gate);
}

// Bookkeeping like MMU_RECOVER, but it asserts filament the user can see and
// Happy Hare cannot, so it waits for a running print to pause. Spoolman pull
// mode still takes it: gate status stays local there.
AmsError AmsBackendHappyHare::mark_gate_available(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }
        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
        AmsError printing = refuse_if_printing();
        if (!printing) {
            return printing;
        }
    }

    spdlog::info("[AMS HappyHare] Marking gate {} available", slot_index);
    return execute_gcode(mark_available_command(slot_index));
}

std::string AmsBackendHappyHare::eject_unavailable_reason(int slot_index) const {
    if (get_slot_info(slot_index).status != SlotStatus::UNKNOWN) {
        return {};
    }
    return lv_tr("Run Check Slot to see if this gate holds filament");
}

AmsError AmsBackendHappyHare::eject_lane(int slot_index) {
    bool unloads_first = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        unloads_first = system_info_.filament_loaded && system_info_.current_slot == slot_index;
        // Ejecting the loaded gate unloads the toolhead first, so a print
        // refuses it as it refuses Unload.
        AmsError precondition = check_preconditions(/*requires_toolhead_motion=*/unloads_first);
        if (!precondition) {
            return precondition;
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    // MMU_EJECT fully ejects filament from the gate so the spool can be removed.
    // On the loaded gate it runs MMU_UNLOAD first, which parks the toolhead, so
    // that eject homes first and runs as a filament op. Happy Hare decides
    // whether to eject from the position it read before that unload, so without
    // FORCE=1 the loaded gate is only unloaded.
    spdlog::info("[AMS HappyHare] Ejecting gate {}{}", slot_index,
                 unloads_first ? " (unloading first)" : "");
    std::string cmd = "MMU_EJECT GATE=" + std::to_string(slot_index);
    if (unloads_first) {
        return dispatch_filament_op(cmd + " FORCE=1");
    }
    return execute_gcode(cmd);
}

AmsError AmsBackendHappyHare::select_gate(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    spdlog::info("[AMS HappyHare] Selecting gate {} (no load)", slot_index);
    return execute_gcode("MMU_SELECT GATE=" + std::to_string(slot_index));
}

AmsError AmsBackendHappyHare::move_selector(int delta) {
    int target = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        const int count = slots_.slot_count();
        if (count <= 0) {
            return AmsErrorHelper::not_supported("Selector jog");
        }

        // Read the underlying member directly: get_current_slot() locks mutex_.
        int base = system_info_.current_slot;
        if (base < 0) {
            base = 0; // No current / bypass (-1, -2) -> treat as gate 0.
        }
        target = std::clamp(base + delta, 0, count - 1);
    }

    spdlog::info("[AMS HappyHare] Jog selector by {} -> gate {}", delta, target);
    return execute_gcode("MMU_SELECT GATE=" + std::to_string(target));
}

AmsError AmsBackendHappyHare::check_gate(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    spdlog::info("[AMS HappyHare] Checking gate {}", slot_index);
    return execute_gcode("MMU_CHECK_GATE GATE=" + std::to_string(slot_index));
}

AmsError AmsBackendHappyHare::check_all_gates() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }
    }

    spdlog::info("[AMS HappyHare] Checking all gates");
    return execute_gcode("MMU_CHECK_GATE");
}

AmsError AmsBackendHappyHare::do_cancel() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        if (system_info_.action == AmsAction::IDLE) {
            return AmsErrorHelper::success(); // Nothing to cancel
        }
    }

    // MMU_PAUSE can be used to stop current operation
    spdlog::info("[AMS HappyHare] Cancelling current operation");
    return execute_gcode("MMU_PAUSE");
}

// Configuration Operations

namespace {
/// The Clear Spool funnel hands the backend a slot with nothing on it: no
/// material, no declarable colour, no identity text, no spool link of either kind. Only that
/// shape takes the full-wipe path below - an editor commit always carries the
/// whole slot, so a kept value arrives non-empty and stays incremental.
bool is_full_clear(const SlotInfo& info) {
    return !has_tracked_spool(info) && !info.has_filament_info() && info.brand.empty() &&
           info.spool_name.empty();
}

/// Spoolman pull mode refuses local gate-map writes by logging the refusal
/// only, so an edit there is refused before anything is written: the gate map
/// is Spoolman's, and HelixScreen keeps no copy of its own.
AmsError pull_mode_refusal() {
    return AmsError(AmsResult::COMMAND_FAILED, "Happy Hare Spoolman pull mode owns the gate map",
                    lv_tr("this printer fills its gates from Spoolman, so change the spool there"),
                    lv_tr("Make color, material and spool changes in Spoolman."));
}

/// A weight as the gate map's whole grams, -1 for unknown.
int gate_map_grams(float grams) {
    return grams >= 0.0F ? static_cast<int>(std::lround(grams)) : -1;
}

/// Whether @p info moves a weight the gate map holds for the gate @p old
/// describes, compared in the gate map's whole grams.
bool edits_gate_weights(const SlotInfo& old, const SlotInfo& info) {
    return gate_map_grams(info.remaining_weight_g) != gate_map_grams(old.remaining_weight_g) ||
           gate_map_grams(info.total_weight_g) != gate_map_grams(old.total_weight_g);
}

/// True when @p info moves anything the gate map holds for the gate @p old
/// describes. A tool remap is not a gate-map field, and a weight is one only
/// when @p weights (Happy Hare 4.2).
bool edits_gate_map(const SlotInfo& old, const SlotInfo& info, bool weights) {
    return info.material != old.material || info.color_rgb != old.color_rgb ||
           info.spool_name != old.spool_name || info.brand != old.brand ||
           info.spoolman_id != old.spoolman_id || (weights && edits_gate_weights(old, info));
}
} // namespace

AmsError AmsBackendHappyHare::send_gate_edit(const std::string& gcode, int slot_index,
                                             const SlotInfo& info, const SlotInfo& before) {
    std::shared_ptr<EditUndo> undo;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        undo = begin_edit_undo_locked(slot_index, before, info);
    }
    auto written = record_once_written(slot_index, info);
    auto refused = [this, slot_index, undo,
                    withdraw = withdraw_edit_if_rejected(slot_index)](const MoonrakerError& err) {
        if (!err.unanswered()) {
            std::lock_guard<std::mutex> lock(mutex_);
            auto* entry = slots_.get_mut(slot_index);
            if (const auto edit = settle_refused_edit_locked(undo); edit && entry) {
                // The record waits for the gate map, so it never held the edit.
                std::optional<helix::ams::FilamentSlotOverride> unsaved;
                edit->take_off(entry->info, unsaved);
            }
        }
        withdraw(err);
    };
    return execute_gcode(gcode, std::move(written), std::move(refused), /*silent=*/false);
}

void AmsBackendHappyHare::clear_slot_override(int slot_index) {
    // The gate map's own clear went out with the cleared edit that precedes this.
    if (defer_clear_to_firmware_write(slot_index)) {
        return;
    }
    AmsSubscriptionBackend::clear_slot_override(slot_index);
}

AmsError AmsBackendHappyHare::apply_user_edit(int slot_index, const SlotInfo& info) {
    int old_spoolman_id = 0;
    int old_mapped_tool = -1;
    bool old_had_identity = false;
    std::string old_material;
    std::string old_brand;
    bool v4 = false;
    uint32_t old_color_rgb = kAmsDefaultSlotColor;
    SpoolmanMode spoolman_mode = SpoolmanMode::OFF;
    int current_slot = -1;
    std::string old_name;
    int old_temp = 0;
    std::optional<int> default_extruder_temp;
    bool weights = false;
    SlotInfo old_weights;
    SlotInfo before;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!slots_.is_valid_index(slot_index)) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
        }

        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
        }

        // Capture old values BEFORE updating (needed to detect clears / remaps)
        before = entry->info;
        old_spoolman_id = entry->info.spoolman_id;
        old_mapped_tool = entry->info.mapped_tool;
        old_had_identity = has_tracked_spool(entry->info) || entry->info.has_filament_info() ||
                           !entry->info.brand.empty() || !entry->info.spool_name.empty();
        old_material = entry->info.material;
        old_brand = entry->info.brand;
        v4 = is_v4_locked();
        old_color_rgb = entry->info.color_rgb;
        old_name = entry->info.spool_name;
        old_temp = entry->info.nozzle_print_temp();
        weights = gate_map_holds_weights_locked();
        old_weights.remaining_weight_g = entry->info.remaining_weight_g;
        old_weights.total_weight_g = entry->info.total_weight_g;
        spoolman_mode = system_info_.spoolman_mode;
        current_slot = system_info_.current_slot;
        default_extruder_temp = config_defaults_.default_extruder_temp;
        // Spoolman pull mode: Happy Hare refuses local writes to material,
        // colour, name, vendor and spool id, and logs the refusal rather than
        // returning it. The gate map is Spoolman's on this printer, so the
        // edit is refused whole before anything is written. 4.2 refuses the
        // weights there too.
        if (spoolman_mode == SpoolmanMode::PULL && edits_gate_map(entry->info, info, weights)) {
            spdlog::warn("[AMS HappyHare] Spoolman pull mode owns the gate map; gate {} edit "
                         "refused",
                         slot_index);
            return pull_mode_refusal();
        }
        if (slots_.write_edit(slot_index, info)) {
            spdlog::info("[AMS HappyHare] Updated slot {} info: {} {}", slot_index, info.material,
                         info.color_name);
        }
    }

    // Record the user's identity in the override store: the gate map cannot
    // hold brand / spool_name / total weight / colour name at all. An edit the
    // gate map takes is recorded by send_gate_edit(), once it is written.
    const auto record_now = [&] {
        std::lock_guard<std::mutex> lock(mutex_);
        persist_user_record_locked(slot_index, info);
    };

    // From 4.2 the gate map holds the weights, and states them back in whole
    // grams whether this edit writes them or Happy Hare takes a linked spool's.
    if (weights) {
        const auto whole = [](float grams) {
            return grams >= 0.0F ? std::optional<float>(static_cast<float>(gate_map_grams(grams)))
                                 : std::nullopt;
        };
        restate_pending_as_stored(slot_index, std::nullopt, std::string(),
                                  whole(info.remaining_weight_g), whole(info.total_weight_g));
    }

    // Set when the material could not be expressed as a G-code parameter. Reported
    // after every other write has gone out, so a name the gate map cannot store costs
    // the user only the material rather than the whole save — but is never silent.
    std::string rejected_material;

    // Clear Spool: wipe everything the gate map holds for this gate. Happy
    // Hare keeps omitted MATERIAL, COLOR, NAME and VENDOR at their current
    // value, so each is named with an explicit empty value, the only form that
    // empties it (v2/v3 ignore params they do not fetch; VENDOR is v4-only).
    // TEMP names default_extruder_temp, the temperature of a gate with no
    // spool: Happy Hare up to v4.2.0 reads an omitted TEMP as that default, and
    // later versions keep the gate's own, so only the explicit value resets it
    // on every version. Before the configfile arrives there is no default to
    // name and TEMP is left off. Never TEMP=0 (that keeps the current value).
    // Never RESET: on v2/v3 it ignores GATE and wipes every gate. Never
    // AVAILABLE=0 (that marks the gate EMPTY, not unknown).
    if (is_full_clear(info) && old_had_identity) {
        // A job on this gate: the print UI refuses clears while a job holds
        // the machine, so one reaching here is a backstop - rewriting the gate
        // map under a running print is the one thing that must not happen.
        if (api_ && slot_index == current_slot &&
            job_holds_machine(api_->printer_state().print_state().get_print_lifecycle())) {
            spdlog::warn("[AMS HappyHare] Clear of gate {} reached us mid-print; firmware "
                         "write skipped",
                         slot_index);
            record_now();
            emit_event(kEventSlotChanged, std::to_string(slot_index));
            AmsError skipped(AmsResult::COMMAND_FAILED,
                             "A running print is using this gate; firmware write skipped",
                             lv_tr("Couldn't clear the printer's gate map"),
                             lv_tr("A print is running on this gate. HelixScreen cleared its "
                                   "own copy; clear it again once the print finishes."));
            skipped.partially_applied = true;
            return skipped;
        }

        // From 4.2 the gate map holds the weights, and keeps an omitted one;
        // SPOOLID=-1 clears them only when the gate had a spool id to change.
        const std::string temp =
            default_extruder_temp ? fmt::format(" TEMP={}", *default_extruder_temp) : "";
        const std::string wipe = fmt::format(
            "MMU_GATE_MAP GATE={} MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1{}{} QUIET=1",
            slot_index, temp, weights ? " WEIGHT=-1 INITIAL_WEIGHT=-1" : "");
        if (auto err = send_gate_edit(wipe, slot_index, info, before); !err.success()) {
            return err;
        }
        spdlog::debug("[AMS HappyHare] Sent: {}", wipe);

        // Tool-to-gate mapping is a separate Happy Hare concern from
        // MMU_GATE_MAP (which is filament metadata).
        if (info.mapped_tool != old_mapped_tool && info.mapped_tool >= 0) {
            execute_gcode(fmt::format("MMU_TTG_MAP TOOL={} GATE={}", info.mapped_tool, slot_index));
        }

        emit_event(kEventSlotChanged, std::to_string(slot_index));
        return AmsErrorHelper::success();
    }

    // Persist via MMU_GATE_MAP command (Happy Hare stores in mmu_vars.cfg automatically).
    bool has_changes = false;
    std::string cmd = fmt::format("MMU_GATE_MAP GATE={}", slot_index);

    // Color (hex format, no # prefix). A deliberate pure black (#000000)
    // reaches the gate map; the "no color reading" sentinel does not. A
    // sentinel where the gate map held a colour is a clear, and an omitted
    // parameter keeps the current value - the explicit empty is the only form
    // that empties it (the same rule the full-wipe command relies on).
    if (ams::is_declarable_color(info.color_rgb)) {
        cmd += fmt::format(" COLOR={:06X}", info.color_rgb & 0xFFFFFF);
        has_changes = true;
    } else if (ams::is_declarable_color(old_color_rgb)) {
        cmd += " COLOR=";
        has_changes = true;
    }

    // Material (validate to prevent command injection). The material charset is
    // deliberately wider than an identifier's: `PLA+`, `PA6-CF` and `Silk PLA` are
    // all in our own filament database, and gating this on is_safe_gcode_param()
    // drops every one of them. An empty where the gate map held a material is
    // a clear and needs the explicit empty for the same reason as the colour.
    if (!info.material.empty() && IMoonrakerAPI::is_safe_material_param(info.material)) {
        cmd += fmt::format(" MATERIAL={}", IMoonrakerAPI::gcode_param_value(info.material));
        has_changes = true;
    } else if (!info.material.empty()) {
        spdlog::warn("[AMS HappyHare] Skipping MATERIAL - unsafe characters in: {}", info.material);
        rejected_material = info.material;
    } else if (!old_material.empty()) {
        cmd += " MATERIAL=";
        has_changes = true;
    }

    // Vendor (v4 only; older Happy Hare has no such gate-map field). Carried
    // as an explicit empty when the user cleared a brand the gate held.
    if (v4) {
        if (!info.brand.empty() && IMoonrakerAPI::is_safe_material_param(info.brand)) {
            cmd += fmt::format(" VENDOR={}", IMoonrakerAPI::gcode_param_value(info.brand));
            has_changes = true;
        } else if (!info.brand.empty()) {
            spdlog::warn("[AMS HappyHare] Skipping VENDOR - unsafe characters in: {}", info.brand);
        } else if (!old_brand.empty()) {
            cmd += " VENDOR=";
            has_changes = true;
        }
    }

    // Name: the gate map holds it on every version, and an explicit empty
    // clears it.
    if (!info.spool_name.empty() && IMoonrakerAPI::is_safe_material_param(info.spool_name)) {
        if (info.spool_name != old_name) {
            cmd += fmt::format(" NAME={}", IMoonrakerAPI::gcode_param_value(info.spool_name));
            has_changes = true;
        }
    } else if (!info.spool_name.empty()) {
        spdlog::warn("[AMS HappyHare] Skipping NAME - unsafe characters in: {}", info.spool_name);
    } else if (!old_name.empty()) {
        cmd += " NAME=";
        has_changes = true;
    }

    // Spoolman ID (-1 to clear)
    if (info.spoolman_id > 0) {
        cmd += fmt::format(" SPOOLID={}", info.spoolman_id);
        has_changes = true;
    } else if (info.spoolman_id == 0 && old_spoolman_id > 0) {
        cmd += " SPOOLID=-1"; // Clear existing link
        has_changes = true;
    }

    // Weights (4.2): the gate map holds them in whole grams, -1 unknown, and
    // keeps an omitted one.
    if (weights && edits_gate_weights(old_weights, info)) {
        cmd += fmt::format(" WEIGHT={} INITIAL_WEIGHT={}", gate_map_grams(info.remaining_weight_g),
                           gate_map_grams(info.total_weight_g));
        has_changes = true;
    }

    // Temperature: one per gate, named on every write. Happy Hare reads an
    // omitted TEMP as default_extruder_temp, which would overwrite the gate's
    // own, and TEMP=0 as "keep the stored value".
    if (const int temp = info.nozzle_print_temp(); temp > 0 && temp != old_temp) {
        cmd += fmt::format(" TEMP={}", temp);
        has_changes = true;
    } else if (has_changes) {
        cmd += " TEMP=0";
    }

    if (has_changes) {
        if (auto err = send_gate_edit(cmd, slot_index, info, before); !err.success()) {
            return err;
        }
        spdlog::debug("[AMS HappyHare] Sent: {}", cmd);
    } else {
        record_now();
    }

    // Tool-to-gate mapping is a separate Happy Hare concern from MMU_GATE_MAP
    // (which is filament metadata). Emit MMU_TTG_MAP whenever the slot edit
    // path changes mapped_tool — mirrors set_tool_mapping() for the modal flow.
    if (info.mapped_tool != old_mapped_tool && info.mapped_tool >= 0) {
        execute_gcode(fmt::format("MMU_TTG_MAP TOOL={} GATE={}", info.mapped_tool, slot_index));
    }

    // Emit OUTSIDE the lock to avoid deadlock with callbacks
    emit_event(kEventSlotChanged, std::to_string(slot_index));

    if (!rejected_material.empty()) {
        // Every other write above has already gone out, the spool id included.
        return AmsErrorHelper::material_not_sendable(rejected_material, /*rest_saved=*/true);
    }

    return AmsErrorHelper::success();
}

void AmsBackendHappyHare::on_lane_records_read_locked() {
    migrate_record_weights_locked();
}

// Before 4.2 the weights lived only in HelixScreen's extras record, which 4.2's
// narrowing stops reading. Each gate is decided once, at first sight: its weights
// move to the gate map, into a slot the gate map leaves unknown, and the record
// is saved without them. A gate whose weights are Spoolman's (a linked spool, or
// pull mode) sends nothing but drops them from the record too, so they cannot
// land on whatever spool the gate holds later.
void AmsBackendHappyHare::migrate_record_weights_locked() {
    if (!gate_map_holds_weights_locked() || gate_map_remaining_raw_.empty()) {
        return;
    }
    for (int gate = 0; gate < slots_.slot_count(); ++gate) {
        const nlohmann::json* wire = lane_record_wire(gate);
        const auto* entry = slots_.get(gate);
        if (!wire || !entry || weights_migrated_.count(gate) > 0 ||
            gate >= static_cast<int>(gate_map_remaining_raw_.size())) {
            continue;
        }
        const bool spoolman_owned =
            system_info_.spoolman_mode == SpoolmanMode::PULL || entry->info.spoolman_id > 0;
        const float remaining = helix::json_util::safe_float(*wire, "remaining_weight_g", -1.0F);
        const float total = helix::json_util::safe_float(*wire, "total_weight_g", -1.0F);
        if (remaining < 0.0F && total < 0.0F) {
            continue;
        }
        weights_migrated_.insert(gate);
        const auto unknown = [gate](const std::vector<int>& raw) {
            return gate < static_cast<int>(raw.size()) && raw[static_cast<size_t>(gate)] < 0;
        };
        std::string params;
        if (remaining >= 0.0F && unknown(gate_map_remaining_raw_)) {
            params += fmt::format(" WEIGHT={}", gate_map_grams(remaining));
        }
        if (total >= 0.0F && unknown(gate_map_initial_raw_)) {
            params += fmt::format(" INITIAL_WEIGHT={}", gate_map_grams(total));
        }
        if (!params.empty() && !spoolman_owned) {
            spdlog::info("[AMS HappyHare] Moving gate {}'s stored weight to the gate map", gate);
            execute_gcode(fmt::format("MMU_GATE_MAP GATE={}{} TEMP=0 QUIET=1", gate, params));
        }
        // The record is saved through 4.2's extras fields, which leave the weights out.
        if (override_store_ && overrides_.count(gate) > 0) {
            helix::ams::save_override_async(override_store_.get(), gate, overrides_[gate],
                                            backend_log_tag(), "Weight migration", lane_id(gate));
        }
    }
}

void AmsBackendHappyHare::persist_slot_weight(int slot_index, float remaining_weight_g,
                                              float total_weight_g) {
    bool to_gate_map = false;
    bool send = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        to_gate_map = gate_map_holds_weights_locked();
        const auto* entry = slots_.get(slot_index);
        send = to_gate_map && entry && system_info_.spoolman_mode != SpoolmanMode::PULL &&
               entry->info.spoolman_id <= 0 && remaining_weight_g >= 0.0F;
    }
    if (!to_gate_map) {
        AmsSubscriptionBackend::persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
        return;
    }
    if (!send) {
        return;
    }
    std::string cmd = fmt::format("MMU_GATE_MAP GATE={} WEIGHT={}", slot_index,
                                  gate_map_grams(remaining_weight_g));
    if (total_weight_g >= 0.0F) {
        cmd += fmt::format(" INITIAL_WEIGHT={}", gate_map_grams(total_weight_g));
    }
    cmd += " TEMP=0 QUIET=1";
    execute_gcode(cmd);
}

SlotInfo* AmsBackendHappyHare::identity_slot_locked(int slot_index) {
    return cached_slot_locked(slot_index);
}

uint64_t AmsBackendHappyHare::firmware_tool_mapping_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.firmware_mapping_generation();
}

AmsError AmsBackendHappyHare::can_set_tool_mapping(int tool_number, int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return can_set_tool_mapping_locked(tool_number, slot_index);
}

AmsError AmsBackendHappyHare::can_set_tool_mapping_locked(int tool_number, int slot_index) const {
    if (tool_number < 0 || tool_number >= static_cast<int>(system_info_.tool_to_slot_map.size())) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    if (!slots_.is_valid_index(slot_index)) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendHappyHare::set_tool_mapping_impl(int tool_number, int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (auto err = can_set_tool_mapping_locked(tool_number, slot_index); !err.success()) {
            return err;
        }

        for (size_t i = 0; i < system_info_.tool_to_slot_map.size(); ++i) {
            if (i != static_cast<size_t>(tool_number) &&
                system_info_.tool_to_slot_map[i] == slot_index) {
                spdlog::warn("[AMS HappyHare] Tool {} will share slot {} with tool {}", tool_number,
                             slot_index, i);
                break;
            }
        }
    }

    // Send MMU_TTG_MAP command to update tool-to-gate mapping (Happy Hare uses "gate" in its API)
    const std::string cmd = fmt::format("MMU_TTG_MAP TOOL={} GATE={}", tool_number, slot_index);

    spdlog::info("[AMS HappyHare] Mapping T{} to slot {}", tool_number, slot_index);
    return execute_gcode(cmd);
}

// Bypass Mode Operations

AmsError AmsBackendHappyHare::enable_bypass() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }

        if (!helix::bypass_available_for(system_info_)) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This Happy Hare system does not support bypass mode"), "");
        }

        // Twin of the AFC guard in AmsBackendAfc::enable_bypass(), and required
        // for the same reason: allows_implicit_chaining() == false means the
        // sidebar sends one command and lets the backend refuse, but
        // execute_gcode() is fire-and-forget (returns success before Klipper
        // answers), so a refused MMU_SELECT_BYPASS would report success and
        // change nothing. Happy Hare's cmd_MMU_SELECT_BYPASS runs
        // check_if_loaded() and answers only with a `!!` line, which reaches the
        // user as a bare "Operation not possible. Filament is loaded" toast
        // contradicting the success we already reported.
        //
        // Keyed on filament_pos rather than system_info_.filament_loaded because
        // that flag is set solely from filament == "Loaded" — Happy Hare refuses
        // at every position except UNLOADED and UNKNOWN, so an intermediate
        // position (mid-bowden, mid-unload) has to refuse here too.
        if (filament_pos_ != kHappyHarePosUnloaded && filament_pos_ != kHappyHarePosUnknown) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is still loaded. Unload it before enabling bypass."),
                            "");
        }
    }

    // Happy Hare uses MMU_SELECT_BYPASS to select bypass
    spdlog::info("[AMS HappyHare] Enabling bypass mode");
    return execute_gcode("MMU_SELECT_BYPASS");
}

AmsError AmsBackendHappyHare::disable_bypass() {
    std::string cmd = "MMU_HOME";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cmd += unit_suffix_locked(kAllUnits);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        if (system_info_.current_slot != -2) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not active",
                            lv_tr("Bypass mode is not currently active"), "");
        }
    }

    // To disable bypass, select a gate or unload
    // MMU_SELECT GATE=0 or MMU_HOME will deselect bypass
    spdlog::info("[AMS HappyHare] Disabling bypass mode (homing selector)");
    return execute_gcode(cmd);
}

bool AmsBackendHappyHare::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.current_slot == -2;
}

std::optional<bool> AmsBackendHappyHare::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!system_info_.filament_loaded) {
        return false;
    }
    // current_slot: >=0 gate feeding, -1 none, -2 bypass.
    return system_info_.current_slot == -1;
}

// Endless Spool Operations (group-based, runtime-editable on a single unit)

helix::printer::EndlessSpoolCapabilities
AmsBackendHappyHare::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    EndlessSpoolCapabilities caps;
    caps.availability = EndlessSpoolAvailability::Available;
    // Derived from the transport-parsed carrier, never answered independently.
    // mmu.endless_spool_enabled is the only source; when the subscription has
    // not delivered a frame yet the flag is still false, which the NotReady
    // restriction below is what actually communicates.
    caps.enabled =
        system_info_.endless_spool_enabled ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off;

    if (!slots_.is_initialized()) {
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::NotReady;
        caps.enabled = EndlessSpoolEnabled::Unknown;
        return caps;
    }
    // endless_spool_auto_groups: Happy Hare rebuilds the groups from the gate
    // map and ignores GROUPS= without saying so. ENABLE= still works.
    // MMU_ENDLESS_SPOOL is machine-wide: GROUPS= takes one id per gate across
    // every unit (mmu_machine.num_gates) and ENABLE= has no unit, so a
    // multi-unit rig edits and switches like a single unit.
    caps.switchable = true;
    // v3 ignores GROUPS while the feature is off; v4 stores it either way.
    caps.edits_need_enabled = !is_v4_locked();
    if (endless_spool_auto_groups_) {
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::GroupsFollowSlots;
        return caps;
    }
    caps.editability = EndlessSpoolEditability::Group;
    return caps;
}

AmsError AmsBackendHappyHare::apply_endless_spool_enabled(bool enabled) {
    // Happy Hare persists the choice itself (mmu_state_enable_endless_spool).
    return send_endless_spool_switch(std::string("MMU_ENDLESS_SPOOL ENABLE=") +
                                     (enabled ? "1" : "0") + " QUIET=1");
}

helix::printer::EndlessSpoolConfig AmsBackendHappyHare::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!slots_.is_initialized()) {
        return {};
    }
    // One group id per gate, straight from mmu.endless_spool_groups. The lossy
    // "pick the first other member" step is not done here; it is a
    // rendering concern (endless_spool_backup_edges), so a 4-gate group survives
    // as one group instead of four arbitrary arrows.
    std::vector<int> group_ids;
    group_ids.reserve(static_cast<size_t>(slots_.slot_count()));
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const auto* entry = slots_.get(i);
        group_ids.push_back(entry ? entry->info.endless_spool_group : -1);
    }
    return helix::printer::endless_spool_config_from_groups(group_ids);
}

AmsError AmsBackendHappyHare::apply_endless_spool_backup(int slot_index, int backup_slot) {
    std::string csv;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Availability, editability, ranges, self-backup and v3's
        // feature-off refusal are settled by AmsBackend::set_endless_spool_backup().

        const int n = slots_.slot_count();

        // Build the GROUPS array (length == num_gates), indexed by gate. HH requires
        // a non-negative group id for every gate; gates with no group get a fresh
        // standalone id. For a single-unit MMU the gate number equals the global
        // slot index, so slot_index/backup_slot index directly into the array.
        std::vector<int> groups(n, -1);
        int next_unique = 0;
        for (int i = 0; i < n; ++i) {
            const auto* e = slots_.get(i);
            int gate = (e ? e->info.global_index : i);
            if (gate < 0 || gate >= n) {
                gate = i;
            }
            int g = (e && e->info.endless_spool_group >= 0) ? e->info.endless_spool_group : -1;
            groups[gate] = g;
            if (g >= next_unique) {
                next_unique = g + 1;
            }
        }
        for (int i = 0; i < n; ++i) {
            if (groups[i] < 0) {
                groups[i] = next_unique++;
            }
        }

        if (backup_slot < 0) {
            // Remove backup: move this gate into a fresh standalone group.
            int mx = 0;
            for (int g : groups) {
                mx = std::max(mx, g);
            }
            groups[slot_index] = mx + 1;
        } else {
            // Join the backup gate's group so the two back each other up.
            groups[slot_index] = groups[backup_slot];
        }

        for (int i = 0; i < n; ++i) {
            if (i) {
                csv += ',';
            }
            csv += std::to_string(groups[i]);
        }
    }

    spdlog::info("[AMS HappyHare] Setting endless spool: slot {} backup {} -> GROUPS={}",
                 slot_index, backup_slot, csv);
    // No ENABLE=: the guard above already established that endless spool is on,
    // so GROUPS will be honoured, and passing ENABLE=1 would persist a state
    // change the user did not ask for.
    return execute_gcode("MMU_ENDLESS_SPOOL QUIET=1 GROUPS=" + csv);
}

#if HELIX_HAS_TOOL_MAP_EDITOR
namespace {
std::string join_csv(const std::vector<int>& values) {
    std::string csv;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i) {
            csv += ',';
        }
        csv += std::to_string(values[i]);
    }
    return csv;
}
} // namespace

AmsError AmsBackendHappyHare::apply_tool_mapping_batch(const std::vector<int>& target) {
    const std::string cmd = "MMU_TTG_MAP MAP=" + join_csv(target) + " QUIET=1";
    spdlog::info("[AMS HappyHare] Remapping tools: {}", cmd);
    return execute_gcode(cmd);
}

AmsError AmsBackendHappyHare::apply_endless_spool_batch(const std::vector<int>& target) {
    const std::string cmd = "MMU_ENDLESS_SPOOL QUIET=1 GROUPS=" + join_csv(target);
    spdlog::info("[AMS HappyHare] Setting endless spool groups: {}", cmd);
    return execute_gcode(cmd);
}

std::optional<helix::printer::ToolMapState> AmsBackendHappyHare::tool_map_defaults() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const int gates = slots_.slot_count();
    if (gates <= 0) {
        return std::nullopt;
    }
    helix::printer::ToolMapState defaults;
    if (static_cast<int>(config_default_ttg_map_.size()) == gates) {
        defaults.tool_to_slot = config_default_ttg_map_;
    } else {
        for (int g = 0; g < gates; ++g) {
            defaults.tool_to_slot.push_back(g);
        }
    }
    if (static_cast<int>(config_default_es_groups_.size()) == gates) {
        defaults.endless_spool =
            helix::printer::canonical_endless_spool_groups(config_default_es_groups_);
    } else {
        for (int g = 0; g < gates; ++g) {
            defaults.endless_spool.push_back(g);
        }
    }
    return defaults;
}
#endif // HELIX_HAS_TOOL_MAP_EDITOR

AmsError AmsBackendHappyHare::reset_tool_mappings() {
    spdlog::info("[AMS HappyHare] Resetting tool mappings to 1:1");

    int tool_count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tool_count = static_cast<int>(system_info_.tool_to_slot_map.size());
    }

    // Reset to 1:1 mapping (T0→Gate0, T1→Gate1, etc.)
    // Continue on failure to reset as many as possible, return first error
    AmsError first_error = AmsErrorHelper::success();
    for (int tool = 0; tool < tool_count; tool++) {
        AmsError result = set_tool_mapping(tool, tool);
        if (!result.success()) {
            spdlog::error("[AMS HappyHare] Failed to reset tool {} mapping: {}", tool,
                          result.technical_msg);
            if (first_error.success()) {
                first_error = result;
            }
        }
    }

    return first_error;
}

AmsError AmsBackendHappyHare::reset_endless_spool() {
    // ENABLE=1 is for v3, whose handler returns before RESET while endless spool
    // is disabled; RESET=1 then restores both the groups and the enabled flag to
    // the config defaults, overwriting the momentary enable. v4 handles RESET
    // first and returns, so ENABLE=1 changes nothing there.
    spdlog::info("[AMS HappyHare] Resetting endless spool groups to config defaults");
    return execute_gcode("MMU_ENDLESS_SPOOL ENABLE=1 RESET=1 QUIET=1");
}

// Dryer Control (v4 - KMS/EMU hardware)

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

DryerInfo AmsBackendHappyHare::dryer_capabilities_locked(int unit) const {
    DryerInfo out = dryer_info_;
    // MMU_HEATER takes HUMIDITY= from Happy Hare 4 on.
    out.supports_humidity_target = out.supported && is_v4_locked();
    if (!out.supports_humidity_target) {
        out.default_humidity_target.reset();
    }
    // GATES= picks what heats only where every gate has its own heater; on a shared
    // enclosure the one heater warms them all whatever the list says. Before 4.2,
    // ROTATE=1 needs that explicit list and an eSpooler to turn the spools. From
    // 4.2 a gear that turns its spool counts too, and a shared heater rotates every
    // empty gate with no list.
    out.supports_gate_selection =
        out.supported && is_v4_locked() && unit_has_per_gate_heaters_locked(unit);
    if (machine_layout_.since(kSharedHeaterRotationSince)) {
        out.supports_rotation = out.supported && (unit_turns_spools_locked(unit) ||
                                                  unit_gear_rotates_spool_locked(unit));
    } else {
        out.supports_rotation = out.supports_gate_selection && unit_turns_spools_locked(unit);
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

#if HELIX_HAS_AMS_DEVICE_EXTRAS
const char* AmsBackendHappyHare::next_spool_refusal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.spoolman_mode == SpoolmanMode::PULL) {
        return TR_NOOP("Happy Hare's Spoolman mode is pull");
    }
    return nullptr;
}

AmsError AmsBackendHappyHare::assign_next_spool(int spool_id) {
    if (spool_id < 0) {
        return AmsErrorHelper::not_supported("Spool id " + std::to_string(spool_id));
    }
    if (spool_id > 0) {
        if (const char* refusal = next_spool_refusal()) {
            return AmsErrorHelper::not_supported(refusal);
        }
    }
    return execute_gcode(fmt::format("MMU_GATE_MAP NEXT_SPOOLID={}", spool_id));
}
#endif // HELIX_HAS_AMS_DEVICE_EXTRAS

DryerInfo AmsBackendHappyHare::get_dryer_info(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    DryerInfo out = dryer_capabilities_locked(unit);
    // Happy Hare's own cycle, when it publishes one, covers a cycle started
    // anywhere; the end HelixScreen computed at its own start is the fallback.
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
        // MMU_HEATER's report: a cycle started at the console, by a macro, or by
        // HelixScreen, on a Happy Hare that publishes no `drying` status.
        // A value the report lacks falls back to the cycle HelixScreen started, if it did.
        const auto& r = reported->report;
        const std::time_t end = reported->end_epoch > 0 ? reported->end_epoch : dry_end_epoch_;
        out.remaining_min = end > 0 ? dryer_countdown(end, now_fn_()).remaining_min : 0;
        if (r.time_min) {
            out.duration_min = *r.time_min;
        }
        if (!(out.target_temp_c > 0.0f) && r.temp_c) {
            out.target_temp_c = *r.temp_c;
        }
        out.cycle_humidity_target = r.humidity_target ? r.humidity_target : dry_humidity_target_;
    } else if (dry_end_epoch_ > 0) {
        out.remaining_min = dryer_countdown(dry_end_epoch_, now_fn_()).remaining_min;
        out.cycle_humidity_target = dry_humidity_target_;
    }
    return out;
}

std::vector<helix::printer::EnvironmentZone>
AmsBackendHappyHare::get_environment_zones(int unit) const {
    // filament_heaters_, environment_sensors_, gate_drying_states_ and heater_temp_ are
    // all written from the status thread under mutex_ (handle_status for the
    // first three, apply_filament_heater_status for the last). Snapshot them once here
    // rather than reading each under no lock at all.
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

    // Fill in what the pure collapse cannot know: which unit a zone's gates fall in,
    // and the dryer behind its heater. target_temp_c, duration_min and remaining_min
    // stay global: Happy Hare tracks one setpoint and one end-of-cycle clock, not one
    // per box, so a per-zone value for those would be invented rather than reported.
    for (auto& z : zones) {
        z.unit_index = unit_index_for_gate(info, z.gates.empty() ? -1 : z.gates.front());
        if (!z.heater_name.empty()) {
            z.dryer = get_dryer_info(z.unit_index);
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

std::string AmsBackendHappyHare::unit_suffix_locked(int unit) const {
    if (!machine_layout_.v4 || machine_layout_.num_units <= 1) {
        return "";
    }
    return unit == kAllUnits ? std::string(" UNIT=ALL") : " UNIT=" + std::to_string(unit);
}

int AmsBackendHappyHare::active_unit_locked() const {
    return active_unit_ >= 0 ? active_unit_ : 0;
}

bool AmsBackendHappyHare::unit_supports_locked(int unit, happy_hare::UnitFeature feature) const {
    if (unit >= 0 && unit < static_cast<int>(machine_units_.size())) {
        return happy_hare::unit_supports(machine_units_[unit], feature, is_v4_locked());
    }
    happy_hare::MachineUnit fallback;
    fallback.selector_type = selector_type_;
    return happy_hare::unit_supports(fallback, feature, is_v4_locked());
}

std::optional<int> AmsBackendHappyHare::unit_with_locked(happy_hare::UnitFeature feature) const {
    const int active = active_unit_locked();
    if (unit_supports_locked(active, feature)) {
        return active;
    }
    for (int u = 0; u < static_cast<int>(machine_units_.size()); ++u) {
        if (unit_supports_locked(u, feature)) {
            return u;
        }
    }
    return std::nullopt;
}

namespace {
/// The unit capability v4 checks before accepting MMU_TEST_CONFIG @p key.
std::optional<happy_hare::UnitFeature> feature_for_param(std::string_view key) {
    using happy_hare::UnitFeature;
    if (key == "gear_from_buffer_speed")
        return UnitFeature::FilamentBuffer;
    if (key == "selector_move_speed")
        return UnitFeature::SelectorSpeed;
    if (key == "sync_to_extruder")
        return UnitFeature::SyncToExtruder;
    if (key == "clog_detection" || key == "detection_length")
        return UnitFeature::Encoder;
    return std::nullopt;
}

} // namespace

std::optional<int> AmsBackendHappyHare::test_config_unit_locked(std::string_view key) const {
    const int active = active_unit_locked();
    if (happy_hare::param_name(key, machine_layout_).empty()) {
        return std::nullopt;
    }
    // v3 checks only that a parameter names one of its own attributes, which
    // a selector without a moving carriage has no selector_move_speed for.
    if (!is_v4_locked()) {
        return key == "selector_move_speed"
                   ? unit_with_locked(happy_hare::UnitFeature::SelectorSpeed)
                   : std::optional<int>(active);
    }
    // v4 guards these on a fitted sensor, machine-wide.
    if ((key == "toolhead_sensor_to_nozzle" && toolhead_sensor_fitted_ == false) ||
        (key == "toolhead_entry_to_extruder" && extruder_sensor_fitted_ == false)) {
        return std::nullopt;
    }
    if (const auto feature = feature_for_param(key)) {
        return unit_with_locked(*feature);
    }
    return active;
}

std::optional<std::string>
AmsBackendHappyHare::test_config_command_locked(std::string_view key,
                                                const std::string& value) const {
    const auto unit = test_config_unit_locked(key);
    const std::string param = test_config_param_locked(key);
    if (!unit || param.empty()) {
        return std::nullopt;
    }
    return fmt::format("MMU_TEST_CONFIG {}={}{}", param, value,
                       happy_hare::param_is_per_unit(key) ? unit_suffix_locked(*unit)
                                                          : std::string{});
}

std::string AmsBackendHappyHare::heater_suffix_locked(int unit) const {
    const std::string unit_suffix = unit_suffix_locked(unit);
    // Single-unit MMU: omit GATES so HH targets all non-empty gates, the same
    // as a whole-MMU request.
    if (unit < 0 || system_info_.units.size() <= 1) {
        return unit_suffix;
    }
    for (const auto& u : system_info_.units) {
        if (u.unit_index != unit) {
            continue;
        }
        // Target every gate on this unit. NOTE: includes empty gates; per-gate
        // occupancy filtering is a future refinement (needs real EMU hardware).
        std::string csv;
        for (int i = 0; i < u.slot_count; ++i) {
            if (i) {
                csv += ',';
            }
            csv += std::to_string(u.first_slot_global_index + i);
        }
        return csv.empty() ? unit_suffix : (unit_suffix + " GATES=" + csv);
    }
    return unit_suffix;
}

std::vector<std::string> AmsBackendHappyHare::heater_targets_for_unit(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (unit >= 0 || unit_suffix_locked(kAllUnits).empty()) {
        return {heater_suffix_locked(unit)};
    }
    // The whole machine on a multi-unit v4: UNIT=ALL stops at the first unit
    // with no heater, so each heated unit gets its own command.
    std::vector<std::string> targets;
    for (int u = 0; u < static_cast<int>(machine_units_.size()); ++u) {
        const auto& mu = machine_units_[u];
        const bool heated = !mu.filament_heater.empty() ||
                            std::any_of(mu.filament_heaters.begin(), mu.filament_heaters.end(),
                                        [](const std::string& h) { return !h.empty(); });
        if (heated) {
            targets.push_back(heater_suffix_locked(u));
        }
    }
    return targets;
}

std::vector<std::string>
AmsBackendHappyHare::heater_targets_for_gates_locked(const std::vector<int>& gates) const {
    std::map<int, std::vector<int>> by_unit;
    for (int gate : gates) {
        const int unit = unit_index_for_gate(system_info_, gate);
        if (unit < 0) {
            spdlog::warn("[AMS HappyHare] Gate {} is on no unit, left out of MMU_HEATER", gate);
            continue;
        }
        auto& list = by_unit[unit];
        if (std::find(list.begin(), list.end(), gate) == list.end()) {
            list.push_back(gate);
        }
    }
    std::vector<std::string> targets;
    for (auto& [unit, list] : by_unit) {
        std::sort(list.begin(), list.end());
        std::string csv;
        for (int gate : list) {
            if (!csv.empty()) {
                csv += ',';
            }
            csv += std::to_string(gate);
        }
        targets.push_back(unit_suffix_locked(unit) + " GATES=" + csv);
    }
    return targets;
}

AmsError AmsBackendHappyHare::send_heater_command(const std::string& command, int unit) {
    return send_heater_command(command, heater_targets_for_unit(unit));
}

AmsError AmsBackendHappyHare::send_heater_command(const std::string& command,
                                                  const std::vector<std::string>& targets) {
    AmsError result = AmsErrorHelper::not_supported("No unit with a heater");
    for (size_t i = 0; i < targets.size(); ++i) {
        result = execute_gcode(command + targets[i]);
        if (!result.success()) {
            // A drying start that failed part-way leaves no unit heating on its
            // own: the ones already started are stopped again.
            if (command.rfind("MMU_HEATER DRY=1", 0) == 0) {
                for (size_t j = 0; j < i; ++j) {
                    execute_gcode("MMU_HEATER STOP=1" + targets[j]);
                }
            }
            return result;
        }
    }
    return result;
}

AmsError AmsBackendHappyHare::send_heater_stop(const std::vector<std::string>& targets,
                                               std::function<void()> clear_locked) {
    unsigned cycle;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cycle = dry_starts_;
    }
    auto unanswered = std::make_shared<size_t>(targets.size());
    auto stopped = [this, unanswered, cycle, clear_locked = std::move(clear_locked)] {
        if (--*unanswered > 0) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (dry_starts_ != cycle) {
                return;
            }
            clear_locked();
        }
        emit_event(EVENT_STATE_CHANGED);
    };
    AmsError result = AmsErrorHelper::not_supported("No unit with a heater");
    for (const auto& target : targets) {
        result = execute_gcode("MMU_HEATER STOP=1" + target, stopped, nullptr, /*silent=*/true);
        if (!result.success()) {
            return result;
        }
    }
    return result;
}

AmsError AmsBackendHappyHare::start_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    (void)fan_pct; // Happy Hare MMU_HEATER does not accept a FAN parameter
    return start_drying_cycle(temp_c, duration_min, std::nullopt, unit);
}

AmsError AmsBackendHappyHare::start_drying_to_humidity(float temp_c, int duration_min,
                                                       float humidity_pct, int fan_pct, int unit) {
    (void)fan_pct; // Happy Hare MMU_HEATER does not accept a FAN parameter
    std::optional<float> target;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        target = dryer_capabilities_locked(unit).humidity_target(humidity_pct);
    }
    if (!target) {
        return AmsErrorHelper::not_supported("Dryer humidity target");
    }
    return start_drying_cycle(temp_c, duration_min, target, unit);
}

AmsError AmsBackendHappyHare::start_drying_request(const DryingRequest& request) {
    if (request.gates.empty() && !request.rotate) {
        return IDryer::start_drying_request(request);
    }

    std::vector<int> selected;
    std::optional<float> humidity;
    bool shared_heater_rotation = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const DryerInfo caps = dryer_capabilities_locked(request.unit);
        if (!request.gates.empty() && !caps.supports_gate_selection) {
            return AmsErrorHelper::not_supported("Drying selected gates");
        }
        if (request.rotate && !caps.supports_rotation) {
            return AmsErrorHelper::not_supported("Rotating spools while drying");
        }
        if (request.humidity_pct) {
            humidity = caps.humidity_target(*request.humidity_pct);
        }
        // A shared heater (4.2) rotates every empty gate on its own: no GATES=.
        shared_heater_rotation = !caps.supports_gate_selection;
        // ROTATE=1 is refused without an explicit GATES list, so a rotation with no
        // selection names every gate on the unit.
        std::vector<int> gates = request.gates;
        if (gates.empty()) {
            for (const AmsUnit& u : system_info_.units) {
                if (u.unit_index == request.unit) {
                    for (int i = 0; i < u.slot_count; ++i) {
                        gates.push_back(u.first_slot_global_index + i);
                    }
                }
            }
        }
        // Gates on no unit cannot be named in a command; keep the rest, in order.
        for (int gate : gates) {
            if (unit_index_for_gate(system_info_, gate) >= 0 &&
                std::find(selected.begin(), selected.end(), gate) == selected.end()) {
                selected.push_back(gate);
            } else if (unit_index_for_gate(system_info_, gate) < 0) {
                spdlog::warn("[AMS HappyHare] Gate {} is on no unit, left out of MMU_HEATER", gate);
            }
        }
        std::sort(selected.begin(), selected.end());
    }
    if (shared_heater_rotation) {
        return start_drying_cycle(request.temp_c, request.duration_min, humidity, request.unit, {},
                                  /*rotate=*/true);
    }
    if (selected.empty()) {
        return AmsError{AmsResult::WRONG_STATE, "None of the selected gates exist",
                        "No gate to dry", "Select a gate on this unit."};
    }
    (void)request.fan_pct; // Happy Hare MMU_HEATER does not accept a FAN parameter
    return start_drying_cycle(request.temp_c, request.duration_min, humidity, request.unit,
                              std::move(selected), request.rotate);
}

void AmsBackendHappyHare::forget_dry_gates_locked() {
    dry_gates_.clear();
    dry_rotate_ = false;
    dry_gates_seen_live_ = false;
}

AmsError AmsBackendHappyHare::start_drying_cycle(float temp_c, int duration_min,
                                                 std::optional<float> humidity_pct, int unit,
                                                 std::vector<int> gates, bool rotate) {
    DryerLimits limits;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dryer_info_.supported) {
            return AmsErrorHelper::not_supported("Dryer not available on this hardware");
        }
        limits = heater_dryer_limits(dryer_info_);
    }
    // Happy Hare states only its heater_max_temp; the floor and the longest cycle are
    // DryerInfo's defaults, the same range the dryer overlay offers.
    const auto verdict = classify_dryer_request(limits, temp_c, duration_min);
    if (!verdict.accepted()) {
        return dryer_refusal_error(verdict, limits);
    }

    // Happy Hare uses TIMER= (minutes) not DURATION=, and has no FAN parameter.
    // HUMIDITY= ends the cycle early once the box reads at or below it; TIMER still
    // bounds it. Left out, Happy Hare applies its own heater_default_dry_humidity.
    std::string cmd = fmt::format("MMU_HEATER DRY=1 TEMP={:.0f} TIMER={}", temp_c, duration_min);
    if (humidity_pct) {
        cmd += fmt::format(" HUMIDITY={:.0f}", *humidity_pct);
    }
    const bool gate_selection = !gates.empty();
    if (rotate) {
        cmd += " ROTATE=1";
    }

    // heater_targets_for_unit() locks internally, so it is called with no lock held.
    std::vector<std::string> targets;
    if (!gate_selection && !rotate) {
        targets = heater_targets_for_unit(unit);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (gate_selection) {
            targets = heater_targets_for_gates_locked(gates);
        } else if (rotate) {
            // A shared heater rotates every empty gate when GATES= is left out.
            targets = {unit_suffix_locked(unit)};
        }
        ++dry_starts_;
        dryer_info_.duration_min = duration_min;
        dry_end_epoch_ = now_fn_() + static_cast<std::time_t>(duration_min) * 60;
        dry_humidity_target_ = humidity_pct;
        dry_unit_ = unit;
        own_start_settles_at_ = now_fn_() + kOwnStartSettleS;
        // Whatever a report said of the cycle this one replaces is not this one.
        reported_dry_cycles_.clear();
        forget_dry_gates_locked();
        dry_rotate_ = rotate;
        if (gate_selection) {
            dry_gates_ = std::move(gates);
        }
    }

    spdlog::info(
        "[AMS HappyHare] Starting dryer: {:.0f}°C for {} min, humidity target {} (unit {}{})",
        temp_c, duration_min,
        humidity_pct ? fmt::format("{:.0f}%", *humidity_pct) : std::string("none"), unit,
        gate_selection ? ", selected gates" : "");
    return send_heater_command(cmd, targets);
}

AmsError AmsBackendHappyHare::stop_drying(int unit) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dryer_info_.supported) {
            return AmsErrorHelper::not_supported("Dryer not available on this hardware");
        }
    }

    spdlog::info("[AMS HappyHare] Stopping dryer (unit {})", unit);
    return send_heater_stop(heater_targets_for_unit(unit), [this] {
        dry_end_epoch_ = 0;
        dry_humidity_target_.reset();
        forget_dry_gates_locked();
        dryer_info_.active = false;
        dryer_info_.remaining_min = 0;
        dryer_info_.duration_min = 0;
    });
}

AmsError AmsBackendHappyHare::stop_drying_gates(int unit, const std::vector<int>& gates) {
    if (gates.empty()) {
        return stop_drying(unit);
    }
    std::vector<std::string> targets;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dryer_capabilities_locked(unit).supports_gate_selection) {
            return AmsErrorHelper::not_supported("Drying selected gates");
        }
        targets = heater_targets_for_gates_locked(gates);
    }
    if (targets.empty()) {
        return AmsError{AmsResult::WRONG_STATE, "None of the selected gates exist",
                        "No gate to stop", "Select a gate on this unit."};
    }
    // The rest of the cycle keeps running, so its clock and targets stay as they are;
    // the next status frame says which gates are still drying.
    spdlog::info("[AMS HappyHare] Stopping dryer on selected gates (unit {})", unit);
    return send_heater_stop(targets, [this, gates] {
        // A stopped gate leaves the selection, or a later temperature change, which is raw
        // heater control in Happy Hare, would heat it again outside any cycle.
        if (dry_gates_.empty()) {
            return;
        }
        dry_gates_.erase(std::remove_if(dry_gates_.begin(), dry_gates_.end(),
                                        [&gates](int g) {
                                            return std::find(gates.begin(), gates.end(), g) !=
                                                   gates.end();
                                        }),
                         dry_gates_.end());
        if (dry_gates_.empty()) {
            dry_end_epoch_ = 0;
            dry_humidity_target_.reset();
            forget_dry_gates_locked();
        }
    });
}

AmsError AmsBackendHappyHare::update_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    (void)fan_pct; // Happy Hare MMU_HEATER does not accept a FAN parameter

    const bool want_temp = temp_c >= 0.0f;
    const bool want_duration = duration_min > 0;
    if (!want_temp && !want_duration) {
        return AmsErrorHelper::success();
    }

    // TIMER is read only on the DRY=1 path and DRY=1 mid-cycle is refused, so moving the
    // clock means a fresh cycle. Carry the running target when only the duration changed.
    // The restarted cycle keeps the running one's humidity target.
    if (want_duration) {
        // A gate-selected cycle restarts on the same gates, rotating as it was.
        float target = temp_c;
        std::optional<float> humidity;
        std::vector<int> gates;
        bool rotate = false;
        DryerLimits limits;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!want_temp) {
                target = dryer_info_.target_temp_c;
                // Happy Hare may publish no heater target; the unit's own cycle names it
                // while that cycle is still running. A finished cycle's entry restarts nothing.
                const auto left = firmware_dry_seconds_left_locked(unit);
                if (!(target > 0.0f) && left && *left > 0.0 && unit >= 0 &&
                    static_cast<size_t>(unit) < drying_cycles_.size()) {
                    const auto& cycle = drying_cycles_[static_cast<size_t>(unit)];
                    if (cycle && cycle->temp_c) {
                        target = *cycle->temp_c;
                    }
                }
            }
            humidity = dry_humidity_target_;
            gates = dry_gates_;
            rotate = dry_rotate_;
            limits = heater_dryer_limits(dryer_info_);
        }
        // A retime keeps the running target; with none known there is no cycle to retime.
        if (!want_temp && !(target > 0.0f)) {
            return AmsError(AmsResult::WRONG_STATE, "No drying target to restart with",
                            lv_tr("Dryer is not running"));
        }
        // Judged before the stop, so a restart that would be refused leaves the
        // running cycle alone.
        const auto verdict = classify_dryer_request(limits, target, duration_min);
        if (!verdict.accepted()) {
            return dryer_refusal_error(verdict, limits);
        }
        auto stopped = stop_drying(unit);
        if (!stopped.success()) {
            return stopped;
        }
        return start_drying_cycle(target, duration_min, humidity, unit, std::move(gates), rotate);
    }

    // Temperature alone re-sends the setpoint and leaves the cycle and its timer alone. On
    // per-gate heaters a TEMP= names the heaters it turns on, so it goes only to the
    // gates drying.
    std::vector<std::string> gate_targets;
    DryerLimits limits;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!dry_gates_.empty()) {
            gate_targets = heater_targets_for_gates_locked(dry_gates_);
        }
        limits = heater_dryer_limits(dryer_info_);
    }
    if (!dryer_temp_in_range(limits, temp_c)) {
        return dryer_refusal_error({DryerRefusal::Temperature, temp_c, duration_min}, limits);
    }
    const std::string cmd = fmt::format("MMU_HEATER TEMP={:.0f}", temp_c);
    return gate_targets.empty() ? send_heater_command(cmd, unit)
                                : send_heater_command(cmd, gate_targets);
}

} // namespace helix
