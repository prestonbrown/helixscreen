// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_QIDI

#include "ams_backend_qidi.h"

#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_error.h"
#include "app_globals.h"
#include "color_utils.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "dryer_request.h"
#include "filament_macro_profiles.h"
#include "filament_op_dispatch.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "macro_param_cache.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "qidi_fault_codes.h"
#include "settings_manager.h"
#include "slot_registry.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <utility>

// No QIDI Box has run these commands from here yet (#1030). They follow QIDI's published
// firmware, and execute_gcode() logs each one.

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

/// Klipper refuses to extrude below min_extrude_temp. For a slot of unknown filament.
constexpr int kQidiDefaultLoadTempC = 250;

/// Far above the size of a stock officiall_filas_list.cfg. A larger file is not read at all.
constexpr size_t kQidiFilasListCapBytes = 32 * 1024;

// The eject is a FORCE_MOVE, measured on a Q2: 878 mm clears the box (#1041).
constexpr int kDefaultEjectDistanceMm = 878;
constexpr int kMinEjectDistanceMm = 100;
constexpr int kMaxEjectDistanceMm = 2000;
constexpr int kDefaultEjectVelocityMmS = 100;
constexpr int kMinEjectVelocityMmS = 10;
constexpr int kMaxEjectVelocityMmS = 300;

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
    // A box that has not reported yet must not read as switched off.
    unit.connected = true;
    unit.topology = PathTopology::HUB;
    unit.hub_tool_label = 0; // every box feeds the one extruder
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
    return d;
}

void resize_qidi_units(AmsSystemInfo& info, int box_count) {
    const auto count = static_cast<size_t>(std::clamp(box_count, 0, kQidiMaxBoxes));
    while (info.units.size() > count) {
        info.units.pop_back();
    }
    while (info.units.size() < count) {
        info.units.push_back(make_qidi_unit(static_cast<int>(info.units.size())));
    }
    info.total_slots = static_cast<int>(count) * kQidiSlotsPerBox;
}

template <typename Pred> const SlotInfo* find_slot(const AmsSystemInfo& info, Pred matches) {
    for (const auto& unit : info.units) {
        for (const auto& slot : unit.slots) {
            if (matches(slot)) {
                return &slot;
            }
        }
    }
    return nullptr;
}

bool is_blocked(const SlotInfo& slot) {
    return slot.status == SlotStatus::BLOCKED;
}

/// The material's upper bound, as the stock screen heats.
int load_temp_for_slot(const SlotInfo& slot) {
    if (slot.nozzle_temp_max > 0) {
        return slot.nozzle_temp_max;
    }
    return slot.nozzle_temp_min > 0 ? slot.nozzle_temp_min : kQidiDefaultLoadTempC;
}

/// A stored eject setting, or the default where none is stored (0): Klipper rejects a
/// FORCE_MOVE of 0.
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

SlotStatus slot_status_of(int state_word) {
    switch (state_word) {
    case 0:
        return SlotStatus::EMPTY;
    case 1: // parked in the box
    case 3: // moving
        return SlotStatus::AVAILABLE;
    case 2:
        return SlotStatus::LOADED;
    default:
        return state_word < 0 ? SlotStatus::BLOCKED : SlotStatus::UNKNOWN;
    }
}
} // namespace

nlohmann::json AmsBackendQidi::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() == AmsType::QIDI_BOX) {
        objects = helix::json_util::null_object({"box_extras", "save_variables"});
        // The rest of the controller's status is load-state chatter.
        objects["multi_color_controller"] = helix::json_util::string_array({"box"});
        objects[kBoxDryMacroObject] = nullptr;
    }
    return objects;
}

AmsBackendQidi::AmsBackendQidi(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::QIDI_BOX;
    system_info_.type_name = "QIDI Box"; // i18n: do not translate - product name
    system_info_.total_slots = kNumSlots;
    system_info_.supports_bypass = false;
    system_info_.supports_purge = false;
    system_info_.tip_method = TipMethod::CUT;

    system_info_.units.push_back(make_qidi_unit(0));
    rebuild_tool_map_locked(); // nothing else can see this instance yet
    slot_ids_.resize(kNumSlots);
    dryers_.push_back({make_qidi_dryer(), 0, std::nullopt});
}

// Start

void AmsBackendQidi::on_lane_records_read_locked() {
    // A saved fingerprint with a vendor row in it would never match and read as another spool.
    for (auto& entry : overrides_) {
        entry.second.fingerprint = normalize_legacy_fingerprint(entry.second.fingerprint);
    }
    bind_fingerprints_locked(rfid_tracker_);
}

