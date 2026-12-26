// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_QIDI

#include "ams_backend_qidi.h"

#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_error.h"
#include "app_globals.h"
#include "color_utils.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "dryer_request.h"
#include "filament_macro_profiles.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "macro_param_cache.h"
#include "notice.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "qidi_fault_codes.h"
#include "settings_manager.h"
#include "slot_registry.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

// Backend for the QIDI Box filament changer. Read-path mirrors
// save_variables onto AmsSystemInfo; write-path (load/unload/change_tool)
// is always enabled but not yet validated on real hardware (#1030; protocol
// reference #954; hardware validation still gated on Sib6019).

namespace helix {

namespace tio = helix::text_io;

namespace {
constexpr int kQidiSlotsPerBox = qidi::kSlotsPerBox;
constexpr int kQidiMaxBoxes = qidi::kMaxBoxes;
/// The helper-pack macro that dries with an off timer on firmware without box_extras.
constexpr const char* kBoxDryMacroObject = "gcode_macro HELIX_BOX_DRY";

/// How long past a cycle's end the printer's timer has to act before the app does, and
/// how long the app waits before it asks again.
constexpr std::chrono::seconds kOverrunGraceS{60};

/// The longest cycle HELIX_BOX_DRY accepts.
constexpr std::time_t kMaxDryS = 720 * 60;

bool box_dry_macro_loaded() {
    return helix::MacroParamCache::instance().has_macro("HELIX_BOX_DRY");
}

std::string box_heater_off(int box) {
    return "SET_HEATER_TEMPERATURE HEATER=heater_box" + std::to_string(box) + " TARGET=0";
}

AmsUnit make_qidi_unit(int unit_index) {
    AmsUnit unit;
    unit.unit_index = unit_index;
    unit.name = fmt::format("QIDI Box {}", helix::ui::display_ordinal(unit_index));
    unit.display_name = unit.name;
    unit.slot_count = kQidiSlotsPerBox;
    unit.first_slot_global_index = unit_index * kQidiSlotsPerBox;
    // Connected until enable_box says otherwise: a box that has not reported
    // yet must not read as switched off.
    unit.connected = true;
    unit.topology = PathTopology::HUB;
    unit.hub_tool_label = 0; // every box feeds the one extruder
    // The box publishes no toolhead filament sensor, and none is subscribed.
    unit.has_toolhead_sensor = false;

    for (int local = 0; local < kQidiSlotsPerBox; ++local) {
        const int global = unit.first_slot_global_index + local;
        SlotInfo slot;
        slot.slot_index = local;
        slot.global_index = global;
        slot.status = SlotStatus::UNKNOWN;
        slot.mapped_tool = global;
        unit.slots.push_back(std::move(slot));
    }
    return unit;
}

DryerInfo make_qidi_dryer() {
    DryerInfo d;
    d.supported = true;
    d.allows_during_print = true;
    d.min_temp_c = 35.0f;
    d.max_temp_c = 90.0f;
    d.max_duration_min = 720;
    d.supports_fan_control = false;
    // Default is the plain heater_generic path: SET_HEATER_TEMPERATURE retargets live,
    // and with no box-side timer the duration is our own bookkeeping. apply_box_extras
    // clears both if the firmware turns out to own the cycle.
    d.supports_live_temp = true;
    d.supports_live_duration = true;
    return d;
}

const SlotInfo* find_old_slot(const std::vector<AmsUnit>& units, int global_index) {
    for (const auto& unit : units) {
        if (global_index >= unit.first_slot_global_index &&
            global_index < unit.first_slot_global_index + unit.slot_count) {
            const int local = global_index - unit.first_slot_global_index;
            return unit.get_slot(local);
        }
    }
    return nullptr;
}

const AmsUnit* find_old_unit(const std::vector<AmsUnit>& units, int unit_index) {
    auto it = std::find_if(units.begin(), units.end(), [unit_index](const AmsUnit& unit) {
        return unit.unit_index == unit_index;
    });
    return it == units.end() ? nullptr : &*it;
}

void resize_qidi_units(AmsSystemInfo& info, int box_count) {
    box_count = std::clamp(box_count, 0, kQidiMaxBoxes);
    const auto old_units = info.units;

    std::vector<AmsUnit> units;
    units.reserve(static_cast<size_t>(box_count));
    for (int unit_index = 0; unit_index < box_count; ++unit_index) {
        AmsUnit unit = make_qidi_unit(unit_index);
        if (const AmsUnit* old = find_old_unit(old_units, unit_index)) {
            unit.connected = old->connected;
            unit.firmware_version = old->firmware_version;
            unit.serial_number = old->serial_number;
            unit.environment = old->environment;
        }
        for (auto& slot : unit.slots) {
            if (const SlotInfo* old = find_old_slot(old_units, slot.global_index)) {
                const int local = slot.slot_index;
                const int global = slot.global_index;
                slot = *old;
                slot.slot_index = local;
                slot.global_index = global;
            }
        }
        units.push_back(std::move(unit));
    }

    info.units = std::move(units);
    info.total_slots = box_count * kQidiSlotsPerBox;
}

// Hotend temperature to heat to before driving EXTRUDER_LOAD / M603. Klipper
// rejects extrusion below the configured min_extrude_temp ("Extrude below
// minimum temp"), so we heat to the slot's profile temperature first. Prefer the
// material's upper bound (matches the stock QIDI flow Camden verified — ABS at
// 280) and fall back to a safe universal load temperature when no profile is
// known.
constexpr int kQidiDefaultLoadTempC = 250;

// Cap for the officiall_filas_list.cfg fetch below. The file is a small
// generated INI (fila<N>/colordict/vendor_list sections); this is generous
// enough that a real stock file never hits it. download_file_partial fails
// loud on an over-cap response rather than silently truncating (see
// esp_http_lane.cpp on ESP32), so an oversized file degrades exactly like any
// other fetch failure here: non-fatal, temps stay at defaults.
constexpr size_t kQidiFilasListCapBytes = 32 * 1024;

int load_temp_for_slot(const SlotInfo& slot) {
    if (slot.nozzle_temp_max > 0) {
        return slot.nozzle_temp_max;
    }
    if (slot.nozzle_temp_min > 0) {
        return slot.nozzle_temp_min;
    }
    return kQidiDefaultLoadTempC;
}

// Manual lane-eject via FORCE_MOVE on the box_stepper (#1041). Distance/velocity
// from the QIDI Discord (xenon) + Camden's Q2 measurement: 878 mm fully ejects,
// ~100 mm/s matches the stock feel. Both are the user's, through the eject
// sliders (get_device_actions()) stored in SettingsManager, which stores 0 until
// the user picks a value. May need refining for Plus 4 / Max 4 boxes.
constexpr int kDefaultEjectDistanceMm = 878;
constexpr int kMinEjectDistanceMm = 100;
constexpr int kMaxEjectDistanceMm = 2000;
constexpr int kDefaultEjectVelocityMmS = 100;
constexpr int kMinEjectVelocityMmS = 10;
constexpr int kMaxEjectVelocityMmS = 300;

/// A stored eject setting, or the box's default when none is stored. A FORCE_MOVE
/// with VELOCITY=0/DISTANCE=0 is a degenerate no-op Klipper rejects, so the eject
/// always carries a real number.
int stored_or_default(int stored, int fallback, int lo, int hi) {
    return stored <= 0 ? fallback : std::clamp(stored, lo, hi);
}

int eject_distance_mm() {
    return stored_or_default(helix::SettingsManager::instance().get_ams_eject_distance(),
                             kDefaultEjectDistanceMm, kMinEjectDistanceMm, kMaxEjectDistanceMm);
}

int eject_velocity_mm_s() {
    return stored_or_default(helix::SettingsManager::instance().get_ams_eject_velocity(),
                             kDefaultEjectVelocityMmS, kMinEjectVelocityMmS, kMaxEjectVelocityMmS);
}
} // namespace

nlohmann::json AmsBackendQidi::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() == AmsType::QIDI_BOX) {
        // box_extras carries box_drying_state.box<N>.{dry_state, end_time} for the
        // dryer countdown; save_variables carries slot/box state. Subscribing keeps
        // both pushing live to handle_status().
        objects = helix::json_util::null_object({"box_extras", "save_variables"});
        // Each slot's firmware-resolved filament info, the only resolution
        // for a string product id. Only the "box" field: the rest of the
        // controller is load-state chatter.
        objects["multi_color_controller"] = helix::json_util::string_array({"box"});
        objects[kBoxDryMacroObject] = nullptr;
    }
    return objects;
}