void AmsBackendQidi::on_started() {
    {
        // The tag readings described the last session's spools.
        std::lock_guard<std::mutex> lock(mutex_);
        tag_readings_.clear();
    }
    open_lane_record_store("qidi");

    if (!client_) {
        return;
    }
    detect_firmware_capabilities();

    // A subscription reports only changes. An object the printer does not have is left out of
    // the answer, so all four boxes are asked for.
    std::vector<std::string> names{"save_variables", "box_extras", kBoxDryMacroObject};
    for (int box = 1; box <= kQidiMaxBoxes; ++box) {
        names.push_back(fmt::format("heater_generic heater_box{}", box));
        names.push_back(fmt::format("aht20_f heater_box{}", box));
        names.push_back(fmt::format("temperature_sensor heater_temp_a_box{}", box));
        names.push_back(fmt::format("temperature_sensor heater_temp_b_box{}", box));
    }
    auto objects = helix::json_util::null_object(names);
    objects["multi_color_controller"] = helix::json_util::string_array({"box"});

    auto token = lifetime_.token();
    client_->send_jsonrpc("printer.objects.query",
                          helix::json_util::objects_params(std::move(objects)),
                          [this, token](nlohmann::json response) {
                              token.defer("AmsBackendQidi::on_started_apply",
                                          [this, response = std::move(response)]() {
                                              apply_query_response(response);
                                          });
                          });

    client_->send_jsonrpc(
        "printer.objects.query", helix::json_util::configfile_params({"settings"}),
        [this, token](nlohmann::json response) {
            token.defer("AmsBackendQidi::apply_config_settings", [this, response =
                                                                            std::move(response)]() {
                const auto* settings =
                    json_util::find_path(response, "result", "status", "configfile", "settings");
                if (!settings || !settings->is_object()) {
                    spdlog::warn("{} configfile settings unavailable", backend_log_tag());
                    return;
                }
                apply_config_settings(*settings);
                emit_event(EVENT_STATE_CHANGED);
            });
        },
        [this](const MoonrakerError& err) {
            spdlog::warn("{} configfile query failed: {}", backend_log_tag(), err.message);
        });

    if (api_) {
        // The partial form is the only one ESP32 has.
        api_->transfers().download_file_partial(
            "config", "officiall_filas_list.cfg", kQidiFilasListCapBytes,
            [this, token](const std::string& body) {
                token.defer("AmsBackendQidi::filas_list_apply",
                            [this, body]() { apply_filas_list(body); });
            },
            [this](const MoonrakerError& err) {
                spdlog::debug("{} officiall_filas_list.cfg fetch failed: {}", backend_log_tag(),
                              err.message);
            });
    }
}

void AmsBackendQidi::detect_firmware_capabilities() {
    auto& mc = helix::MacroParamCache::instance();

    // Every QIDI printer has one of these, so without any the cache is not filled yet.
    const bool cache_ready =
        mc.has_macro("print_start") || mc.has_macro("m603") || mc.has_macro("t4");
    if (cache_ready) {
        fw_has_m603_ = mc.has_macro("m603");
        fw_has_clear_nozzle_ = mc.has_macro("clear_nozzle");
    }

    // The macros tell the firmware versions apart in a debug bundle (#1041).
    spdlog::info("{} Firmware fingerprint: cache_ready={} macros{{T0={} T4={} M603={} "
                 "CLEAR_NOZZLE={} UNLOAD_FILAMENT={}}} -> use_m603={} append_clear_nozzle={}",
                 backend_log_tag(), cache_ready, mc.has_macro("t0"), mc.has_macro("t4"),
                 mc.has_macro("m603"), mc.has_macro("clear_nozzle"),
                 mc.has_macro("unload_filament"), fw_has_m603_, fw_has_clear_nozzle_);
}

void AmsBackendQidi::apply_config_settings(const nlohmann::json& settings) {
    const qidi::ConfigSettings config = qidi::parse_config_settings(settings);
    std::lock_guard<std::mutex> lock(mutex_);
    if (config.dryer_max_temp) {
        for (auto& box : dryers_) {
            box.info.max_temp_c = *config.dryer_max_temp;
        }
        spdlog::info("{} Box dryer max temp from config: {}°C", backend_log_tag(),
                     *config.dryer_max_temp);
    }
    fw_force_move_enabled_ = config.force_move;
    box_uses_multi_color_ = config.has_multi_color;
    spdlog::info("{} multi_color_controller {}, force_move {}", backend_log_tag(),
                 config.has_multi_color ? "present" : "absent",
                 config.force_move ? "enabled" : "disabled");
}

void AmsBackendQidi::apply_filas_list(const std::string& content) {
    qidi::FilasList list = qidi::parse_filas_list(content);

    nlohmann::json restated;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fila_profiles_ = std::move(list.profiles);
        color_palette_ = std::move(list.colors);
        vendor_names_ = std::move(list.vendors);
        spdlog::info("{} Loaded {} fila profile(s), {} color(s), {} vendor(s) from "
                     "officiall_filas_list.cfg",
                     backend_log_tag(), fila_profiles_.size(), color_palette_.size(),
                     vendor_names_.size());
        restated = identity_vars_;
    }
    // The download can land after the status whose ids it explains, which no frame restates.
    if (!restated.empty()) {
        parse_save_variables(restated);
        emit_event(EVENT_STATE_CHANGED);
    }
}

// Status

void AmsBackendQidi::apply_query_response(const nlohmann::json& response) {
    if (const auto* status = json_util::find_path(response, "result", "status");
        status && status->is_object()) {
        handle_status(*status);
    }
}

void AmsBackendQidi::handle_status(const nlohmann::json& notification) {
    // Ahead of save_variables, whose product ids resolve against it.
    nlohmann::json restated;
    if (const auto* controller = json_util::find_object(notification, "multi_color_controller")) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (apply_controller_status_locked(*controller)) {
            restated = identity_vars_;
        }
    }

    const auto* saved = json_util::find_object(notification, "save_variables");
    if (const auto* variables = saved ? json_util::find_object(*saved, "variables") : nullptr) {
        parse_save_variables(*variables);
    } else if (!restated.empty()) {
        parse_save_variables(restated);
    }

    apply_heater_status(notification);
    if (const auto* extras = json_util::find_object(notification, "box_extras")) {
        apply_box_extras(*extras);
    }
    if (const auto* macro = json_util::find_object(notification, kBoxDryMacroObject)) {
        apply_box_dry_macro(*macro);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int box = 0; box < static_cast<int>(dryers_.size()); ++box) {
            watch_dryer_locked(box, *dryer_locked(box));
        }
    }
    end_overrun_heat();
}

bool AmsBackendQidi::apply_controller_status_locked(const nlohmann::json& controller) {
    bool changed = false;
    const auto take = [&changed](auto& held, const auto& stated) {
        if (stated && held != *stated) {
            held = *stated;
            changed = true;
        }
    };
    for (const auto& [slot, delta] : qidi::parse_controller_status(controller)) {
        const size_t global = static_cast<size_t>(slot);
        if (controller_slots_.size() <= global) {
            controller_slots_.resize(static_cast<size_t>(kQidiMaxBoxes * kQidiSlotsPerBox));
        }
        ControllerSlotInfo& info = controller_slots_[global];
        take(info.filament_id, delta.filament_id);
        take(info.filament_type, delta.filament_type);
        take(info.vendor, delta.vendor);
        take(info.min_temp, delta.min_temp);
        take(info.max_temp, delta.max_temp);
        // One field alone could pair the new spool's id with the last spool's material.
        if (delta.filament_id && delta.filament_type && !info.filament_id.empty() &&
            !info.filament_type.empty()) {
            product_types_[info.filament_id] = info.filament_type;
        }
    }
    return changed;
}

const AmsBackendQidi::ControllerSlotInfo*
AmsBackendQidi::controller_info_locked(int slot_index) const {
    const auto i = static_cast<size_t>(slot_index);
    const std::string& code = slot_ids_[i].filament_code;
    if (code.empty() || i >= controller_slots_.size()) {
        return nullptr;
    }
    // A new id lands before the controller restates the slot: another id describes the last
    // spool.
    const ControllerSlotInfo& info = controller_slots_[i];
    return info.filament_id.empty() || info.filament_id == code ? &info : nullptr;
}

void AmsBackendQidi::apply_heater_status(const nlohmann::json& notification) {
    const auto readings = qidi::parse_heater_status(notification);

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
        DryerInfo& dryer = dryers_[i].info;
        if (reading.temp) {
            env->temperature_c = *reading.temp;
            dryer.current_temp_c = *reading.temp;
        }
        if (reading.humidity) {
            env->humidity_pct = *reading.humidity;
            env->has_humidity = true;
        }
        if (reading.target) {
            dryer.target_temp_c = *reading.target;
        }
    }
}

void AmsBackendQidi::rebuild_tool_map_locked() {
    // SlotRegistry owns the rule that a tool maps to one slot, in both directions.
    const int slot_count = std::max(0, system_info_.total_slots);
    std::vector<std::string> names;
    for (int i = 0; i < slot_count; ++i) {
        names.push_back("slot" + std::to_string(i));
    }
    helix::printer::SlotRegistry ledger;
    ledger.initialize("QIDI Box", names);
    for (int i = 0; i < slot_count; ++i) {
        const auto* slot = system_info_.get_slot_global(i);
        if (slot && slot->mapped_tool >= 0) {
            ledger.set_tool_mapping(i, slot->mapped_tool);
        }
    }
    for (int i = 0; i < slot_count; ++i) {
        if (auto* slot = system_info_.get_slot_global(i)) {
            slot->mapped_tool = ledger.tool_for_slot(i);
        }
    }
    system_info_.tool_to_slot_map = ledger.tool_map();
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
        spdlog::debug("{} save_variables {} holds no row number; ignored", backend_log_tag(), key);
    }

    if (parsed.box_count) {
        resize_qidi_units(system_info_, *parsed.box_count);
        slot_ids_.resize(static_cast<size_t>(system_info_.total_slots));
        dryers_.resize(system_info_.units.size(), {make_qidi_dryer(), 0, std::nullopt});
    }
    if (parsed.enable_box) {
        for (auto& unit : system_info_.units) {
            unit.connected = *parsed.enable_box;
        }
    }
    for (const auto& [tool, slot_index] : parsed.tool_slots) {
        for (auto& unit : system_info_.units) {
            for (auto& slot : unit.slots) {
                if (slot.mapped_tool == tool) {
                    slot.mapped_tool = -1;
                }
            }
        }
        if (auto* slot = system_info_.get_slot_global(slot_index)) {
            slot->mapped_tool = tool;
        }
    }
    rebuild_tool_map_locked();
    apply_slot_states_locked(parsed);

    for (int i = 0; i < system_info_.total_slots; ++i) {
        auto* slot = system_info_.get_slot_global(i);
        if (!slot) {
            continue;
        }
        apply_slot_identity_locked(i, *slot, parsed);
        // A frame silent about a slot leaves its last reading. A state it does not know
        // retracts it.
        if (parsed.slot_state[static_cast<size_t>(i)]) {
            helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
            sensed.present = slot_status_reports_filament(slot->status);
            helix::ams::ingest(lane_id(i), sensed);
        }
        overlay_lane_locked(i, *slot);
    }
}

void AmsBackendQidi::apply_slot_states_locked(const qidi::SaveVariables& parsed) {
    for (int i = 0; i < system_info_.total_slots; ++i) {
        if (const auto word = parsed.slot_state[static_cast<size_t>(i)]) {
            if (auto* slot = system_info_.get_slot_global(i)) {
                slot->status = slot_status_of(*word);
            }
        }
    }
    if (parsed.has_slot_or_action_key) {
        report_action_locked(find_slot(system_info_, is_blocked) ? AmsAction::ERROR
                             : parsed.tool_change                ? AmsAction::LOADING
                                                                 : AmsAction::IDLE);
    }

    if (parsed.last_load_slot && *parsed.last_load_slot < 0) {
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
    } else if (parsed.last_load_slot) {
        if (auto* slot = system_info_.get_slot_global(*parsed.last_load_slot)) {
            slot->status = SlotStatus::LOADED;
            system_info_.current_slot = *parsed.last_load_slot;
            system_info_.current_tool = slot->mapped_tool;
            system_info_.filament_loaded = true;
        }
    } else if (system_info_.filament_loaded) {
        // A state word says nothing of the extruder, so a frame that repeats slot<N> alone
        // leaves the seated slot LOADED (#1199). A fault still shows.
        auto* seated = system_info_.get_slot_global(system_info_.current_slot);
        if (seated && !is_blocked(*seated)) {
            seated->status = SlotStatus::LOADED;
        }
    }
}