AmsBackendQidi::AmsBackendQidi(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsSubscriptionBackend(api, client) {
    // Populate system_info_ so get_system_info() returns a self-consistent
    // empty-but-initialised snapshot even before any status update arrives.
    system_info_.type = AmsType::QIDI_BOX;
    system_info_.type_name = "QIDI Box"; // i18n: do not translate - product name
    system_info_.total_slots = kNumSlots;
    system_info_.supports_bypass = false;
    system_info_.supports_purge = false;
    system_info_.tip_method = TipMethod::CUT;

    system_info_.units.push_back(make_qidi_unit(0));
    // make_qidi_unit() seeds the identity mapping on the slots; publish the
    // matching forward map so a pre-first-status snapshot is already
    // self-consistent in both directions. No lock: nothing else can observe
    // this instance until the constructor returns.
    rebuild_tool_map_locked();
    slot_rfid_.resize(kNumSlots);

    // Box PTC dryer capabilities (issue #1019). max_temp_c is the settable ceiling
    // (target_max_temp_heater_generic=90); refined from configfile in on_started().
    // Per-unit: one DryerInfo per box, all sharing identical capability defaults.
    dryer_info_.assign(system_info_.units.size(), make_qidi_dryer());
    dry_end_epoch_.assign(system_info_.units.size(), 0);
    dry_off_at_.resize(system_info_.units.size());

    spdlog::debug("{} Backend constructed ({} slots, write-path always on)", backend_log_tag(),
                  kNumSlots);
}

AmsBackendQidi::~AmsBackendQidi() = default;

// Lifecycle hooks

std::optional<helix::ams::TagReading> AmsBackendQidi::tag_reading(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tag_readings_.find(slot_index);
    if (it == tag_readings_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void AmsBackendQidi::drop_firmware_held_fields(helix::ams::Observation& record) const {
    record.material.reset();
    record.color_rgb.reset();
}

void AmsBackendQidi::on_lane_records_read_locked() {
    // A persisted fingerprint from a build whose composite counted the vendor
    // id seeds a baseline the current composite never matches, which would
    // read as a swap at the first poll and clear every record: fold each onto
    // the current shape first. A swap made while HelixScreen was down still
    // clears the stale record, against the persisted fingerprint.
    for (auto& entry : overrides_) {
        entry.second.fingerprint = normalize_legacy_fingerprint(entry.second.fingerprint);
    }
    helix::ams::bind_fingerprint_persistence(rfid_tracker_, override_store_, overrides_);
}

void AmsBackendQidi::on_started() {
    {
        // A start is a new session: the tag readings described the last one.
        std::lock_guard<std::mutex> lock(mutex_);
        tag_readings_.clear();
    }
    open_lane_record_store("qidi");

    if (!client_) {
        return;
    }
    detect_firmware_capabilities();
    if (!client_) {
        return;
    }
    detect_firmware_capabilities();
    // Bootstrap: notify_status_update only carries deltas, so we need an
    // initial snapshot to populate save_variables. Subscribe to the QIDI
    // objects too — Moonraker won't push notifications for anything we
    // haven't subscribed to.
    //
    // Query save_variables + box_extras, and all possible box heater/humidity
    // objects. A machine may have 0..4 physical boxes; missing objects are
    // harmless in Moonraker's query response, and save_variables.box_count gates
    // which units are actually modeled.
    std::vector<std::string> names{"save_variables", "box_extras", kBoxDryMacroObject};
    for (int box = 1; box <= kQidiMaxBoxes; ++box) {
        names.push_back(fmt::format("heater_generic heater_box{}", box));
        names.push_back(fmt::format("aht20_f heater_box{}", box));
        names.push_back(fmt::format("temperature_sensor heater_temp_a_box{}", box));
        names.push_back(fmt::format("temperature_sensor heater_temp_b_box{}", box));
    }
    auto objects = helix::json_util::null_object(names);
    objects["multi_color_controller"] = helix::json_util::string_array({"box"});
    nlohmann::json params = helix::json_util::objects_params(std::move(objects));

    auto token = lifetime_.token();
    client_->send_jsonrpc("printer.objects.query", params, [this, token](nlohmann::json response) {
        // [L081] Mechanism C: defer member access to main thread.
        token.defer("AmsBackendQidi::on_started_apply",
                    [this, response = std::move(response)]() { apply_query_response(response); });
    });
    spdlog::info("{} Bootstrap query issued for save_variables + box_extras", backend_log_tag());

    // Query printer.configfile.settings to refine dryer_info_.max_temp_c from
    // the real Klipper settable ceiling (max_temp or target_max_temp_heater_generic).
    {
        const nlohmann::json cfg_params = helix::json_util::configfile_params({"settings"});
        auto cfg_token = lifetime_.token();
        client_->send_jsonrpc(
            "printer.objects.query", cfg_params,
            [this, cfg_token](nlohmann::json response) {
                cfg_token.defer("AmsBackendQidi::apply_config_settings",
                                [this, response = std::move(response)]() {
                                    const auto* settings = json_util::find_path(
                                        response, "result", "status", "configfile", "settings");
                                    if (!settings || !settings->is_object()) {
                                        spdlog::warn("{} configfile settings unavailable",
                                                     backend_log_tag());
                                        return;
                                    }
                                    apply_config_settings(*settings);
                                    emit_event(EVENT_STATE_CHANGED);
                                });
            },
            [this](const MoonrakerError& err) {
                spdlog::warn("{} configfile query failed: {}", backend_log_tag(), err.message);
            });
    }

    // Also fetch officiall_filas_list.cfg so the temperature profile cache
    // is ready by the time filament_slot<N> entries arrive. The path is the
    // canonical Klipper config location used by box_extras.py.
    //
    // download_file_partial (bounded, in-memory), not download_file
    // (unbounded): the latter is a hard stub on ESP32 (EspHttpLane only
    // supports capped fetches; see esp_rest_api.cpp). Same Range-GET
    // semantics on desktop (moonraker_file_transfer_api.cpp), so this is not
    // an ESP-only call.
    if (api_) {
        auto fila_token = lifetime_.token();
        api_->transfers().download_file_partial(
            "config", "officiall_filas_list.cfg", kQidiFilasListCapBytes,
            [this, fila_token](const std::string& body) {
                // [L081] Defer apply onto main thread — apply_filas_list
                // touches member state under mutex_.
                fila_token.defer("AmsBackendQidi::filas_list_apply",
                                 [this, body]() { apply_filas_list(body); });
            },
            [this](const MoonrakerError& err) {
                spdlog::debug("{} officiall_filas_list.cfg fetch failed: {} "
                              "(non-fatal — temps stay at defaults)",
                              backend_log_tag(), err.message);
            });
    }
}

void AmsBackendQidi::apply_query_response(const nlohmann::json& response) {
    if (!response.is_object()) {
        return;
    }
    auto* result_it = helix::json_util::find_object(response, "result");
    if (result_it == nullptr) {
        return;
    }
    auto* status_it = helix::json_util::find_object(*result_it, "status");
    if (status_it == nullptr) {
        return;
    }
    handle_status(*status_it);
}

void AmsBackendQidi::handle_status(const nlohmann::json& notification) {
    // Controller info first, so a save_variables frame in the same
    // notification resolves its string ids against it.
    bool controller_changed = false;
    if (const auto* mcc_it = json_util::find_object(notification, "multi_color_controller")) {
        std::lock_guard<std::mutex> lock(mutex_);
        controller_changed = apply_controller_status_locked(*mcc_it);
    }

    // Moonraker delivers save_variables changes as
    // `{"save_variables": {"variables": {...}}}`. Unwrap and feed the inner
    // variables payload to parse_save_variables.
    bool parsed_variables = false;
    auto* sv_it = helix::json_util::find_object(notification, "save_variables");
    if (sv_it != nullptr) {
        auto* vars_it = helix::json_util::find_object(*sv_it, "variables");
        if (vars_it != nullptr) {
            parse_save_variables(*vars_it);
            parsed_variables = true;
        }
    }
    if (controller_changed && !parsed_variables) {
        // The ids have not moved, so this pass is one more poll of them.
        nlohmann::json replay;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            replay = identity_vars_;
        }
        if (!replay.empty()) {
            parse_save_variables(replay);
        }
    }

    // Per-box drying state arrives as separate top-level objects:
    //   "heater_generic heater_box<N>" → {temperature, target, power}
    //   "aht20_f heater_box<N>"        → {temperature, humidity}
    // Each physical box maps to the AmsUnit with the same zero-based index.
    apply_heater_status(notification);

    // box_extras carries box_drying_state.box<N>.{dry_state, end_time}
    // which drives the countdown timer shown in the dryer UI.
    if (const auto* be_it = json_util::find_object(notification, "box_extras")) {
        apply_box_extras(*be_it);
    }
    if (const auto* dry_it = json_util::find_object(notification, kBoxDryMacroObject)) {
        apply_box_dry_macro(*dry_it);
    }
    end_overrun_heat();
}

void AmsBackendQidi::end_overrun_heat() {
    std::vector<int> boxes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (drying_timer_supported_) {
            return;
        }
        const auto now = steady_now_fn_();
        for (size_t u = 0; u < dryer_info_.size(); ++u) {
            auto& off_at = dry_off_at_[u];
            if (off_at && dryer_info_[u].target_temp_c > 0.0f && now >= *off_at) {
                off_at = now + kOverrunGraceS;
                boxes.push_back(static_cast<int>(u) + 1);
            }
        }
    }
    for (const int box : boxes) {
        spdlog::warn("{} Box {} is still heating past its drying time; turning it off",
                     backend_log_tag(), box);
        execute_gcode(box_heater_off(box));
    }
}

bool AmsBackendQidi::apply_controller_status_locked(const nlohmann::json& controller) {
    bool changed = false;
    for (const auto& [slot, delta] : qidi::parse_controller_status(controller)) {
        const size_t global = static_cast<size_t>(slot);
        if (controller_slots_.size() <= global) {
            controller_slots_.resize(static_cast<size_t>(kQidiMaxBoxes * kQidiSlotsPerBox));
        }
        ControllerSlotInfo& info = controller_slots_[global];
        const ControllerSlotInfo before = info;
        if (delta.filament_id) {
            info.filament_id = *delta.filament_id;
        }
        if (delta.filament_type) {
            info.filament_type = *delta.filament_type;
        }
        if (delta.vendor) {
            info.vendor = *delta.vendor;
        }
        if (delta.min_temp) {
            info.min_temp = *delta.min_temp;
        }
        if (delta.max_temp) {
            info.max_temp = *delta.max_temp;
        }
        changed |= !(info == before);
        // Paired only from a delta that carried both fields: one carrying either
        // alone may pair the new spool's half with the previous spool's other half.
        if (delta.filament_id && delta.filament_type && !info.filament_id.empty() &&
            !info.filament_type.empty()) {
            product_types_[info.filament_id] = info.filament_type;
        }
    }
    return changed;
}

void AmsBackendQidi::apply_box_extras(const nlohmann::json& box_extras) {
    const auto drying = qidi::parse_box_drying_state(box_extras);
    if (!drying) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    drying_timer_supported_ = true;
    // ENABLE_BOX_DRY owns the cycle and takes END_TIME in whole hours, so a duration change
    // re-quantizes and restarts. Whether re-issuing it with a new TEMP preserves end_time is
    // unverified on hardware, so temp is conservative.
    for (auto& d : dryer_info_) {
        d.supports_live_temp = false;
        d.supports_live_duration = false;
    }
    for (const auto& [unit_index, end_time] : *drying) {
        if (unit_index >= static_cast<int>(dryer_info_.size())) {
            continue;
        }
        set_dry_end_locked(static_cast<size_t>(unit_index), static_cast<std::time_t>(end_time));
    }
}

void AmsBackendQidi::apply_box_dry_macro(const nlohmann::json& variables) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (drying_timer_supported_) {
        return;
    }
    for (size_t u = 0; u < dryer_info_.size(); ++u) {
        const std::string key = "end_" + std::to_string(u + 1);
        if (json_util::has_member(variables, key)) {
            set_dry_end_locked(
                u, static_cast<std::time_t>(json_util::safe_int64(variables, key.c_str())));
        }
    }
}

void AmsBackendQidi::set_dry_end_locked(size_t unit, std::time_t end) {
    const std::time_t now = now_fn_();
    // A cycle started elsewhere (the QIDI stock UI, a console) carries no commanded
    // duration, so a new end takes its first observed remaining as the total the
    // progress ring is drawn against.
    if (end > now && end != dry_end_epoch_[unit]) {
        dryer_info_[unit].duration_min = static_cast<int>((end - now) / 60);
    }
    if (end <= 0) {
        dry_off_at_[unit].reset();
    } else if (end != dry_end_epoch_[unit]) {
        const std::time_t left = end > now ? std::min(end - now, kMaxDryS) : kMaxDryS;
        dry_off_at_[unit] = steady_now_fn_() + std::chrono::seconds(left) + kOverrunGraceS;
    }
    dry_end_epoch_[unit] = end;
    dryer_info_[unit].active = (end > now);
}

void AmsBackendQidi::apply_config_settings(const nlohmann::json& settings) {
    const qidi::ConfigSettings config = qidi::parse_config_settings(settings);
    if (config.dryer_max_temp) {
        std::lock_guard<std::mutex> lock(mutex_);
        // All boxes share the same settable ceiling.
        for (auto& d : dryer_info_) {
            d.max_temp_c = *config.dryer_max_temp;
        }
        spdlog::info("{} Box dryer max temp from config: {}°C", backend_log_tag(),
                     *config.dryer_max_temp);
    }

    // Lane eject (#1041) is a FORCE_MOVE on the box_stepper, which Klipper rejects
    // unless [force_move] enable_force_move: True. Gate supports_lane_eject() on it
    // so we never offer an eject button that would just error.
    const bool force_move = config.force_move;
    const bool has_multi_color = config.has_multi_color;
    fw_force_move_enabled_ = force_move;
    box_uses_multi_color_ = has_multi_color;
    spdlog::info("{} Lane eject {} (multi_color_controller {}, force_move {})", backend_log_tag(),
                 (has_multi_color || force_move) ? "available" : "unavailable",
                 has_multi_color ? "present -> controller dialect" : "absent",
                 force_move ? "enabled" : "disabled/absent");
}

void AmsBackendQidi::apply_heater_status(const nlohmann::json& notification) {
    const auto readings = qidi::parse_heater_status(notification);

    bool any_env = false;
    for (const auto& r : readings) {
        any_env = any_env || r.temp || r.humidity || r.target;
    }
    if (!any_env) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < readings.size() && i < system_info_.units.size(); ++i) {
        const auto& reading = readings[i];
        if (!reading.temp && !reading.humidity && !reading.target) {
            continue;
        }
        auto& env = system_info_.units[i].environment;
        if (!env) {
            env = EnvironmentData{};
        }
        if (reading.temp) {
            env->temperature_c = *reading.temp;
        }
        if (reading.humidity) {
            env->humidity_pct = *reading.humidity;
            env->has_humidity = true;
        }
        if (i < dryer_info_.size()) {
            if (reading.temp) {
                dryer_info_[i].current_temp_c = *reading.temp;
            }
            if (reading.target) {
                dryer_info_[i].target_temp_c = *reading.target;
            }
        }
    }
}

void AmsBackendQidi::rebuild_tool_map_locked() {
    // SlotRegistry::set_tool_mapping() is the canonical implementation of the
    // "a tool maps to exactly one slot" bookkeeping — it maintains both
    // directions in lockstep and evicts whichever side lost a contested tool
    // number. QIDI keeps its slot state on system_info_ rather than in a
    // registry, so run the mapping through a throwaway registry and read both
    // directions back out of it instead of hand-writing the reverse map here.
    const int slot_count = std::max(0, system_info_.total_slots);

    helix::printer::SlotRegistry ledger;
    std::vector<std::string> names;
    names.reserve(static_cast<size_t>(slot_count));
    for (int i = 0; i < slot_count; ++i) {
        names.push_back("slot" + std::to_string(i));
    }
    ledger.initialize("QIDI Box", names);

    for (int i = 0; i < slot_count; ++i) {
        const auto* slot = system_info_.get_slot_global(i);
        if (slot && slot->mapped_tool >= 0) {
            ledger.set_tool_mapping(i, slot->mapped_tool);
        }
    }

    // Write the registry's normalised view back onto the slots: if two slots
    // claimed the same tool number, set_tool_mapping() already dropped the
    // loser, and the badge must not keep showing a tool that no longer routes
    // through that lane.
    for (int i = 0; i < slot_count; ++i) {
        if (auto* slot = system_info_.get_slot_global(i)) {
            slot->mapped_tool = ledger.tool_for_slot(i);
        }
    }

    system_info_.tool_to_slot_map = ledger.tool_map();
}

// The Box states no tag UID: the save_variable table indices for fila and
// colour are the most specific identity it reports, so their composite is the
// spool fingerprint (the same surrogate CFS builds from material_type and
// color_value). The vendor id is not part of it: it names a row in the Box's
// own vendor table, not something the spool carries, so a supplier change
// alone is not a new spool. All-zero ids state nothing, which the tracker
// reads as no signal rather than a fingerprint.
static std::string qidi_slot_fingerprint(const std::string& filament, const std::string& color) {
    if (filament == "0" && color == "0") {
        return "";
    }
    return fmt::format("{}|{}", filament, color);
}

std::string AmsBackendQidi::QidiSlotRfid::filament_token() const {
    return filament_code.empty() ? std::to_string(filament_id) : filament_code;
}

std::string AmsBackendQidi::QidiSlotRfid::color_token() const {
    return color_rgb ? fmt::format("#{:06X}", *color_rgb) : std::to_string(color_id);
}

std::string AmsBackendQidi::normalize_legacy_fingerprint(const std::string& stored) {
    // "fila|color|vendor" from a build whose composite counted the vendor id
    // folds to the two-component shape. Anything with fewer components, or a
    // non-numeric body, is already current or a value no build of ours wrote:
    // left exactly as found.
    const auto first = stored.find('|');
    if (first == std::string::npos) {
        return stored;
    }
    const auto second = stored.find('|', first + 1);
    if (second == std::string::npos || stored.find('|', second + 1) != std::string::npos) {
        return stored;
    }
    const std::string folded = stored.substr(0, second);
    const bool numeric = std::all_of(folded.begin(), folded.end(),
                                     [](char ch) { return ch == '|' || (ch >= '0' && ch <= '9'); });
    return numeric ? folded : stored;
}