void AmsBackendQidi::apply_slot_identity_locked(int slot_index, SlotInfo& slot,
                                                const qidi::SaveVariables& parsed) {
    const auto& stated = parsed.ids[static_cast<size_t>(slot_index)];
    SlotIds& ids = slot_ids_[static_cast<size_t>(slot_index)];
    if (stated.filament_code) {
        ids.filament_code = *stated.filament_code;
        ids.filament_id = 0;
    } else if (stated.filament_id) {
        ids.filament_id = *stated.filament_id;
        ids.filament_code.clear();
    }
    if (stated.color_list) {
        ids.color_rgb = stated.color_rgb;
        ids.color_id = 0;
    } else if (stated.color_id) {
        ids.color_id = *stated.color_id;
        ids.color_rgb.reset();
    }
    if (stated.vendor_id) {
        ids.vendor_id = *stated.vendor_id;
    }

    // Ahead of the paint, so a slot whose record goes shows the new spool in this same frame.
    const helix::ams::InsertVerdict verdict = check_hardware_event_clear(slot, slot_index);

    // An unset id blanks its field. An id that names no row says nothing: the slot keeps what
    // it shows, and the lane gets no reading, which the shown value must not be taken for.
    helix::ams::Observation reading(helix::ams::ObservationSource::Firmware);
    auto& stated_temps = stated_temps_[slot_index];
    std::optional<int> nozzle_min;
    std::optional<int> nozzle_max;
    const auto show_filament = [&](const std::string& type, int min, int max) {
        stated_temps = {min, max};
        nozzle_min = min > 0 ? std::optional(min) : std::nullopt;
        nozzle_max = max > 0 ? std::optional(max) : std::nullopt;
        if (!type.empty()) {
            slot.material = type;
            reading.material = type;
        }
    };
    const auto show_vendor = [&](const std::string& vendor) {
        if (!vendor.empty()) {
            slot.brand = vendor;
            reading.brand = vendor;
        }
    };
    const auto show_color = [&](std::uint32_t rgb) {
        slot.color_rgb = rgb;
        if (helix::ams::is_declarable_color(rgb)) {
            reading.color_rgb = rgb;
        }
    };

    if (const auto row = fila_profiles_.find(ids.filament_id); row != fila_profiles_.end()) {
        show_filament(row->second.type, row->second.nozzle_min, row->second.nozzle_max);
    } else if (ids.filament_id == 0) {
        slot.material.clear();
        show_filament({}, 0, 0);
    }
    if (ids.color_rgb) {
        show_color(*ids.color_rgb);
    } else if (ids.color_id == 0) {
        slot.color_rgb = 0;
    } else if (const auto row = color_palette_.find(ids.color_id); row != color_palette_.end()) {
        show_color(row->second);
    }
    if (!ids.filament_code.empty()) {
        // The stock screen leaves vendor_slot<N> alone when it saves a product id.
        slot.brand.clear();
        if (const ControllerSlotInfo* info = controller_info_locked(slot_index)) {
            show_filament(info->filament_type, info->min_temp, info->max_temp);
            show_vendor(info->vendor);
        }
    } else if (ids.vendor_id > 0) {
        const auto row = vendor_names_.find(ids.vendor_id);
        show_vendor(row == vendor_names_.end() ? std::string() : row->second);
    } else {
        // Row 0 is "Generic", which a slot with no tag has too.
        slot.brand.clear();
    }
    if (reading.material) {
        ids.explained = ids.filament_token();
    }
    show_stated_temps_locked(slot_index, slot);
    helix::ams::ingest(lane_id(slot_index), reading);
    helix::ams::keep_tag_reading(tag_readings_, slot_index, reading, nozzle_min, nozzle_max);

    // The ids are the Box's memory of the last spool, so one put in without moving them is one
    // nothing was read of.
    const bool put_in =
        spool_put_in_locked(slot_index, parsed.slot_state[static_cast<size_t>(slot_index)]
                                            ? slot_status_reports_filament(slot.status)
                                            : std::nullopt);
    if (put_in && verdict == helix::ams::InsertVerdict::NoEvidence) {
        offer_same_spool(slot_index);
    }
}

// Which spool is in a slot

void AmsBackendQidi::drop_firmware_held_fields(helix::ams::Observation& record) const {
    record.material.reset();
    record.color_rgb.reset();
}

void AmsBackendQidi::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    // The frames restate material, color and brand. The rest exists only in the lane's records.
    const auto it = overrides_.find(slot_index);
    helix::ams::clear_lane_only_identity(slot, it == overrides_.end() ? nullptr : &it->second);
    show_stated_temps_locked(slot_index, slot);
}

std::optional<helix::ams::Observation>
AmsBackendQidi::firmware_identity_locked(int slot_index) const {
    auto stated = helix::ams::lane_sources(lane_id(slot_index)).firmware;
    const auto i = static_cast<size_t>(slot_index);
    const SlotIds& ids = slot_ids_.at(i);
    if (!stated || stated->material || ids.filament_token() == "0") {
        return stated;
    }
    // Nothing explains the id. The copy stands only while it can be this id's own: the id that
    // last named a material, or, before any has, until the source that explains ids is read.
    const bool source_read =
        ids.filament_code.empty() ? !fila_profiles_.empty() : i < controller_slots_.size();
    const bool may_be_its_own =
        ids.explained.empty() ? !source_read : ids.explained == ids.filament_token();
    return may_be_its_own ? std::nullopt : stated;
}

std::string AmsBackendQidi::SlotIds::filament_token() const {
    return filament_code.empty() ? std::to_string(filament_id) : filament_code;
}

std::string AmsBackendQidi::SlotIds::color_token() const {
    return color_rgb ? fmt::format("#{:06X}", *color_rgb) : std::to_string(color_id);
}

std::string AmsBackendQidi::SlotIds::fingerprint() const {
    const std::string filament = filament_token();
    const std::string color = color_token();
    return filament == "0" && color == "0" ? std::string() : filament + "|" + color;
}