void AmsBackendQidi::parse_save_variables(const nlohmann::json& variables) {
    if (!variables.is_object()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);

    helix::json_util::for_each_member(
        variables, [&](const std::string& key, const nlohmann::json& v) {
            if (key.rfind("filament_slot", 0) == 0 || key.rfind("color_slot", 0) == 0 ||
                key.rfind("vendor_slot", 0) == 0) {
                identity_vars_[key] = v;
            }
        });

    if (const auto* step = helix::json_util::find_member(variables, "retry_step")) {
        retry_step_ = step->is_string() ? step->get<std::string>() : std::string();
    }

    const qidi::SaveVariables parsed =
        qidi::parse_save_variables(variables, system_info_.total_slots);
    for (const auto& key : parsed.ignored_id_keys) {
        spdlog::debug(
            "AmsBackendQidi save_variables {} holds a non-integer or negative value; ignored", key);
    }

    if (parsed.box_count) {
        resize_qidi_units(system_info_, *parsed.box_count);
        slot_rfid_.resize(static_cast<size_t>(system_info_.total_slots));
        // Keep the per-unit dryer vectors sized to the box count, preserving
        // existing state and seeding new boxes with capability defaults.
        if (dryer_info_.size() != system_info_.units.size()) {
            dryer_info_.resize(system_info_.units.size(), make_qidi_dryer());
            dry_end_epoch_.resize(system_info_.units.size(), 0);
            dry_off_at_.resize(system_info_.units.size());
        }
    }

    if (parsed.enable_box) {
        for (auto& unit : system_info_.units) {
            unit.connected = *parsed.enable_box;
        }
    }

    const int slot_count = system_info_.total_slots;

    // value_t<N> = "slot<M>" — tool N prints from global slot M.
    for (const auto& [t, idx] : parsed.tool_slots) {
        for (auto& unit : system_info_.units) {
            for (auto& slot : unit.slots) {
                if (slot.mapped_tool == t) {
                    slot.mapped_tool = -1;
                }
            }
        }
        if (auto* slot = system_info_.get_slot_global(idx)) {
            slot->mapped_tool = t;
        }
    }

    // Publish the forward map alongside the reverse mapped_tool the loop above
    // just wrote — same pass, same source, so the two cannot disagree. Runs
    // unconditionally because a box_count change earlier in this function
    // resizes the slot vector and the map has to follow it.
    rebuild_tool_map_locked();

    bool stated_slot[kQidiMaxBoxes * kQidiSlotsPerBox] = {};
    // Captured before the loop below rewrites them: a slot whose standing
    // status was EMPTY and whose state word now reports filament just
    // received a spool, which is the insert edge the notice below keys on.
    bool was_empty[kQidiMaxBoxes * kQidiSlotsPerBox] = {};
    for (int i = 0; i < slot_count; ++i) {
        if (const auto* standing = system_info_.get_slot_global(i)) {
            was_empty[i] = standing->status == SlotStatus::EMPTY;
        }
    }
    for (int i = 0; i < slot_count; ++i) {
        auto* slot = system_info_.get_slot_global(i);
        if (!slot) {
            continue;
        }
        const auto stated = parsed.slot_state[static_cast<size_t>(i)];
        if (!stated) {
            continue;
        }
        stated_slot[i] = true;
        const int state = *stated;
        switch (state) {
        case 0:
            slot->status = SlotStatus::EMPTY;
            break;
        case 1:
        case 3:
            slot->status = SlotStatus::AVAILABLE;
            break;
        case 2:
            slot->status = SlotStatus::LOADED;
            break;
        default:
            slot->status = (state < 0) ? SlotStatus::BLOCKED : SlotStatus::UNKNOWN;
            break;
        }
    }

    if (parsed.has_slot_or_action_key) {
        bool any_blocked = false;
        for (const auto& unit : system_info_.units) {
            any_blocked = any_blocked ||
                          std::any_of(unit.slots.begin(), unit.slots.end(), [](const SlotInfo& s) {
                              return s.status == SlotStatus::BLOCKED;
                          });
        }
        system_info_.action = any_blocked
                                  ? AmsAction::ERROR
                                  : (parsed.tool_change ? AmsAction::LOADING : AmsAction::IDLE);
    }

    if (parsed.last_load_slot) {
        if (*parsed.last_load_slot < 0) {
            for (auto& unit : system_info_.units) {
                for (auto& slot : unit.slots) {
                    if (slot.status == SlotStatus::LOADED) {
                        slot.status = SlotStatus::AVAILABLE;
                    }
                }
            }
            system_info_.current_slot = -1;
            system_info_.current_tool = -1;
            system_info_.filament_loaded = false;
        } else {
            const int idx = *parsed.last_load_slot;
            if (auto* slot = system_info_.get_slot_global(idx)) {
                slot->status = SlotStatus::LOADED;
                system_info_.current_slot = idx;
                system_info_.current_tool = slot->mapped_tool;
                system_info_.filament_loaded = true;
            }
        }
    }

    if (slot_rfid_.size() < static_cast<size_t>(slot_count)) {
        slot_rfid_.resize(static_cast<size_t>(slot_count));
    }
    for (int i = 0; i < slot_count; ++i) {
        auto* slot = system_info_.get_slot_global(i);
        if (!slot) {
            continue;
        }
        const auto& stated_ids = parsed.ids[static_cast<size_t>(i)];
        auto& ids = slot_rfid_[static_cast<size_t>(i)];
        if (stated_ids.filament_code) {
            ids.filament_code = *stated_ids.filament_code;
            ids.filament_id = 0;
        } else if (stated_ids.filament_id) {
            ids.filament_id = *stated_ids.filament_id;
            ids.filament_code.clear();
        }
        if (stated_ids.color_list) {
            ids.color_rgb = stated_ids.color_rgb;
            ids.color_id = 0;
        } else if (stated_ids.color_id) {
            ids.color_id = *stated_ids.color_id;
            ids.color_rgb.reset();
        }
        if (stated_ids.vendor_id) {
            ids.vendor_id = *stated_ids.vendor_id;
        }

        const auto& rfid = slot_rfid_[static_cast<size_t>(i)];
        const std::string fingerprint =
            qidi_slot_fingerprint(rfid.filament_token(), rfid.color_token());

        // A fingerprint change the Box did not hear from us is judged by the
        // insert rule: ids decoding to a different spool outrank edits made
        // for the previous one. Runs before the paint below so a cleared slot
        // shows the new tag's identity in this same pass. The verdict feeds
        // the insert notice below, so it is computed here and read there.
        helix::ams::InsertVerdict verdict = helix::ams::InsertVerdict::NoEvidence;
        // A product id nothing has described yet cannot be judged against
        // the last spool: the judgment waits for the controller to describe
        // it, and the replay that info triggers makes it. Our own writes are
        // numeric, so no echo of ours waits here.
        if (rfid.filament_code.empty() || product_types_.count(rfid.filament_code) != 0) {
            check_hardware_event_clear(*slot, i, fingerprint, &verdict);
        }

        // The saved ids name rows in the Box's own tables, which makes a row
        // that resolves the reading and an id that resolves against nothing no
        // reading at all. The observed values are the LOOKUP RESULTS rather
        // than what lands on slot->: SlotInfo persists across frames, so a
        // table reload that drops a row leaves the last frame's value sitting
        // there with nothing behind it, and reading it back would file that
        // orphan as something the Box still says.
        //
        // An id of 0 is the Box stating the field is unset, so the else-arms
        // blank it: without them the paint from the last frame before the zero
        // lands would linger forever, the > 0 gates below having nothing to
        // overwrite.
        helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
        std::optional<int> profile_nozzle_min;
        std::optional<int> profile_nozzle_max;
        // A string product id names no table row: the firmware resolves it
        // and publishes the result as the slot's controller info.
        // Info naming another product id describes the previous spool: the
        // new id landed before the controller restated the slot.
        const ControllerSlotInfo* controller =
            !rfid.filament_code.empty() && static_cast<size_t>(i) < controller_slots_.size()
                ? &controller_slots_[static_cast<size_t>(i)]
                : nullptr;
        if (controller && !controller->filament_id.empty() &&
            controller->filament_id != rfid.filament_code) {
            controller = nullptr;
        }
        if (!rfid.filament_code.empty()) {
            slot->material.clear();
            slot->nozzle_temp_min = 0;
            slot->nozzle_temp_max = 0;
            if (controller) {
                slot->nozzle_temp_min = controller->min_temp;
                slot->nozzle_temp_max = controller->max_temp;
                if (controller->min_temp > 0) {
                    profile_nozzle_min = controller->min_temp;
                }
                if (controller->max_temp > 0) {
                    profile_nozzle_max = controller->max_temp;
                }
                if (!controller->filament_type.empty()) {
                    slot->material = controller->filament_type;
                    cache.material = controller->filament_type;
                }
            }
        } else if (rfid.filament_id > 0) {
            auto p = fila_profiles_.find(rfid.filament_id);
            if (p != fila_profiles_.end()) {
                slot->nozzle_temp_min = p->second.nozzle_min;
                slot->nozzle_temp_max = p->second.nozzle_max;
                if (p->second.nozzle_min > 0) {
                    profile_nozzle_min = p->second.nozzle_min;
                }
                if (p->second.nozzle_max > 0) {
                    profile_nozzle_max = p->second.nozzle_max;
                }
                if (!p->second.type.empty()) {
                    slot->material = p->second.type;
                    cache.material = p->second.type;
                }
            }
        } else {
            slot->material.clear();
            slot->nozzle_temp_min = 0;
            slot->nozzle_temp_max = 0;
        }
        if (rfid.color_rgb) {
            slot->color_rgb = *rfid.color_rgb;
            if (helix::ams::is_declarable_color(*rfid.color_rgb)) {
                cache.color_rgb = *rfid.color_rgb;
            }
        } else if (rfid.color_id > 0) {
            auto c = color_palette_.find(rfid.color_id);
            if (c != color_palette_.end()) {
                slot->color_rgb = c->second;
                // The palette row reaches here as a decoded integer, so the
                // struct-side rule is the one that applies.
                if (helix::ams::is_declarable_color(c->second)) {
                    cache.color_rgb = c->second;
                }
            }
        } else {
            slot->color_rgb = 0;
        }
        if (!rfid.filament_code.empty()) {
            // The stock screen leaves vendor_slot<N> as it was when it saves a
            // product id, so only the controller's resolved vendor names it.
            slot->brand.clear();
            if (controller && !controller->vendor.empty()) {
                slot->brand = controller->vendor;
                cache.brand = controller->vendor;
            }
        } else if (rfid.vendor_id > 0) {
            auto v = vendor_names_.find(rfid.vendor_id);
            if (v != vendor_names_.end() && !v->second.empty()) {
                slot->brand = v->second;
                cache.brand = v->second;
            }
        } else {
            // vendor 0 is a real table row ("Generic"), but a slot the Box
            // reports as untagged shows no brand, matching the clear.
            slot->brand.clear();
        }
        helix::ams::ingest(lane_id(i), cache);
        // The temperatures are the filament profile's for the same id.
        helix::ams::keep_tag_reading(tag_readings_, i, cache, profile_nozzle_min,
                                     profile_nozzle_max);

        // An insert the ids did not vouch for: the table rows are the Box's memory of
        // the last spool, so a spool that goes in without moving them is one nothing was
        // read of, and the details standing on the lane may describe it or not. The ask
        // re-checks every guard on the main thread; this loop holds mutex_.
        if (was_empty[i] && stated_slot[i] && slot_status_reports_filament(slot->status) &&
            verdict == helix::ams::InsertVerdict::NoEvidence) {
            helix::ui::queue_update("AmsBackendQidi::parse_save_variables", [i] {
                helix::publish_ui_request(
                    {helix::UiRequestKind::OfferClearAfterUnverifiedInsert, i});
            });
        }
    }

    // Reconcile the LOADED stamp with the aggregate pair, after both writers.
    // The slot<N> loop runs first and derives status from the per-slot state
    // word alone, which carries no notion of "seated at the extruder"; only the
    // last_load_slot block below it writes current_slot / filament_loaded. A
    // payload that repeats slot<M> without repeating last_load_slot therefore
    // demotes the seated slot to AVAILABLE while the aggregate still names it,
    // which is the disagreement has_per_slot_loaded_authority() cannot tolerate
    // (#1199).
    //
    // A negative state word (BLOCKED) wins: a slot the Box has faulted must not
    // be painted healthy just because it is the seated one.
    if (system_info_.filament_loaded && system_info_.current_slot >= 0) {
        if (auto* seated = system_info_.get_slot_global(system_info_.current_slot)) {
            if (seated->status != SlotStatus::BLOCKED) {
                seated->status = SlotStatus::LOADED;
            }
        }
    }

    // Presence, once every writer of status has run: the slot<N> loop derives
    // it from the state word, last_load_slot can promote a slot to LOADED, and
    // the reconciliation above settles the two. A negative state word is
    // BLOCKED, which reports filament - a jam is filament stuck in the path,
    // and answering "no reading" there would retract a live presence record at
    // the moment a lane jams.
    //
    // A lane the frame said nothing about (no slot<N> key) files nothing, so a
    // frame that stays silent keeps whatever the last frame that did speak
    // established. UNKNOWN the frame DID state, and filing it with present
    // unset retracts the earlier reading the way ACE, AD5X IFS and Happy Hare
    // treat a machine that declines to state.
    for (int i = 0; i < slot_count; ++i) {
        const auto* s = system_info_.get_slot_global(i);
        if (!s || !stated_slot[i]) {
            continue;
        }
        helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
        sensed.present = slot_status_reports_filament(s->status);
        helix::ams::ingest(lane_id(i), sensed);
    }

    // Lay each slot's resolved lane over the machine paint, last, so a field
    // the user declared outranks this frame's tag reading: an edit stays on
    // screen between its SAVE_VARIABLE dispatch and the echo, and a stored
    // edit shows again after a restart. Only fields some source observed are
    // written, so a lane no one declared against keeps the tag's own paint,
    // and the status overlay runs through presence filed from the reconciled
    // stamp above, which is what has_per_slot_loaded_authority() promises.
    for (int i = 0; i < slot_count; ++i) {
        if (auto* slot = system_info_.get_slot_global(i)) {
            apply_resolved_lane(*slot, i);
        }
    }
}

void AmsBackendQidi::apply_filas_list(const std::string& content) {
    qidi::FilasList list = qidi::parse_filas_list(content);

    // A reload replaces all three tables at once.
    std::lock_guard<std::mutex> lock(mutex_);
    fila_profiles_ = std::move(list.profiles);
    color_palette_ = std::move(list.colors);
    vendor_names_ = std::move(list.vendors);
    spdlog::info("{} Loaded {} fila profile(s), {} color(s), {} vendor(s) from "
                 "officiall_filas_list.cfg",
                 backend_log_tag(), fila_profiles_.size(), color_palette_.size(),
                 vendor_names_.size());
}

// State queries

AmsSystemInfo AmsBackendQidi::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_;
}

SlotInfo* AmsBackendQidi::cached_slot_locked(int slot_index) {
    return system_info_.get_slot_global(slot_index);
}

void AmsBackendQidi::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto it = overrides_.find(slot_index);
    helix::ams::clear_lane_only_identity(slot, it == overrides_.end() ? nullptr : &it->second);
}

// Path visualisation

PathSegment AmsBackendQidi::get_filament_segment() const {
    return PathSegment::NONE;
}

PathSegment AmsBackendQidi::get_slot_filament_segment(int /*slot_index*/) const {
    return PathSegment::NONE;
}

PathSegment AmsBackendQidi::infer_error_segment() const {
    return PathSegment::NONE;
}

// Filament operations
//
// The write-path is always enabled. Every QIDI write op logs at info (a per-op
// entry log here, plus the raw G-code via execute_gcode) so field behavior is
// fully visible until the gcode protocol is validated on real hardware (#1030).

void AmsBackendQidi::detect_firmware_capabilities() {
    auto& mc = helix::MacroParamCache::instance();

    // Only trust the macro cache once it's actually populated for this printer —
    // PRINT_START is a universal QIDI macro, so its presence confirms discovery
    // has run. Without this guard a discovery-timing race would read an empty
    // cache and wrongly downgrade us off the verified M603 / CLEAR_NOZZLE paths.
    const bool cache_ready =
        mc.has_macro("print_start") || mc.has_macro("m603") || mc.has_macro("t4");
    if (cache_ready) {
        fw_has_m603_ = mc.has_macro("m603");
        fw_has_clear_nozzle_ = mc.has_macro("clear_nozzle");
    }

    // Fingerprint line so every debug bundle records which QIDI firmware variant
    // we're talking to. The macro surface is the version tell (T0-T3 absent on
    // Q2 1.1.1; the 01.01.02 refactor relocates macros). See #1041.
    spdlog::info("{} Firmware fingerprint: cache_ready={} macros{{T0={} T4={} M603={} "
                 "CLEAR_NOZZLE={} UNLOAD_FILAMENT={}}} -> use_m603={} append_clear_nozzle={}",
                 backend_log_tag(), cache_ready, mc.has_macro("t0"), mc.has_macro("t4"),
                 mc.has_macro("m603"), mc.has_macro("clear_nozzle"),
                 mc.has_macro("unload_filament"), fw_has_m603_, fw_has_clear_nozzle_);
}

std::string AmsBackendQidi::build_unload_gcode(int slot_index, int temp) const {
    if (fw_has_m603_) {
        std::string g = "M603 S" + std::to_string(temp);
        if (const std::string restore = helix::filament_macros::restore_after("M603");
            !restore.empty()) {
            g += "\n" + restore;
        }
        return g;
    }
    // Fallback for firmware without M603: drive the box_stepper primitive that
    // UNLOAD_T<n> wraps. Needs the hotend hot like the load path does.
    std::string g = "M109 S" + std::to_string(temp) + "\nEXTRUDER_UNLOAD";
    if (slot_index >= 0) {
        g += " SLOT=slot" + std::to_string(slot_index);
    }
    g += "\nM104 S0";
    return g;
}

AmsError AmsBackendQidi::send_nozzle_script(const std::string& script, bool home) {
    auto failed = [this](const MoonrakerError& err) {
        // After a timeout the script may still be loading on the hot nozzle.
        if (err.raised_by_klipper() && !print_holds_printer()) {
            spdlog::warn("{} Filament script failed; turning the nozzle off", backend_log_tag());
            execute_gcode("M104 S0");
        }
    };
    if (!home) {
        return execute_gcode(script, nullptr, std::move(failed), /*silent=*/true);
    }
    // A failed G28 comes before any heat of ours, so it leaves the nozzle alone.
    return ensure_homed_then(
        script, nullptr, std::move(failed), IMoonrakerAPI::kAmsOperationTimeoutMs,
        /*skip_homing=*/false, /*silent=*/true, /*caller_surfaces_errors=*/false,
        [this](const MoonrakerError& err) {
            spdlog::error("{} Homing before the load failed: {}", backend_log_tag(), err.message);
        });
}

AmsError AmsBackendQidi::do_load_filament(int slot_index) {
    spdlog::info("{} load_filament(slot={})", backend_log_tag(), slot_index);
    int load_temp = kQidiDefaultLoadTempC;
    int loaded_other = -1; // slot in the extruder that must be retracted first
    int unload_temp = kQidiDefaultLoadTempC;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
            return err;
        }
        const SlotInfo* target = system_info_.get_slot_global(slot_index);
        if (!target) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                slot_index_bound_locked() - 1);
        }
        load_temp = load_temp_for_slot(*target);
        // If a *different* slot is already in the extruder, retract it first —
        // EXTRUDER_LOAD on top of loaded filament would jam. Compose the two
        // verified stock primitives (unload + EXTRUDER_LOAD) rather than relying
        // on a tool-change macro.
        for (const auto& unit : system_info_.units) {
            for (const auto& s : unit.slots) {
                if (s.status == SlotStatus::LOADED && s.global_index != slot_index) {
                    loaded_other = s.global_index;
                    unload_temp = load_temp_for_slot(s);
                    break;
                }
            }
            if (loaded_other >= 0) {
                break;
            }
        }
    }

    // The multi_color_controller owns the whole load: it heats, swaps out a
    // seated slot, feeds and wipes, the way the stock screen drives it.
    if (box_uses_multi_color_) {
        return execute_gcode("MULTI_COLOR_LOAD SLOT=slot" + std::to_string(slot_index));
    }

    // The stock T<n> macros don't exist for the box's own slots on Q2 firmware
    // (only T4+ for additional boxes) and don't manage hotend temperature, so
    // drive EXTRUDER_LOAD directly. Klipper rejects it below min_extrude_temp,
    // hence the M109 pre-heat; CLEAR_NOZZLE wipes the post-load ooze (no clean
    // is built into EXTRUDER_LOAD); M104 S0 leaves the hotend cooling down.
    std::string seq;
    if (loaded_other >= 0) {
        seq += build_unload_gcode(loaded_other, unload_temp) + "\n";
    }
    seq += "M109 S" + std::to_string(load_temp) + "\n";
    seq += "EXTRUDER_LOAD SLOT=slot" + std::to_string(slot_index) + "\n";
    if (fw_has_clear_nozzle_) {
        // The stock CLEAR_NOZZLE macro makes absolute XY/Z wipe moves with no
        // homing guard of its own (it assumes a print context). A load triggered
        // from idle may be unhomed, which would error "Must home axis first"
        // mid-sequence.
        // EXTRUDER_LOAD itself doesn't move the toolhead, so only the wipe needs
        // this — route through ensure_homed_then() so Moonraker's
        // toolhead.homed_axes is checked and G28 runs first when needed.
        seq += "CLEAR_NOZZLE\n";
        seq += "M104 S0";
        return send_nozzle_script(seq, /*home=*/true);
    }
    seq += "M104 S0";
    return send_nozzle_script(seq, /*home=*/false);
}

AmsError AmsBackendQidi::do_unload_filament(int slot_index) {
    spdlog::info("{} unload_filament(slot={})", backend_log_tag(), slot_index);
    int unload_temp = kQidiDefaultLoadTempC;
    int target_slot = slot_index; // for the EXTRUDER_UNLOAD fallback
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (slot_index == -1) {
            // Active slot: find the LOADED one and use its profile temperature.
            const SlotInfo* loaded = nullptr;
            for (const auto& unit : system_info_.units) {
                for (const auto& s : unit.slots) {
                    if (s.status == SlotStatus::LOADED) {
                        loaded = &s;
                        break;
                    }
                }
                if (loaded) {
                    break;
                }
            }
            if (!loaded) {
                return AmsErrorHelper::not_supported("QIDI Box: no slot currently loaded");
            }
            unload_temp = load_temp_for_slot(*loaded);
            target_slot = loaded->global_index;
        } else if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
            return err;
        } else if (const SlotInfo* slot = system_info_.get_slot_global(slot_index)) {
            unload_temp = load_temp_for_slot(*slot);
        } else {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                slot_index_bound_locked() - 1);
        }
    }

    if (box_uses_multi_color_) {
        return execute_gcode("MULTI_COLOR_UNLOAD SLOT=slot" + std::to_string(target_slot));
    }

    // M603 is the stock "unload" the QIDI screen runs — it heats, retracts to
    // before the hub and (with the box active) calls E_UNLOAD. UNLOAD_T<n> /
    // UNLOAD_FILAMENT proved inert on Q2 firmware. M603 acts on whatever is in
    // the extruder, so the slot index only selects the unload temperature
    // (used by the EXTRUDER_UNLOAD fallback for firmware without M603).
    return send_nozzle_script(build_unload_gcode(target_slot, unload_temp), /*home=*/false);
}

AmsError AmsBackendQidi::do_select_slot(int /*slot_index*/) {
    // QIDI Box doesn't have a "select without loading" operation — load_filament
    // is the only path. Reasonable callers should use load_filament directly.
    return AmsErrorHelper::not_supported("QIDI Box: select_slot not supported (use load_filament)");
}