std::string AmsBackendQidi::normalize_legacy_fingerprint(const std::string& stored) {
    if (std::count(stored.begin(), stored.end(), '|') != 2) {
        return stored;
    }
    const std::string folded = stored.substr(0, stored.rfind('|'));
    const bool numeric = std::all_of(folded.begin(), folded.end(),
                                     [](char ch) { return ch == '|' || (ch >= '0' && ch <= '9'); });
    return numeric ? folded : stored;
}

helix::ams::InsertVerdict AmsBackendQidi::check_hardware_event_clear(SlotInfo& slot,
                                                                     int slot_index) {
    using helix::ams::InsertVerdict;
    const SlotIds& ids = slot_ids_[static_cast<size_t>(slot_index)];
    if (!ids.filament_code.empty() && product_types_.count(ids.filament_code) == 0) {
        // Nothing has said yet what this product is. The controller's word on it brings the
        // same ids here again.
        return InsertVerdict::NoEvidence;
    }
    const std::string now = ids.fingerprint();
    std::string before;
    if (rfid_tracker_.observe(slot_index, now, &before) != helix::ams::FingerprintEvent::Changed) {
        return InsertVerdict::NoEvidence;
    }

    // Our own edit comes back one variable at a time.
    if (edit_answer_out_locked(slot_index) ||
        helix::ams::lane_sources(lane_id(slot_index)).pending.has_value()) {
        spdlog::debug("{} Slot {} ids {} -> {} with an edit in flight", backend_log_tag(),
                      slot_index, before, now);
        return InsertVerdict::SameSpool;
    }

    const helix::ams::SpoolEvidence read = fingerprint_evidence_locked(now);
    const InsertVerdict verdict = helix::ams::classify_insert(
        before.empty() ? std::nullopt : std::optional(fingerprint_evidence_locked(before)), read);
    spdlog::info("{} Slot {} ids {} -> {}", backend_log_tag(), slot_index, before, now);
    // The ids are rows of the Box's own lists, which an edit writes too, so they never prove
    // another spool.
    const auto record = overrides_.find(slot_index);
    if (record == overrides_.end() ||
        (verdict != InsertVerdict::DifferentSpool && !clear_held_locked(slot_index))) {
        return verdict;
    }
    if (helix::ams::record_states_reading(record->second, read.material, read.color_rgb)) {
        keep_held_record_locked(slot_index);
    } else {
        (void)clear_after_reread_locked(slot_index, slot);
    }
    return verdict;
}

helix::ams::SpoolEvidence
AmsBackendQidi::fingerprint_evidence_locked(const std::string& fingerprint) const {
    helix::ams::SpoolEvidence evidence;
    const auto sep = fingerprint.find('|');
    if (sep == std::string::npos) {
        return evidence;
    }
    const std::string fila_token = fingerprint.substr(0, sep);
    const std::string color_token = fingerprint.substr(sep + 1);
    const bool fila_is_row = qidi::is_all_digits(fila_token);
    const bool fila_is_code = !fila_is_row && qidi::read_filament_code(nlohmann::json(fila_token));
    const bool color_is_row = qidi::is_all_digits(color_token);
    std::optional<std::uint32_t> color;
    if (!color_is_row && color_token.size() == 7 && color_token.front() == '#') {
        color = helix::parse_hex_color(color_token);
    }
    if ((!fila_is_row && !fila_is_code) || (!color_is_row && !color)) {
        return evidence; // no form the Box saves
    }
    evidence.tag_read_complete = true;

    if (fila_is_code) {
        if (const auto product = product_types_.find(fila_token); product != product_types_.end()) {
            evidence.material = product->second;
        }
    } else if (const auto row =
                   fila_profiles_.find(tio::parse_leading<int>(fila_token).value_or(0));
               row != fila_profiles_.end()) {
        evidence.material = row->second.type;
    }
    if (color_is_row) {
        const auto row = color_palette_.find(tio::parse_leading<int>(color_token).value_or(0));
        color = row == color_palette_.end() ? std::nullopt : std::optional(row->second);
    }
    if (color && helix::ams::is_declarable_color(*color)) {
        evidence.color_rgb = color;
    }

    // The tables load late or not at all. An id they do not name is still an identity the Box
    // chose, so the ids themselves are compared: read as "nothing known", another spool would
    // keep the last one's record.
    if ((fila_token != "0" && evidence.material.empty()) ||
        (color_token != "0" && !evidence.color_rgb)) {
        evidence = {};
        evidence.tag_read_complete = true;
        evidence.tag_uid = fmt::format("fila#{}|color#{}", fila_token, color_token);
    }
    return evidence;
}

// Edits

int AmsBackendQidi::resolve_fila_id(const std::map<int, FilaProfile>& profiles,
                                    const std::string& material, const std::string& name) {
    const auto row_where = [&profiles](std::string FilaProfile::*field, const std::string& want) {
        const auto row = std::find_if(profiles.begin(), profiles.end(), [&](const auto& candidate) {
            return !want.empty() && tio::equals_ignore_case(candidate.second.*field, want);
        });
        return row == profiles.end() ? 0 : row->first;
    };
    const int named = row_where(&FilaProfile::name, name);
    return named > 0 ? named : row_where(&FilaProfile::type, material);
}

int AmsBackendQidi::resolve_color_id(const std::map<int, std::uint32_t>& palette,
                                     std::uint32_t rgb) {
    return helix::nearest_palette_key(palette, rgb, 0);
}

int AmsBackendQidi::resolve_vendor_id(const std::map<int, std::string>& vendors,
                                      const std::string& brand) {
    for (const std::string& want : {brand, std::string("Generic")}) {
        for (const auto& [id, name] : vendors) {
            if (!want.empty() && tio::equals_ignore_case(name, want)) {
                return id;
            }
        }
    }
    return 0;
}