AmsError AmsBackendQidi::do_change_tool(int tool_number) {
    spdlog::info("{} change_tool(tool={})", backend_log_tag(), tool_number);
    if (tool_number < 0) {
        return AmsErrorHelper::not_supported("QIDI Box: tool number out of range");
    }
    // The bare T<n> macros don't exist for the box's own slots on Q2 firmware, so
    // resolve the tool→slot mapping (value_t<n>) and drive the same verified
    // load path (which retracts any currently-loaded slot first).
    int slot_index = tool_number;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bool found = false;
        for (const auto& unit : system_info_.units) {
            for (const auto& s : unit.slots) {
                if (s.mapped_tool == tool_number) {
                    slot_index = s.global_index;
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
        }
    }
    return do_load_filament(slot_index);
}

// Recovery

AmsError AmsBackendQidi::recover() {
    spdlog::warn("{} {} not yet implemented", backend_log_tag(), __func__);
    return AmsErrorHelper::not_supported("QIDI Box recover");
}

AmsError AmsBackendQidi::reset() {
    spdlog::warn("{} {} not yet implemented", backend_log_tag(), __func__);
    return AmsErrorHelper::not_supported("QIDI Box reset");
}

AmsError AmsBackendQidi::do_cancel() {
    spdlog::warn("{} {} not yet implemented", backend_log_tag(), __func__);
    return AmsErrorHelper::not_supported("QIDI Box cancel");
}

namespace {

/// QIDI's own retry: TRY_MOVE_AGAIN re-runs the step retry_step names, heating
/// first where it needs to, and resumes the print when nothing new fails. The
/// event blocks so the buttons show (a warning toast carries none).
void offer_try_again(helix::ErrorEvent& e, int slot) {
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.sticky = true;
    helix::RecoveryAction retry{lv_tr("Retry"), "TRY_MOVE_AGAIN", "qidi::try_move_again",
                                "primary"};
    retry.acts_on_lane = slot;
    retry.requires_paused = true;
    e.recovery_actions = {retry, {lv_tr("OK"), "", "qidi::dismiss", ""}};
}

/// The step retry_step records for TRY_MOVE_AGAIN, when it is one TRY_MOVE_AGAIN
/// retries: its code and the global slot (0-based) it re-runs.
struct RetryableStep {
    qidi::FaultCode code;
    int slot = -1;
};

/// retry_step's slot number is 1-based: `_00` is the firmware's "no slot".
std::optional<RetryableStep> retryable_step(const std::string& retry_step) {
    int slot_number = 0;
    const auto code = qidi::decode_retry_step(retry_step, &slot_number);
    if (!code || !qidi::try_again_retries(*code) || slot_number < 1) {
        return std::nullopt;
    }
    return RetryableStep{*code, slot_number - 1};
}

/// The dialog has nowhere to go but OK until retry_step catches up.
void offer_dismiss(helix::ErrorEvent& e) {
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.sticky = true;
    e.recovery_actions = {{lv_tr("OK"), "", "qidi::dismiss", ""}};
}

} // namespace

std::optional<helix::ErrorEvent>
AmsBackendQidi::classify_error(const std::string& raw_line,
                               const helix::ClassifyContext& ctx) const {
    const auto code = qidi::decode_fault_code(raw_line);
    if (!code || !qidi::try_again_retries(*code)) {
        return std::nullopt;
    }
    std::optional<RetryableStep> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // TRY_MOVE_AGAIN is in the Plus 4 and Q2 Box modules; the Max 4's
        // dialect has not been seen to carry it.
        if (box_uses_multi_color_) {
            return std::nullopt;
        }
        pending = retryable_step(retry_step_);
    }
    auto e = qidi::classify_fault_line(raw_line, ctx);
    if (!e) {
        return e;
    }
    // The console line goes out at once; retry_step reaches us with the next
    // status push. The Box owns the fault either way, and its blocked-slot
    // fault (current_error) then carries the same words with Retry, which the
    // recovery dialog takes in place.
    // Only into a paused print: retry_step and the slot state persist, so
    // anywhere else Retry would heat and move filament on stale state.
    if (ctx.is_paused && pending && pending->code == *code) {
        offer_try_again(*e, pending->slot);
        // The rule the standing copy follows too: Retry only under text that
        // names the slot it moves filament on.
        helix::keep_lane_actions_named(e->recovery_actions, qidi::named_slot(raw_line));
    } else {
        offer_dismiss(*e);
    }
    return e;
}

int AmsBackendQidi::lane_named_in(const std::string& text) const {
    return qidi::named_slot(text);
}

std::optional<helix::ErrorEvent> AmsBackendQidi::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.units.empty())
        return std::nullopt;
    int blocked = -1;
    for (const auto& unit : system_info_.units) {
        for (const auto& slot : unit.slots) {
            if (slot.status == SlotStatus::BLOCKED) {
                blocked = slot.global_index;
                break;
            }
        }
        if (blocked >= 0) {
            break;
        }
    }
    if (blocked < 0)
        return std::nullopt;
    // retry_step words the fault only while the slot it names reads blocked;
    // then the console raise and this standing fault carry the same wording,
    // and one presentation covers both. Retry re-runs retry_step's slot, so it
    // is offered only on the slot the dialog names.
    if (const auto pending = box_uses_multi_color_ ? std::nullopt : retryable_step(retry_step_);
        pending && pending->slot == blocked) {
        const std::string label =
            fmt::format("{}{}", blocked / 4 + 1, static_cast<char>('A' + blocked % 4));
        auto worded = qidi::classify_fault_line(
            fmt::format("Code:{}; Message:{}", qidi::format_fault_code(pending->code), label), {});
        if (worded) {
            // Retry only into a paused print; at boot or idle the persisted
            // fault shows with OK and the Filament panel's own operations.
            if (get_printer_state().is_paused()) {
                offer_try_again(*worded, blocked);
            } else {
                offer_dismiss(*worded);
            }
            return worded;
        }
    }
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::QIDI;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = lv_tr("Filament System Error");
    // Single translatable string with a {} placeholder — preserves word order in
    // locales where the position label doesn't sit at the head of the sentence.
    e.detail = fmt::format(fmt::runtime(lv_tr("{} is blocked — manual intervention required")),
                           helix::ui::lane_label(lane_noun(), blocked));
    e.sticky = true;
    // A CRITICAL event with empty recovery_actions renders via RecoveryModalPresenter
    // as a button-less ActionPromptModal — non-dismissible UI trap. Provide one
    // dismiss affordance. An empty gcode is the dismiss spelling: the modal
    // closes and sends nothing (#1172).
    // Recovery gcode is absent: QIDI BLOCKED slot clearance is unknown; ships blind
    // (no QIDI hardware). (prestonbrown/helixscreen#1041)
    e.recovery_actions = {{lv_tr("OK"), "", "qidi::dismiss", ""}};
    return e;
}

std::string AmsBackendQidi::eject_unavailable_reason(int slot_index) const {
    if (supports_lane_eject() || !get_slot_info(slot_index).is_present()) {
        return {};
    }
    // Translated here: the extractor reads literals, and lv_tr() on a runtime string would
    // leave this untranslatable.
    return lv_tr("Eject needs [force_move] enabled in printer config");
}

AmsError AmsBackendQidi::eject_lane(int slot_index) {
    spdlog::info("{} eject_lane(slot={})", backend_log_tag(), slot_index);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
            return err;
        }
    }
    // Controller dialect: the multi_color_controller state machine owns filament ops and
    // rejects the Q2 box_stepper FORCE_MOVE with "Invalid pin value". Eject via the
    // public MULTI_COLOR_BOX_UNLOAD command instead — no [force_move] required, and it
    // must win over the FORCE_MOVE path even if force_move happens to be enabled. #1083
    if (box_uses_multi_color_) {
        return execute_gcode("MULTI_COLOR_BOX_UNLOAD SLOT=slot" + std::to_string(slot_index));
    }
    if (!fw_force_move_enabled_) {
        return AmsErrorHelper::not_supported(
            "QIDI Box: eject needs [force_move] enable_force_move: True");
    }
    // Manual eject: FORCE_MOVE the lane's box_stepper to push filament out the box
    // side (#1041, QIDI Discord / xenon). Offered only for non-loaded lanes (the
    // context menu gates on !loaded), so no pre-unload is needed here — for a
    // loaded lane the caller runs the unload stack first to park at the hub.
    // Distance is a positive magnitude; negate it here to push back into the box.
    return execute_gcode("FORCE_MOVE STEPPER=\"box_stepper slot" + std::to_string(slot_index) +
                         "\" VELOCITY=" + std::to_string(eject_velocity_mm_s()) +
                         " DISTANCE=" + std::to_string(-eject_distance_mm()));
}

// Configuration

int AmsBackendQidi::resolve_fila_id(const std::map<int, FilaProfile>& profiles,
                                    const std::string& material, const std::string& name) {
    const std::string want_name = helix::text_io::to_lower(name);
    const std::string want_type = helix::text_io::to_lower(material);

    // 1. Exact case-insensitive name match (e.g. "ABS Rapido").
    if (!want_name.empty()) {
        for (const auto& [id, p] : profiles) {
            if (helix::text_io::to_lower(p.name) == want_name) {
                return id;
            }
        }
    }
    // 2. First profile whose type equals the requested material (e.g. "PLA").
    if (!want_type.empty()) {
        for (const auto& [id, p] : profiles) {
            if (helix::text_io::to_lower(p.type) == want_type) {
                return id;
            }
        }
    }
    return 0;
}

int AmsBackendQidi::resolve_color_id(const std::map<int, std::uint32_t>& palette,
                                     std::uint32_t rgb) {
    return helix::nearest_palette_key(palette, rgb, 0);
}

int AmsBackendQidi::resolve_vendor_id(const std::map<int, std::string>& vendors,
                                      const std::string& brand) {
    const std::string want = helix::text_io::to_lower(brand);
    if (!want.empty()) {
        for (const auto& [id, name] : vendors) {
            if (helix::text_io::to_lower(name) == want) {
                return id;
            }
        }
    }
    for (const auto& [id, name] : vendors) {
        if (helix::text_io::to_lower(name) == "generic") {
            return id;
        }
    }
    return 0;
}

AmsError AmsBackendQidi::apply_user_edit(int slot_index, const SlotInfo& info) {
    spdlog::info("{} apply_user_edit(slot={}, material='{}', brand='{}')", backend_log_tag(),
                 slot_index, info.material, info.brand);

    // The value to write per identity field: -1 means no write.
    int fila_write = -1;
    int color_write = -1;
    int vendor_write = -1;
    // The colour the Box will hold: the palette row nearest the pick.
    SlotInfo recorded = info;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
            return err;
        }
        // SlotInfo has no dedicated "QIDI product label" field; callers may put
        // a product name ("ABS Rapido") OR a bare material ("ABS") in .material.
        // Pass it as BOTH the material and the name hint so the resolver tries
        // an exact-name match first, then the type fallback.
        const size_t idx = static_cast<size_t>(slot_index);
        // The row the Box holds now. An edit whose material still names it
        // (its type, as the lane shows it, or its product name) keeps the row,
        // which may be one of several of that type with its own profile.
        const auto held = idx < slot_rfid_.size() && slot_rfid_[idx].filament_code.empty()
                              ? fila_profiles_.find(slot_rfid_[idx].filament_id)
                              : fila_profiles_.end();
        const bool keeps_row = held != fila_profiles_.end() && !info.material.empty() &&
                               (tio::equals_ignore_case(held->second.type, info.material) ||
                                tio::equals_ignore_case(held->second.name, info.material));
        const int fila_id =
            keeps_row ? held->first : resolve_fila_id(fila_profiles_, info.material, info.material);
        if (!info.material.empty() && fila_id == 0) {
            // The Box holds a material only as a row of its filament list, so a
            // material with no row cannot be saved.
            const std::string why =
                fila_profiles_.empty()
                    ? std::string(lv_tr("the QIDI Box filament list has not loaded"))
                    : fmt::format(
                          fmt::runtime(lv_tr("the QIDI Box has no {} in its filament list")),
                          info.material);
            return AmsError(AmsResult::WRONG_STATE,
                            fmt::format("no filament list row for '{}'", info.material), why, "",
                            slot_index);
        }
        const std::string old_fila =
            idx < slot_rfid_.size() ? slot_rfid_[idx].filament_token() : std::string("0");
        const std::string old_color =
            idx < slot_rfid_.size() ? slot_rfid_[idx].color_token() : std::string("0");

        // The write per field: a resolved row id, an explicit zero when the
        // user cleared a field the Box still holds an id for, or no write at
        // all. Skipping the zero would leave the Box restating the old id
        // forever, so the clear never reaches the variables the Box reads back.
        if (fila_id > 0) {
            fila_write = keeps_row ? -1 : fila_id;
            // The Box shows a row as its type: a product name ("PETG Basic")
            // picks the row, the type is what the Box then holds, and the
            // name the user picked becomes the spool's name in the record.
            if (const std::string& type = fila_profiles_.at(fila_id).type;
                !type.empty() && type != info.material) {
                recorded.material = type;
                if (recorded.spool_name.empty()) {
                    recorded.spool_name = info.material;
                }
            }
        } else if (old_fila != "0") {
            fila_write = 0;
        }
        const bool color_cleared = !helix::ams::is_declarable_color(info.color_rgb);
        if (!color_palette_.empty()) {
            const int color_id =
                color_cleared ? 0 : resolve_color_id(color_palette_, info.color_rgb);
            if (color_id > 0) {
                color_write = color_id;
                recorded.color_rgb = color_palette_.at(color_id);
            } else if (color_cleared && old_color != "0") {
                color_write = 0;
            }
        }
        // vendor_id 0 is the legitimate "Generic" id, so only the empty-map
        // case suppresses the write.
        if (!vendor_names_.empty()) {
            vendor_write = resolve_vendor_id(vendor_names_, info.brand);
        }
    }

    // One script, so the record is saved once Klipper has run all of it, and
    // a SAVE_VARIABLE it rejects saves nothing.
    std::string gcode;
    const auto save = [&gcode, slot_index](const char* variable, int value) {
        if (value >= 0) {
            gcode += fmt::format("{}SAVE_VARIABLE VARIABLE={}{} VALUE={}",
                                 gcode.empty() ? "" : "\n", variable, slot_index, value);
        }
    };
    save("filament_slot", fila_write);
    save("color_slot", color_write);
    save("vendor_slot", vendor_write);

    // The lane shows what the Box and the record will hold, never the exact
    // pick beside it.
    if (recorded.color_rgb != info.color_rgb || recorded.material != info.material) {
        helix::ams::file_pending(lane_id(slot_index),
                                 helix::ams::user_edit_observation(info, recorded));
    }
    if (gcode.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        persist_user_record_locked(slot_index, recorded);
        return AmsErrorHelper::success();
    }
    return execute_gcode(gcode, record_once_written(slot_index, recorded),
                         withdraw_edit_if_rejected(slot_index), /*silent=*/false);
}

AmsError AmsBackendQidi::can_set_tool_mapping(int tool_number, int slot_index) const {
    if (tool_number < 0) {
        return AmsErrorHelper::not_supported("QIDI Box: tool number out of range");
    }
    return validate_slot_index(slot_index);
}

AmsError AmsBackendQidi::set_tool_mapping_impl(int tool_number, int slot_index) {
    spdlog::info("{} set_tool_mapping(tool={}, slot={})", backend_log_tag(), tool_number,
                 slot_index);
    if (auto err = can_set_tool_mapping(tool_number, slot_index); !err.success()) {
        return err;
    }
    // box_extras.py stores `value_t<N> = "slot<M>"` — same shape we parse on
    // the read-path. Klipper shell-splits the parameters, which strips one
    // layer of quotes, and SAVE_VARIABLE then literal_evals what is left, so
    // the value has to arrive as a quoted Python string: '"slot<M>"'. A bare
    // "slot<M>" reaches literal_eval as `slot<M>` and is rejected.
    return execute_gcode("SAVE_VARIABLE VARIABLE=value_t" + std::to_string(tool_number) +
                         " VALUE='\"slot" + std::to_string(slot_index) + "\"'");
}

void AmsBackendQidi::clear_slot_override(int slot_index) {
    // The lane half of Clear Spool. The Box's own clear (filament, colour and
    // vendor ids back to 0, which names no row and reads as no identity) went
    // out with the cleared edit that precedes this, so nothing is written to
    // the Box here.
    if (defer_clear_to_firmware_write(slot_index)) {
        return;
    }
    AmsSubscriptionBackend::clear_slot_override(slot_index);
}