helix::ams::EditPlan AmsBackendQidi::plan_edit_locked(int slot_index, const SlotInfo& /*before*/,
                                                      const SlotInfo& edited) const {
    helix::ams::EditPlan plan;
    const SlotIds& ids = slot_ids_[static_cast<size_t>(slot_index)];
    SlotInfo stored = edited;
    // One script: Klipper stops at a line it rejects. A cleared field is written as 0, or the
    // Box would go on stating the old row.
    const auto save = [&plan, slot_index](const char* variable, int row) {
        plan.command += fmt::format("{}SAVE_VARIABLE VARIABLE={}{} VALUE={}",
                                    plan.command.empty() ? "" : "\n", variable, slot_index, row);
    };

    // A material may be a type ("ABS") or a product ("ABS Rapido"). One that still names the
    // row the Box holds keeps it: several rows share a type.
    const auto held = fila_profiles_.find(ids.filament_id);
    const bool keeps_row = held != fila_profiles_.end() &&
                           (tio::equals_ignore_case(held->second.type, edited.material) ||
                            tio::equals_ignore_case(held->second.name, edited.material));
    if (edited.material.empty()) {
        if (ids.filament_token() != "0") {
            save("filament_slot", 0);
        }
    } else {
        const int row = keeps_row
                            ? held->first
                            : resolve_fila_id(fila_profiles_, edited.material, edited.material);
        if (row == 0) {
            const std::string why =
                fila_profiles_.empty()
                    ? std::string(lv_tr("the QIDI Box filament list has not loaded"))
                    : fmt::format(
                          fmt::runtime(lv_tr("the QIDI Box has no {} in its filament list")),
                          edited.material);
            plan.refusal = AmsError(AmsResult::WRONG_STATE,
                                    fmt::format("no filament list row for '{}'", edited.material),
                                    why, "", slot_index);
            return plan;
        }
        if (!keeps_row) {
            save("filament_slot", row);
        }
        // The Box shows a row as its type, so a picked product becomes the spool's name.
        if (const std::string& type = fila_profiles_.at(row).type; !type.empty()) {
            stored.material = type;
            if (type != edited.material && stored.spool_name.empty()) {
                stored.spool_name = edited.material;
            }
        }
    }
    if (!color_palette_.empty()) {
        if (helix::ams::is_declarable_color(edited.color_rgb)) {
            const int row = resolve_color_id(color_palette_, edited.color_rgb);
            save("color_slot", row);
            stored.color_rgb = color_palette_.at(row);
        } else if (ids.color_token() != "0") {
            save("color_slot", 0);
        }
    }
    if (!vendor_names_.empty()) {
        save("vendor_slot", resolve_vendor_id(vendor_names_, edited.brand));
    }

    if (stored.material != edited.material || stored.color_rgb != edited.color_rgb) {
        plan.stored = std::move(stored);
    }
    return plan;
}

AmsError AmsBackendQidi::can_set_tool_mapping(int tool_number, int slot_index) const {
    return tool_number < 0 ? AmsErrorHelper::tool_out_of_range(tool_number)
                           : validate_slot_index(slot_index);
}

AmsError AmsBackendQidi::set_tool_mapping_impl(int tool_number, int slot_index) {
    if (auto err = can_set_tool_mapping(tool_number, slot_index); !err.success()) {
        return err;
    }
    // Klipper strips one layer of quotes, and SAVE_VARIABLE then reads what is left as a
    // Python literal, so the string needs its own pair.
    return execute_gcode("SAVE_VARIABLE VARIABLE=value_t" + std::to_string(tool_number) +
                         " VALUE='\"slot" + std::to_string(slot_index) + "\"'");
}

// Jobs

AmsError AmsBackendQidi::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    switch (want.kind) {
    case JobKind::Load:
        return plan_load_locked(want.target, plan);
    case JobKind::Unload:
        return plan_unload_locked(want.target, plan);
    case JobKind::ChangeTool: {
        // The box's own slots have no T<n> macro on a Q2, so a tool change loads its slot.
        const auto& slots = system_info_.tool_to_slot_map;
        const auto tool = static_cast<size_t>(want.target);
        if (want.target < 0 || tool >= slots.size() || slots[tool] < 0) {
            return AmsErrorHelper::tool_out_of_range(want.target);
        }
        return plan_load_locked(slots[tool], plan);
    }
    default:
        return not_offered(want);
    }
}

AmsError AmsBackendQidi::plan_load_locked(int slot_index, JobPlan& plan) const {
    const SlotInfo* target = system_info_.get_slot_global(slot_index);
    if (!target) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slot_index_bound_locked() - 1);
    }
    plan.action = AmsAction::LOADING;
    plan.target_slot = slot_index;
    if (box_uses_multi_color_) {
        // The controller heats, swaps out a seated slot, feeds and wipes.
        plan.gcode = "MULTI_COLOR_LOAD SLOT=slot" + std::to_string(slot_index);
        plan.nozzle_done = true;
        return AmsErrorHelper::success();
    }

    // EXTRUDER_LOAD neither heats nor takes out what is loaded, which it would jam on.
    const SlotInfo* other = find_slot(system_info_, [slot_index](const SlotInfo& slot) {
        return slot.status == SlotStatus::LOADED && slot.global_index != slot_index;
    });
    if (other) {
        plan.gcode = build_unload_gcode(other->global_index, load_temp_for_slot(*other)) + "\n";
    }
    plan.gcode +=
        fmt::format("M109 S{}\nEXTRUDER_LOAD SLOT=slot{}\n{}M104 S0", load_temp_for_slot(*target),
                    slot_index, fw_has_clear_nozzle_ ? "CLEAR_NOZZLE\n" : "");
    // The only line that moves the toolhead, and it expects a homed one.
    plan.home_first = fw_has_clear_nozzle_;
    plan.ends_nozzle_off = true;
    return AmsErrorHelper::success();
}