bool AmsBackendQidi::check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                                const std::string& observed_uid,
                                                helix::ams::InsertVerdict* verdict) {
    std::string old_uid;
    const auto event = rfid_tracker_.observe(slot_index, observed_uid, &old_uid);

    switch (event) {
    case helix::ams::FingerprintEvent::NoSignal:
        // Nothing stated this frame; the baseline stands so a later real read
        // is compared against what the Box last said.
        return false;
    case helix::ams::FingerprintEvent::Baseline:
        spdlog::debug("{} Slot {} baseline tag fingerprint: {}", backend_log_tag(), slot_index,
                      observed_uid);
        return false;
    case helix::ams::FingerprintEvent::Unchanged:
        return false;
    case helix::ams::FingerprintEvent::Changed:
        break;
    }

    // An edit of ours still in flight on the lane: the Box is handing back the
    // ids our own SAVE_VARIABLEs wrote, one field at a time, and the spool
    // never moved. The edit stays in flight until the Box restates it, since
    // the record a read brings back carries none of the Box's fields. The baseline has already
    // advanced, so the next genuine swap is judged against the ids we wrote.
    if (helix::ams::lane_sources(lane_id(slot_index)).pending.has_value()) {
        if (verdict) {
            *verdict = helix::ams::InsertVerdict::SameSpool;
        }
        spdlog::debug("{} Slot {} tag fingerprint {} -> {} with an edit in flight, so the "
                      "override stays",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    // The ids a change carried are a reading of the spool now in the slot,
    // and what both composites decode to decides the change: rows spelling
    // the same material and colour are one spool whatever their number, and
    // rows nothing decodes from state nothing. An empty old composite is no
    // reading of the previous spool, so nothing can be compared against it.
    const std::optional<helix::ams::SpoolEvidence> before =
        old_uid.empty()
            ? std::nullopt
            : std::optional<helix::ams::SpoolEvidence>(fingerprint_evidence_locked(old_uid));
    const helix::ams::SpoolEvidence now = fingerprint_evidence_locked(observed_uid);

    const helix::ams::InsertVerdict insert_verdict = helix::ams::classify_insert(before, now);
    if (verdict) {
        *verdict = insert_verdict;
    }

    if (overrides_.find(slot_index) == overrides_.end()) {
        spdlog::debug("{} Slot {} tag fingerprint changed {} -> {} (no override to clear)",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    if (insert_verdict != helix::ams::InsertVerdict::DifferentSpool) {
        spdlog::debug("{} Slot {} tag fingerprint changed {} -> {} but the ids decode to the "
                      "same spool; the override stays",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    spdlog::info("{} Slot {} tag fingerprint changed {} -> {}, clearing override "
                 "(physical spool swap detected)",
                 backend_log_tag(), slot_index, old_uid, observed_uid);

    // Delegate erase + field reset + clear_async to the shared helper so
    // hardware-event clears and user-initiated clears share one field-reset
    // policy. Caller already holds mutex_.
    clear_override_locked(slot_index, &slot);
    return true;
}

helix::ams::SpoolEvidence
AmsBackendQidi::fingerprint_evidence_locked(const std::string& fingerprint) const {
    helix::ams::SpoolEvidence evidence;
    const auto sep = fingerprint.find('|');
    if (sep == std::string::npos) {
        return evidence;
    }
    // Each component is a table row id, or what the Box saved in its place:
    // a string product id for the filament, a "#RRGGBB" list colour.
    const std::string fila_token = fingerprint.substr(0, sep);
    const std::string color_token = fingerprint.substr(sep + 1);
    const bool fila_is_row = qidi::is_all_digits(fila_token);
    const bool fila_is_code = !fila_is_row && qidi::read_filament_code(nlohmann::json(fila_token));
    const bool color_is_row = qidi::is_all_digits(color_token);
    std::optional<std::uint32_t> listed_color;
    if (!color_is_row && color_token.size() == 7 && color_token.front() == '#') {
        listed_color = helix::parse_hex_color(color_token);
    }
    if ((!fila_is_row && !fila_is_code) || (!color_is_row && !listed_color)) {
        // A component in no form the Box saves states nothing decodable.
        return evidence;
    }
    const int fila_id = fila_is_row ? tio::parse_leading<int>(fila_token).value_or(0) : 0;
    const int color_id = color_is_row ? tio::parse_leading<int>(color_token).value_or(0) : 0;
    // The composite is the Box's own read, so the spool carries no UID-capable
    // tag rather than one not read yet, and the material/colour fields decide.
    evidence.tag_read_complete = true;
    const auto fila_row = fila_profiles_.find(fila_id);
    const auto color_row = color_palette_.find(color_id);
    const auto product = fila_is_code ? product_types_.find(fila_token) : product_types_.end();
    const bool product_decoded = product != product_types_.end() && !product->second.empty();
    const bool fila_decoded =
        product_decoded || (fila_row != fila_profiles_.end() && !fila_row->second.type.empty());
    const bool color_decoded = listed_color
                                   ? helix::ams::is_declarable_color(*listed_color)
                                   : color_row != color_palette_.end() &&
                                         helix::ams::is_declarable_color(color_row->second);
    // The tables come from an async officiall_filas_list.cfg fetch that can
    // land late or fail, and a product id decodes only once the controller has
    // described it. An id nothing here decodes is still a stable identity the
    // Box chose, so fall back to the raw tokens: a differing composite stays a
    // swap instead of decoding to empty on both sides and reading as no
    // evidence, which would keep the override forever.
    if ((fila_is_code && !product_decoded) || (fila_id > 0 && !fila_decoded) ||
        ((color_id > 0 || listed_color) && !color_decoded)) {
        evidence.tag_uid = fmt::format("fila#{}|color#{}", fila_token, color_token);
        return evidence;
    }
    if (product_decoded) {
        evidence.material = product->second;
    } else if (fila_decoded) {
        evidence.material = fila_row->second.type;
    }
    if (color_decoded) {
        evidence.color_rgb = listed_color ? *listed_color : color_row->second;
    }
    return evidence;
}

// Dryer / box-heater control (issue #1019)

DryerInfo AmsBackendQidi::get_dryer_info(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (unit < 0 || unit >= static_cast<int>(dryer_info_.size())) {
        return DryerInfo{.supported = false};
    }
    DryerInfo out = dryer_info_[static_cast<size_t>(unit)];
    const std::time_t end = dry_end_epoch_[static_cast<size_t>(unit)];
    if (drying_timer_supported_) {
        if (end > 0) {
            const DryerCountdown left = dryer_countdown(end, now_fn_());
            out.remaining_min = left.remaining_min;
            out.active = left.running;
        }
        return out;
    }
    // The heater's own target says whether it is on, so a heated box can always
    // be stopped; the end time only feeds the countdown.
    out.active = out.target_temp_c > 0.0f;
    out.remaining_min = out.active && end > 0 ? dryer_countdown(end, now_fn_()).remaining_min : 0;
    out.supports_live_temp = out.supports_live_duration = box_dry_macro_loaded();
    return out;
}

AmsError AmsBackendQidi::start_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    (void)fan_pct;
    const int box = unit + 1; // status objects are 1-indexed (heater_box1)
    spdlog::info("{} start_drying(temp={}C, dur={}min, box={})", backend_log_tag(), temp_c,
                 duration_min, box);

    DryerLimits limits;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (unit < 0 || unit >= static_cast<int>(dryer_info_.size())) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        limits = DryerLimits::of(dryer_info_[static_cast<size_t>(unit)]);
    }
    const auto verdict = classify_dryer_request(limits, temp_c, duration_min);
    if (!verdict.accepted()) {
        return dryer_refusal_error(verdict, limits);
    }

    const int temp_i = static_cast<int>(temp_c);
    // END_TIME is whole hours: round up, so a cycle is never shorter than asked for.
    const int hours = (duration_min + 59) / 60;
    const std::time_t end = now_fn_() + static_cast<std::time_t>(duration_min) * 60;
    const size_t u = static_cast<size_t>(unit);
    bool timer;
    DryerInfo info_before;
    std::time_t end_before;
    std::optional<std::chrono::steady_clock::time_point> off_at_before;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (unit < 0 || unit >= static_cast<int>(dryer_info_.size())) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        timer = drying_timer_supported_;
        // Nothing but HELIX_BOX_DRY ends a bare heater target, so without it no heat.
        if (!timer && !box_dry_macro_loaded()) {
            return AmsError(AmsResult::HELPER_MACROS_REQUIRED, "HELIX_BOX_DRY is not loaded",
                            lv_tr("Drying needs the current HelixScreen helper macros. Install "
                                  "or update them first."));
        }
        info_before = dryer_info_[u];
        end_before = dry_end_epoch_[u];
        off_at_before = dry_off_at_[u];
        ++dry_starts_[unit];
        dryer_info_[u].target_temp_c = temp_c;
        dryer_info_[u].duration_min = timer ? hours * 60 : duration_min;
        if (!timer) {
            set_dry_end_locked(u, end);
        }
    }
    if (timer) {
        return execute_gcode("ENABLE_BOX_DRY BOX=" + std::to_string(box) + " TEMP=" +
                             std::to_string(temp_i) + " END_TIME=" + std::to_string(hours));
    }
    // No status frame corrects a target Klipper refused, so the refusal puts back what
    // was true before: nothing for a new cycle, the running one for a retarget. After a
    // timeout the macro may still run.
    auto refused = [this, u, end, info_before, end_before,
                    off_at_before](const MoonrakerError& err) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (err.type == MoonrakerErrorType::TIMEOUT || u >= dryer_info_.size() ||
            dry_end_epoch_[u] != end) {
            return;
        }
        dryer_info_[u].target_temp_c = info_before.target_temp_c;
        dryer_info_[u].duration_min = info_before.duration_min;
        dryer_info_[u].active = info_before.active;
        dry_end_epoch_[u] = end_before;
        dry_off_at_[u] = off_at_before;
    };
    return execute_gcode(
        "HELIX_BOX_DRY BOX=" + std::to_string(box) + " TEMP=" + std::to_string(temp_i) +
            " MINUTES=" + std::to_string(duration_min) + " END=" + std::to_string(end),
        nullptr, std::move(refused), /*silent=*/true);
}

AmsError AmsBackendQidi::update_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    float temp = temp_c;
    int duration = duration_min;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (unit < 0 || unit >= static_cast<int>(dryer_info_.size()) || drying_timer_supported_ ||
            dryer_info_[static_cast<size_t>(unit)].target_temp_c <= 0.0f) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        const size_t u = static_cast<size_t>(unit);
        if (temp < 0) {
            temp = dryer_info_[u].target_temp_c;
        }
        if (duration < 0) {
            // What is left, rounded up. An untimed heat has nothing left to keep,
            // and the request is refused for its duration.
            const std::time_t left = dry_end_epoch_[u] - now_fn_();
            duration = dry_end_epoch_[u] > 0 ? std::max(1, static_cast<int>((left + 59) / 60)) : 0;
        }
    }
    return start_drying(temp, duration, fan_pct, unit);
}

AmsError AmsBackendQidi::stop_drying(int unit) {
    const int box = unit + 1;
    spdlog::info("{} stop_drying(box={})", backend_log_tag(), box);
    bool timer;
    unsigned cycle;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (unit < 0 || unit >= static_cast<int>(dryer_info_.size())) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        timer = drying_timer_supported_;
        cycle = dry_starts_[unit];
    }
    // The box reads as heating, and end_overrun_heat() keeps watching it, until Klipper
    // has run the stop: a refused or unanswered one leaves the heat on. A restart sends
    // its start before this answer, and the new cycle's state is not this stop's to clear.
    auto stopped = [this, unit, cycle] {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const size_t u = static_cast<size_t>(unit);
            if (u >= dryer_info_.size() || dry_starts_[unit] != cycle) {
                return;
            }
            set_dry_end_locked(u, 0);
            dryer_info_[u].target_temp_c = 0.0f;
            dryer_info_[u].remaining_min = 0;
            dryer_info_[u].duration_min = 0;
        }
        emit_event(EVENT_STATE_CHANGED);
    };
    if (timer) {
        return execute_gcode("DISABLE_BOX_DRY BOX=" + std::to_string(box), std::move(stopped),
                             nullptr, /*silent=*/true);
    }
    // The plain command comes first: it turns the heat off whatever is installed.
    std::string script = box_heater_off(box);
    if (box_dry_macro_loaded()) {
        script += "\nHELIX_BOX_DRY_STOP BOX=" + std::to_string(box);
    }
    return execute_gcode(script, std::move(stopped), nullptr, /*silent=*/true);
}

// Device actions: lane eject distance and speed

std::vector<helix::printer::DeviceSection> AmsBackendQidi::get_device_sections() const {
    return {helix::printer::device_section("filament_control", 0,
                                           TR_NOOP("How far and how fast a lane ejects"))};
}

std::vector<helix::printer::DeviceAction> AmsBackendQidi::get_device_actions() const {
    using helix::printer::DeviceAction;
    return {
        DeviceAction::slider("eject_distance", "Eject Distance", "filament_control",
                             static_cast<float>(eject_distance_mm()), kMinEjectDistanceMm,
                             kMaxEjectDistanceMm, "mm", "filament",
                             "How far filament is pushed back into the box on eject"),
        DeviceAction::slider("eject_velocity", "Eject Speed", "filament_control",
                             static_cast<float>(eject_velocity_mm_s()), kMinEjectVelocityMmS,
                             kMaxEjectVelocityMmS, "mm/s", "speed",
                             "How fast filament is pushed back on eject"),
    };
}

AmsError AmsBackendQidi::do_execute_device_action(const std::string& action_id,
                                                  const std::any& value) {
    const bool distance = action_id == "eject_distance";
    if (!distance && action_id != "eject_velocity") {
        return AmsErrorHelper::not_supported("Unknown action: " + action_id);
    }
    const auto [number, err] = helix::printer::device_action_value<float>(
        value, distance ? "eject distance" : "eject speed");
    if (!err) {
        return err;
    }
    auto& settings = helix::SettingsManager::instance();
    const int rounded = static_cast<int>(std::lround(number));
    if (distance) {
        settings.set_ams_eject_distance(rounded);
    } else {
        settings.set_ams_eject_velocity(rounded);
    }
    return AmsErrorHelper::success();
}

} // namespace helix

#endif // HELIX_HAS_QIDI