AmsError AmsBackendQidi::plan_unload_locked(int slot_index, JobPlan& plan) const {
    if (slot_index != helix::ui::kActiveHeadSlot && !system_info_.get_slot_global(slot_index)) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slot_index_bound_locked() - 1);
    }
    // M603 unloads whatever is in the extruder, so another slot than that one is refused. A
    // faulted slot can be the seated one.
    const SlotInfo* slot = find_slot(system_info_, [this, slot_index](const SlotInfo& s) {
        const bool seated =
            s.status == SlotStatus::LOADED ||
            (system_info_.filament_loaded && s.global_index == system_info_.current_slot);
        return seated && (slot_index == helix::ui::kActiveHeadSlot || s.global_index == slot_index);
    });
    if (!slot) {
        return AmsErrorHelper::not_loaded();
    }
    plan.action = AmsAction::UNLOADING;
    plan.target_slot = slot->global_index;
    if (box_uses_multi_color_) {
        plan.gcode = "MULTI_COLOR_UNLOAD SLOT=slot" + std::to_string(slot->global_index);
        plan.nozzle_done = true;
        return AmsErrorHelper::success();
    }
    plan.gcode = build_unload_gcode(slot->global_index, load_temp_for_slot(*slot));
    plan.ends_nozzle_off = true;
    return AmsErrorHelper::success();
}

std::string AmsBackendQidi::build_unload_gcode(int slot_index, int temp) const {
    if (!fw_has_m603_) {
        return fmt::format("M109 S{}\nEXTRUDER_UNLOAD SLOT=slot{}\nM104 S0", temp, slot_index);
    }
    std::string script = fmt::format("M603 S{}", temp);
    if (const std::string restore = helix::filament_macros::restore_after("M603");
        !restore.empty()) {
        script += "\n" + restore;
    }
    return script;
}

std::string AmsBackendQidi::eject_unavailable_reason(int slot_index) const {
    if (supports_lane_eject() || !get_slot_info(slot_index).is_present()) {
        return {};
    }
    return lv_tr("Eject needs [force_move] enabled in printer config");
}

AmsError AmsBackendQidi::eject_lane(int slot_index) {
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }
    // The controller first: it rejects FORCE_MOVE even where force_move is on (#1083).
    if (box_uses_multi_color_) {
        return execute_gcode("MULTI_COLOR_BOX_UNLOAD SLOT=slot" + std::to_string(slot_index));
    }
    if (!fw_force_move_enabled_) {
        return AmsErrorHelper::not_supported(
            "QIDI Box: eject needs [force_move] enable_force_move: True");
    }
    // Negative is back into the box.
    return execute_gcode("FORCE_MOVE STEPPER=\"box_stepper slot" + std::to_string(slot_index) +
                         "\" VELOCITY=" + std::to_string(eject_velocity_mm_s()) +
                         " DISTANCE=" + std::to_string(-eject_distance_mm()));
}

// Dryer

void AmsBackendQidi::apply_box_extras(const nlohmann::json& box_extras) {
    const auto drying = qidi::parse_box_drying_state(box_extras);
    if (!drying) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    drying_timer_supported_ = true;
    for (const auto& [box, end_time] : *drying) {
        if (static_cast<size_t>(box) < dryers_.size()) {
            set_dry_end_locked(dryers_[static_cast<size_t>(box)],
                               static_cast<std::time_t>(end_time));
        }
    }
}

void AmsBackendQidi::apply_box_dry_macro(const nlohmann::json& variables) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (drying_timer_supported_) {
        return;
    }
    for (size_t i = 0; i < dryers_.size(); ++i) {
        const std::string key = "end_" + std::to_string(i + 1);
        if (json_util::has_member(variables, key)) {
            set_dry_end_locked(dryers_[i], static_cast<std::time_t>(
                                               json_util::safe_int64(variables, key.c_str())));
        }
    }
}

void AmsBackendQidi::set_dry_end_locked(BoxDryer& box, std::time_t end) {
    if (end == box.end) {
        return;
    }
    box.end = end;
    if (end <= 0) {
        box.off_at.reset();
        box.info.duration_min = 0;
        return;
    }
    const std::time_t now = now_fn_();
    // The printer states no length, so a cycle counts from when its end was first seen.
    if (end > now) {
        box.info.duration_min = static_cast<int>((end - now + 59) / 60);
    }
    const std::time_t left = end > now ? std::min(end - now, kMaxDryS) : kMaxDryS;
    box.off_at = steady_now_fn_() + std::chrono::seconds(left) + kOverrunGraceS;
}

void AmsBackendQidi::end_overrun_heat() {
    std::vector<int> boxes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (drying_timer_supported_) {
            return;
        }
        const auto now = steady_now_fn_();
        for (size_t i = 0; i < dryers_.size(); ++i) {
            BoxDryer& box = dryers_[i];
            if (box.off_at && box.info.target_temp_c > 0.0f && now >= *box.off_at) {
                box.off_at = now + kOverrunGraceS;
                boxes.push_back(static_cast<int>(i) + 1);
            }
        }
    }
    for (const int box : boxes) {
        spdlog::warn("{} Box {} is still heating past its drying time; turning it off",
                     backend_log_tag(), box);
        execute_gcode(box_heater_off(box));
    }
}

std::optional<DryerInfo> AmsBackendQidi::dryer_locked(int unit) const {
    if (unit < 0 || static_cast<size_t>(unit) >= dryers_.size()) {
        return std::nullopt;
    }
    const BoxDryer& box = dryers_[static_cast<size_t>(unit)];
    DryerInfo info = box.info;
    const DryerCountdown left =
        box.end > 0 ? dryer_countdown(box.end, now_fn_()) : DryerCountdown{};
    // A heated box can always be stopped: without the timer, the end feeds only the countdown.
    info.active = drying_timer_supported_ ? left.running : info.target_temp_c > 0.0f;
    info.remaining_min = info.active ? left.remaining_min : 0;
    // ENABLE_BOX_DRY takes whole hours, so a change would start a new cycle.
    info.supports_live_temp = info.supports_live_duration =
        !drying_timer_supported_ && box_dry_macro_loaded();
    return info;
}

AmsError AmsBackendQidi::dryer_start_gcode_locked(const DryingRequest& request,
                                                  std::string& gcode) const {
    const int box = request.unit + 1;
    const int temp = static_cast<int>(request.temp_c);
    if (drying_timer_supported_) {
        // Rounded up, so a cycle is never shorter than asked for.
        gcode = fmt::format("ENABLE_BOX_DRY BOX={} TEMP={} END_TIME={}", box, temp,
                            (request.duration_min + 59) / 60);
        return AmsErrorHelper::success();
    }
    // Nothing else ends a bare heater target, so without the macro no heat.
    if (!box_dry_macro_loaded()) {
        return AmsError(AmsResult::HELPER_MACROS_REQUIRED, "HELIX_BOX_DRY is not loaded",
                        lv_tr("Drying needs the current HelixScreen helper macros. Install "
                              "or update them first."));
    }
    gcode = fmt::format("HELIX_BOX_DRY BOX={} TEMP={} MINUTES={} END={}", box, temp,
                        request.duration_min,
                        now_fn_() + static_cast<std::time_t>(request.duration_min) * 60);
    return AmsErrorHelper::success();
}

AmsError AmsBackendQidi::dryer_stop_gcode_locked(int unit, std::string& gcode) const {
    const int box = unit + 1;
    if (drying_timer_supported_) {
        gcode = "DISABLE_BOX_DRY BOX=" + std::to_string(box);
        return AmsErrorHelper::success();
    }
    // The plain command first: it turns the heat off whatever is installed.
    gcode = box_heater_off(box);
    if (box_dry_macro_loaded()) {
        gcode += "\nHELIX_BOX_DRY_STOP BOX=" + std::to_string(box);
    }
    return AmsErrorHelper::success();
}

void AmsBackendQidi::on_dryer_settled_locked(int unit, const std::optional<DryingRequest>& start) {
    if (static_cast<size_t>(unit) >= dryers_.size()) {
        return;
    }
    BoxDryer& box = dryers_[static_cast<size_t>(unit)];
    if (!start) {
        set_dry_end_locked(box, 0);
        box.info.target_temp_c = 0.0f;
        return;
    }
    // Normally the frames have said both by now. For a start whose answer was lost they may
    // not, and the box then counts as heating, with its overrun watched.
    box.info.target_temp_c = start->temp_c;
    if (const std::time_t now = now_fn_(); box.end <= now) {
        set_dry_end_locked(box, now + static_cast<std::time_t>(start->duration_min) * 60);
    }
}

// Faults

namespace {

/// TRY_MOVE_AGAIN re-runs the step retry_step names, heating first where it needs to, and
/// resumes the print when nothing new fails.
void offer_try_again(helix::ErrorEvent& e, int slot) {
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.sticky = true;
    helix::RecoveryAction retry{lv_tr("Retry"), "TRY_MOVE_AGAIN", "qidi::try_move_again",
                                "primary"};
    retry.acts_on_lane = slot;
    retry.requires_paused = true;
    e.recovery_actions = {retry, {lv_tr("OK"), "", "qidi::dismiss", ""}};
}

struct RetryableStep {
    qidi::FaultCode code;
    int slot = -1; ///< global, from 0
};

/// What TRY_MOVE_AGAIN would re-run. retry_step counts slots from 1: `_00` is no slot.
std::optional<RetryableStep> retryable_step(const std::string& retry_step) {
    int slot_number = 0;
    const auto code = qidi::decode_retry_step(retry_step, &slot_number);
    if (!code || !qidi::try_again_retries(*code) || slot_number < 1) {
        return std::nullopt;
    }
    return RetryableStep{*code, slot_number - 1};
}

/// An empty gcode closes the dialog and sends nothing. Without an action it could not be closed.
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
        // The Plus 4 and Q2 have TRY_MOVE_AGAIN. The Max 4 is not known to.
        if (box_uses_multi_color_) {
            return std::nullopt;
        }
        pending = retryable_step(retry_step_);
    }
    auto e = qidi::classify_fault_line(raw_line, ctx);
    if (!e) {
        return e;
    }
    // The line comes ahead of the status frame with its retry_step: until then it offers only OK,
    // and current_error() brings Retry in its place. Only in a paused print: retry_step and the
    // slot states are saved, so elsewhere Retry could heat and move filament on stale ones.
    if (ctx.is_paused && pending && pending->code == *code) {
        offer_try_again(*e, pending->slot);
        // Retry only under text that names the slot it moves filament on.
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
    const SlotInfo* faulted = find_slot(system_info_, is_blocked);
    if (!faulted) {
        return std::nullopt;
    }
    const int blocked = faulted->global_index;
    // Worded as the console line is, so one dialog covers both. A retry_step for another slot
    // says nothing of this one.
    if (const auto pending = box_uses_multi_color_ ? std::nullopt : retryable_step(retry_step_);
        pending && pending->slot == blocked) {
        const std::string label = fmt::format("{}{}", blocked / kQidiSlotsPerBox + 1,
                                              static_cast<char>('A' + blocked % kQidiSlotsPerBox));
        auto worded = qidi::classify_fault_line(
            fmt::format("Code:{}; Message:{}", qidi::format_fault_code(pending->code), label), {});
        if (worded) {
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
    e.title = lv_tr("Filament System Error");
    e.detail = fmt::format(fmt::runtime(lv_tr("{} is blocked — manual intervention required")),
                           helix::ui::lane_label(lane_noun(), blocked));
    // What clears a blocked slot is not known, so nothing is offered but OK (#1041).
    offer_dismiss(e);
    return e;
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
