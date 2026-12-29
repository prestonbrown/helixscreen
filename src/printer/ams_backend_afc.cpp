// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_afc.h"

#include "afc_defaults.h"
#include "ams_backend_afc_internal.h"
#include "ams_status_json.h"
#include "core/text_io.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "settings_manager.h"
#include "system/afc_message_dedup.h"
#include "toolchanger_addon.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <climits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

using namespace ams_backend_afc_detail;

namespace {

constexpr AfcUnitTypeRow kAfcUnitTypeRows[] = {
    // Elegoo CANVAS (COSMOS's AFC_canvas.py): lanes CANVAS_1..4 under labels 1-4, each on a DC
    // motor. canvas.cfg gives each a prep switch.
    {"canvas", true, true, true, false, false},    {"HTLF", false, false, false, true, true},
    {"Claymore", false, false, false, true, true}, {"OpenAMS", false, false, false, true, false},
    {"ACE", false, false, false, true, false},     {"ACE2", false, false, false, true, false},
};

/// The status line while a hub holds a strand no loaded lane accounts for.
constexpr const char* kHubStrandDetail =
    TR_NOOP("Filament is in the hub with no lane loaded. Clear the hub to load.");
/// The status line while the toolhead sensor reads filament no loaded lane owns.
constexpr const char* kToolheadStrandDetail =
    TR_NOOP("Filament is at the toolhead with no lane loaded.");

// A firmware state token as sentence-case words: "ToolSwap" is "Tool swap", "purging_bucket"
// "Purging bucket". For states with no translation.
std::string humanize_state(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 4);
    bool word_start = true;
    for (size_t i = 0; i < raw.size(); ++i) {
        auto c = static_cast<unsigned char>(raw[i]);
        if (std::isalnum(c) == 0) {
            // Any separator run collapses to a single space.
            if (!out.empty() && out.back() != ' ')
                out.push_back(' ');
            word_start = true;
            continue;
        }
        // A word starts at an uppercase letter after a lowercase one or a digit, or before one at
        // the end of an acronym ("HUBLoading").
        if (std::isupper(c) != 0 && i > 0) {
            auto prev = static_cast<unsigned char>(raw[i - 1]);
            bool after_lower = std::isalnum(prev) != 0 && std::isupper(prev) == 0;
            bool acronym_end = std::isupper(prev) != 0 && i + 1 < raw.size() &&
                               std::islower(static_cast<unsigned char>(raw[i + 1])) != 0;
            if (after_lower || acronym_end) {
                if (!out.empty() && out.back() != ' ')
                    out.push_back(' ');
                word_start = true;
            }
        }
        // Sentence case: capitalize only the very first character.
        if (word_start && out.empty()) {
            out.push_back(static_cast<char>(std::toupper(c)));
        } else {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
        word_start = false;
    }
    // Trim a trailing separator-induced space.
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

} // namespace

namespace ams_backend_afc_detail {

bool is_ace_unit_type(const std::string& type) {
    return type.rfind("ACE", 0) == 0;
}

const AfcUnitTypeRow* afc_unit_type_row(const std::string& type) {
    for (const auto& row : kAfcUnitTypeRows) {
        if (type == row.type) {
            return &row;
        }
    }
    return nullptr;
}

bool lane_has_prep_switch(const std::vector<AfcUnitInfo>& units, const std::string& lane) {
    for (const AfcUnitInfo& unit : units) {
        if (std::find(unit.lanes.begin(), unit.lanes.end(), lane) != unit.lanes.end()) {
            const AfcUnitTypeRow* row = afc_unit_type_row(unit.type);
            return !(row && row->no_prep_switch);
        }
    }
    return true;
}

bool every_unit_type(const std::vector<AfcUnitInfo>& units, bool AfcUnitTypeRow::*field) {
    return !units.empty() && std::all_of(units.begin(), units.end(), [field](const AfcUnitInfo& u) {
        const AfcUnitTypeRow* row = afc_unit_type_row(u.type);
        return row && row->*field;
    });
}

int trailing_number(const std::string& s) {
    auto pos = s.find_last_not_of("0123456789");
    if (pos == std::string::npos || pos == s.size() - 1)
        return INT_MAX;
    // An out-of-int-range suffix sorts last, same as a non-numeric name.
    return helix::text_io::parse_leading<int>(s.substr(pos + 1)).value_or(INT_MAX);
}

bool natural_less(const std::string& a, const std::string& b) {
    int na = trailing_number(a);
    int nb = trailing_number(b);
    if (na != nb)
        return na < nb;
    return a < b;
}

std::string afc_state_detail(std::string_view raw) {
    struct StateLabel {
        const char* token;
        const char* label;
    };
    static constexpr StateLabel kLabels[] = {
        {"idle", TR_NOOP("Idle")},
        {"initialized", TR_NOOP("Initialized")},
        {"loading", TR_NOOP("Loading")},
        {"unloading", TR_NOOP("Unloading")},
        {"error", TR_NOOP("Error")},
        {"ejecting", TR_NOOP("Ejecting")},
        {"moving", TR_NOOP("Moving lane")},
        {"restoring", TR_NOOP("Restoring position")},
        {"toolswap", TR_NOOP("Tool swap")},
        {"tooldock", TR_NOOP("Docking tool")},
        {"toolpickup", TR_NOOP("Picking up tool")},
    };
    const std::string token = ams_normalize_state_token(raw);
    for (const auto& e : kLabels) {
        if (token == e.token)
            return e.label;
    }
    return humanize_state(raw);
}

} // namespace ams_backend_afc_detail

AmsBackendAfc::AmsBackendAfc(IMoonrakerAPI* api, IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::AFC;
    system_info_.type_name = "AFC";
    auto caps = helix::printer::afc_default_capabilities();
    // AFC has no on/off switch for endless spool: present means on. Sourced
    // from the shared defaults so the mock's AFC scenario cannot drift.
    system_info_.endless_spool_enabled = caps.supports_endless_spool;
    system_info_.supports_bypass = caps.supports_bypass;
    system_info_.supports_purge = caps.supports_purge;
    // Unknown until AFC.cfg says: no tip step is shown rather than a cut the machine may lack.
    system_info_.tip_method = TipMethod::NONE;
    // Default to hardware sensor. Actual detection happens in set_discovered_sensors()
    // which checks for "filament_switch_sensor virtual_bypass" in the Klipper objects list.
    system_info_.has_hardware_bypass_sensor = true;

    // AFC keeps printer.AFC.message across our restarts: without the last session's text the old
    // message would toast again at every connect.
    dedup_seed_ = AfcMessageDedup::instance().last_error_text();

    spdlog::debug("[AMS AFC] Backend created");
}

AmsBackendAfc::~AmsBackendAfc() {
    // Expire queued callbacks before this class's members are destroyed; the
    // base guard itself outlives them.
    lifetime_.invalidate();
}

// Sensor Ownership (#1054)

bool AmsBackendAfc::owns_filament_sensor(const std::string& bare_name,
                                         const helix::PrinterDiscovery& discovery) {
    auto ends_with = [](const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    };

    // Fixed names: the extruder's, and the quiet-mode switch AFC registers on itself
    // (show_quiet_mode), whose ENABLE toggles AFC's quiet moves.
    if (bare_name == "tool_start" || bare_name == "tool_end" || bare_name == "quiet_mode") {
        return true;
    }
    // COSMOS's canvas.cfg deletes the stock runout switch and motion sensor: the CANVAS watches for
    // runout itself.
    if (bare_name == "filament_sensor" || bare_name == "filament_motion") {
        const std::string stock = bare_name == "filament_sensor"
                                      ? "filament_switch_sensor filament_sensor"
                                      : "filament_motion_sensor filament_motion";
        const auto& units = discovery.afc_unit_object_names();
        const auto& reported = discovery.filament_sensor_names();
        return std::any_of(units.begin(), units.end(),
                           [](const auto& unit) { return unit.rfind("AFC_canvas ", 0) == 0; }) &&
               std::find(reported.begin(), reported.end(), stock) == reported.end();
    }
    // Each [AFC_hub <name>] registers its switch as <name>_Hub.
    for (const auto& hub : discovery.afc_hub_names()) {
        if (bare_name == hub + "_Hub") {
            return true;
        }
    }
    // <extruder>_tool_start and <extruder>_tool_end. A `pin_tool_start: virtual` one is a software
    // switch whose ENABLE sets AFC's toolhead load state, so it is never a plain runout toggle.
    for (const auto& extruder : discovery.afc_extruder_names()) {
        if (bare_name == extruder + "_tool_start" || bare_name == extruder + "_tool_end") {
            return true;
        }
    }
    // Per-lane sensors are <lane>_prep, <lane>_load, <lane>_selector.
    for (const auto& lane : discovery.afc_lane_names()) {
        if (bare_name == lane + "_prep" || bare_name == lane + "_load" ||
            bare_name == lane + "_selector") {
            return true;
        }
    }
    // Per-buffer sensors are <buffer>_expanded, <buffer>_compressed.
    for (const auto& buffer : discovery.afc_buffer_names()) {
        if (bare_name == buffer + "_expanded" || bare_name == buffer + "_compressed") {
            return true;
        }
    }
    // AFC HTLF units register <unit>_home_pin. The unit name may be anything;
    // once AFC is the detected backend, the _home_pin suffix is unambiguous.
    return ends_with(bare_name, "_home_pin");
}

// Capability queries

bool AmsBackendAfc::auto_unloads_after_print() const {
    // AFC's post-print unload depends on the user's end-of-print macros, so
    // this is a per-printer user setting rather than a firmware constant.
    return SettingsManager::instance().get_unload_after_print();
}

// Lifecycle Management

void AmsBackendAfc::on_started() {
    // A namespace of our own: AFC deletes all of lane_data on every boot.
    open_lane_record_store("afc", kOverrideNamespace);
    watch_print_lifecycle();

    detect_afc_version();
    detect_afc_commands();

    // Lanes from discovery show at once; query_lane_data() adds their colors, materials and spools.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!discovered_lane_names_.empty() && !slots_.is_initialized()) {
            spdlog::info("[AMS AFC] Initializing {} lanes from discovery",
                         discovered_lane_names_.size());
            initialize_slots(discovered_lane_names_);
        }
    }

    // Always asked: AFC's lane_data_enabled says whether Moonraker has the [lane_data] section, not
    // whether the namespace holds data.
    query_lane_data();

    // The only published source of th_extruder_name. Until it lands the section name stands in.
    query_afc_configfile_topology();

    // The first subscription response brings the initial state: this backend starts before it.

    // Load AFC config files for device settings
    load_afc_configs();
}

nlohmann::json AmsBackendAfc::required_status_objects(const helix::PrinterDiscovery& hw) {
    std::vector<std::string> afc_objects;
    for (const auto& name : hw.printer_objects()) {
        if (name == "AFC" || name.rfind("AFC_", 0) == 0) {
            afc_objects.push_back(name);
        }
    }
    return required_status_objects(afc_objects);
}

nlohmann::json AmsBackendAfc::required_status_objects(const std::vector<std::string>& afc_objects) {
    using nlohmann::json;
    static const json state_fields = helix::json_util::string_array({"connected",
                                                                     "bypass_state",
                                                                     "quiet_mode",
                                                                     "current_load",
                                                                     "current_lane",
                                                                     "current_state",
                                                                     "current_tool",
                                                                     "current_toolchange",
                                                                     "error_state",
                                                                     "filament_loaded",
                                                                     "lane_loaded",
                                                                     "led_state",
                                                                     "message",
                                                                     "name",
                                                                     "number_of_toolchanges",
                                                                     "num_extruders",
                                                                     "status",
                                                                     "system",
                                                                     "tool_sensor_after_extruder",
                                                                     "tool_stn",
                                                                     "tool_stn_unload",
                                                                     "type",
                                                                     "units",
                                                                     "lanes",
                                                                     "hubs",
                                                                     "extruders",
                                                                     "buffers",
                                                                     "maps",
                                                                     "next_lane",
                                                                     "multiple_tool_mapping",
                                                                     "position_saved",
                                                                     "spoolman",
                                                                     "version"});
    // Moonraker delivers only listed fields after the first snapshot, so every key
    // parse_afc_stepper() reads is here. Asking for one an older AFC lacks is harmless.
    static const json stepper_fields = helix::json_util::string_array({"bed_temp",
                                                                       "buffer_status",
                                                                       "color",
                                                                       "current_map",
                                                                       "dist_hub",
                                                                       "endstops",
                                                                       "extruder",
                                                                       "extruder_temp",
                                                                       "filament_name",
                                                                       "filament_status",
                                                                       "filament_status_led",
                                                                       "hub",
                                                                       "initial_weight",
                                                                       "lane",
                                                                       "load",
                                                                       "loaded_to_hub",
                                                                       "map",
                                                                       "material",
                                                                       "multi_color_hexes",
                                                                       "prep",
                                                                       "remember_spool",
                                                                       "runout_lane",
                                                                       "selector",
                                                                       "spool_id",
                                                                       "spool_vendor",
                                                                       "status",
                                                                       "td1_color",
                                                                       "td1_scan_time",
                                                                       "td1_td",
                                                                       "tool_loaded",
                                                                       "vendor_name",
                                                                       "weight"});
    // Every key parse_hub() reads: "cut" is the hub's own cutter, which decides the tip method.
    static const json hub_fields =
        helix::json_util::string_array({"state", "afc_bowden_length", "cut"});
    // Every key parse_buffer() reads but fps_value: the meter draws smoothed_fps, and the raw value
    // changes as often with nothing showing it.
    static const json buffer_fields = helix::json_util::string_array(
        {"state", "distance_to_fault", "error_sensitivity", "fault_detection_enabled", "lanes",
         "active_lane", "fault_timer", "multiplier", "multiplier_high", "multiplier_low",
         "rotation_distance", "set_point", "smoothed_fps"});
    // Every key parse_afc_extruder() reads. on_shuttle is the only signal for
    // which head a toolchanger has mounted (#2191).
    static const json extruder_fields = helix::json_util::string_array(
        {"extruder_name", "is_standalone", "lane_loaded", "next_pickup", "on_shuttle", "status",
         "tool_end", "tool_end_status", "tool_sensor_after_extruder", "tool_start",
         "tool_start_status", "tool_stn", "tool_stn_unload"});
    // Unit-level objects (AFC_BoxTurtle, AFC_OpenAMS, AFC_ACE2, ...): topology arrays,
    // plus an ACE's or a Bambu AMS's dryer and climate and a CFS unit's lane tags.
    static const json unit_fields = afc::unit_object_fields();
    // Every key parse_switch() reads: which lanes a filament switch can route where.
    static const json switch_fields =
        helix::json_util::string_array({"answering", "calibrated", "outlets", "lanes"});

    json objects = json::object();
    for (const auto& name : afc::distinct_status_objects(afc_objects)) {
        if (name == "AFC" || name == "afc") {
            objects[name] = state_fields;
        } else if (name.rfind("AFC_stepper ", 0) == 0 || name.rfind("AFC_lane ", 0) == 0) {
            objects[name] = stepper_fields;
        } else if (name.rfind("AFC_hub ", 0) == 0) {
            objects[name] = hub_fields;
        } else if (name.rfind("AFC_buffer ", 0) == 0) {
            objects[name] = buffer_fields;
        } else if (name.rfind("AFC_extruder ", 0) == 0) {
            objects[name] = extruder_fields;
        } else if (name.rfind("AFC_led ", 0) == 0) {
            continue;
        } else if (name.rfind("AFC_BridgeBox_switch ", 0) == 0) {
            objects[name] = switch_fields;
        } else if (name == "AFC_RFID_scan") {
            // AFC_RFID_SCAN's lanes: every lane with a tag reader, and whether it reads now.
            objects[name] = helix::json_util::string_array({"lanes"});
        } else {
            objects[name] = unit_fields;
        }
    }
    return objects;
}

void AmsBackendAfc::set_discovered_lanes(const std::vector<std::string>& lane_names,
                                         const std::vector<std::string>& hub_names) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Store discovered lane and hub names (from printer.objects.list)
    // These will be used as a fallback for AFC versions < 1.0.32
    if (!lane_names.empty()) {
        discovered_lane_names_ = lane_names;
        spdlog::debug("[AMS AFC] Set {} discovered lanes", discovered_lane_names_.size());
    }

    if (!hub_names.empty()) {
        hub_names_ = hub_names;
        spdlog::debug("[AMS AFC] Set {} discovered hubs", hub_names_.size());
    }
}

void AmsBackendAfc::set_discovery(const helix::PrinterDiscovery& discovery) {
    firmware_maps_tools_per_print_.store(
        helix::toolchanger_addon::firmware_picks_lanes_at_print(discovery),
        std::memory_order_relaxed);
    set_discovered_lanes(discovery.afc_lane_names(), discovery.afc_hub_names());
    set_discovered_sensors(discovery.filament_sensor_names());
}

void AmsBackendAfc::set_discovered_sensors(const std::vector<std::string>& sensor_names) {
    std::lock_guard<std::mutex> lock(mutex_);

    // AFC creates "filament_switch_sensor virtual_bypass" where the printer has no
    // "filament_switch_sensor bypass" of its own.
    bool has_virtual = false;
    bool has_hardware = false;
    for (const auto& name : sensor_names) {
        if (name == "filament_switch_sensor virtual_bypass") {
            has_virtual = true;
        } else if (name == "filament_switch_sensor bypass") {
            has_hardware = true;
        }
    }

    if (has_virtual) {
        system_info_.has_hardware_bypass_sensor = false;
        spdlog::info("[AMS AFC] Virtual bypass sensor detected");
    } else if (has_hardware) {
        system_info_.has_hardware_bypass_sensor = true;
        spdlog::info("[AMS AFC] Hardware bypass sensor detected");
    }
}

AmsSystemInfo AmsBackendAfc::system_info_locked() const {
    if (!slots_.is_initialized()) {
        return system_info_;
    }

    auto info = slots_.build_system_info(system_info_);

    // The status line names a strand no loaded lane owns. The hub's comes first: AFC refuses
    // every load until the hub is clear.
    if (info.operation_detail.empty() || info.operation_detail == afc_state_detail("Idle")) {
        if (hub_holds_unowned_strand_locked())
            info.operation_detail = kHubStrandDetail;
        else if (toolhead_holds_unowned_strand_locked())
            info.operation_detail = kToolheadStrandDetail;
    }
    // A load AFC runs on its own (TOOL_LOAD from the console or a macro) names its lane only in
    // current_lane until the toolhead holds it: that is the lane the operation works.
    if (info.operation_working_slot < 0 && toolhead_lane_.empty() && !active_load_lane_.empty() &&
        ams_action_is_busy(info.action)) {
        info.operation_working_slot = slots_.index_of(active_load_lane_);
    }
    // An eject started from the console names its lane only in that lane's status. It never heats
    // or touches the toolhead, so like our own it stays off the step bar.
    if (info.operation_working_slot < 0 && ams_action_is_busy(info.action)) {
        for (const auto& [lane, sensors] : lane_sensors_) {
            if (sensors.status == "Ejecting") {
                info.operation_working_slot = slots_.index_of(lane);
                info.hidden_operation = true;
                break;
            }
        }
    }
    // AFC moves the bowden at long_moves_speed (AFC.cfg, default 100 mm/s) over the hub's
    // afc_bowden_length.
    {
        float speed = 100.0f;
        if (afc_config_ && afc_config_->is_loaded())
            speed = afc_config_->parser().get_float("AFC", "long_moves_speed", speed);
        const auto bowden = hub_bowden_length_unlocked(bowden_hub_unlocked(-1));
        if (speed > 0.0f && bowden && *bowden > 0.0f)
            info.bowden_move_ms = static_cast<int>(*bowden / speed * 1000.0f);
    }
    // Each unit with a toolhead sensor carries its reading, for the path to draw.
    const bool head_reads = toolhead_sensor_reads_locked();
    for (auto& unit : info.units)
        unit.toolhead_sensor_triggered = unit.has_toolhead_sensor && head_reads;
    return info;
}

AmsType AmsBackendAfc::get_type() const {
    return AmsType::AFC;
}

SlotInfo* AmsBackendAfc::cached_slot_locked(int slot_index) {
    auto* entry = slots_.get_mut(slot_index);
    return entry ? &entry->info : nullptr;
}

void AmsBackendAfc::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const LaneFirmwareReadings& stated = lane_firmware_readings_[slots_.name_of(slot_index)];
    slot.nozzle_temp_min = stated.nozzle_temp;
    slot.nozzle_temp_max = stated.nozzle_temp;
    slot.bed_temp = stated.bed_temp;
    // A brand or name comes back from AFC's word or the record when either still states it. One
    // only a deleted record stated goes.
    if (!helix::ams::is_lane_id(lane_id(slot_index))) {
        return;
    }
    const auto it = overrides_.find(slot_index);
    helix::ams::clear_lane_only_identity(slot, it == overrides_.end() ? nullptr : &it->second);
}

PathTopology AmsBackendAfc::compute_topology_unlocked() const {
    // AFC mixes hardware in one installation, so the machine has its units' topology only where
    // they agree. Lanes arrive before units: HUB until then.
    if (unit_infos_.empty()) {
        return PathTopology::HUB;
    }
    const PathTopology first = unit_infos_.front().topology;
    for (const auto& ui : unit_infos_) {
        if (ui.topology != first) {
            return PathTopology::MIXED;
        }
    }
    return first;
}

PathTopology AmsBackendAfc::get_topology() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return compute_topology_unlocked();
}

PathTopology AmsBackendAfc::get_unit_topology(int unit_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // unit_infos_ is in AFC JSON order, system_info_.units is alphabetically sorted.
    // Must match by name, not by index.
    if (unit_index >= 0 && unit_index < static_cast<int>(system_info_.units.size())) {
        const auto& unit_name = system_info_.units[unit_index].name;
        for (const auto& ui : unit_infos_) {
            std::string display_name = ui.type + " " + ui.name;
            if (display_name == unit_name) {
                return ui.topology;
            }
        }
        return system_info_.units[unit_index].topology;
    }
    return compute_topology_unlocked();
}

PathSegment AmsBackendAfc::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return compute_filament_segment_unlocked();
}

PathSegment AmsBackendAfc::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    if (slot_index == system_info_.current_slot && system_info_.filament_loaded) {
        return compute_filament_segment_unlocked();
    }

    const auto* entry = slots_.get(slot_index);
    if (!entry) {
        return PathSegment::NONE;
    }

    // A lane an extruder holds is seated at that toolhead, though another extruder is current.
    for (const auto& [ext_name, ext] : extruder_sensors_) {
        if (!ext.lane_loaded.empty() && ext.lane_loaded == entry->backend_name)
            return PathSegment::NOZZLE;
    }

    const auto& sensors = lane_sensors_for(entry->backend_name);

    // The furthest a lane with no reading of its own past the hub can honestly report. Never HUB:
    // loaded_to_hub is latched at prep and reads true on every prepped lane.
    if (sensors.load) {
        return PathSegment::LANE;
    }
    if (sensors.prep) {
        return PathSegment::PREP;
    }

    if (entry->info.status == SlotStatus::AVAILABLE ||
        entry->info.status == SlotStatus::FROM_BUFFER) {
        return PathSegment::SPOOL;
    }

    return PathSegment::NONE;
}

PathSegment AmsBackendAfc::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (error_segment_ != PathSegment::NONE)
        return error_segment_;
    // A strand at the toolhead is marked there; the path's hub band also shows a hub that
    // reads the same strand.
    if (toolhead_holds_unowned_strand_locked())
        return PathSegment::TOOLHEAD;
    if (hub_holds_unowned_strand_locked())
        return PathSegment::HUB;
    return PathSegment::NONE;
}

bool AmsBackendAfc::slot_has_prep_sensor(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= system_info_.total_slots)
        return false;
    return lane_has_prep_switch(unit_infos_, slots_.name_of(slot_index));
}

InsertIdentity AmsBackendAfc::slot_insert_identity(int /*slot_index*/) const {
    return InsertIdentity::NotRead;
}

std::optional<bool> AmsBackendAfc::slot_insert_presence(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const SlotInfo* slot = slot_info_locked(slot_index);
    return slot ? slot_status_reports_filament(slot->status) : std::nullopt;
}

bool AmsBackendAfc::slot_has_load_sensor(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Every AFC lane publishes its `load` sensor
    return slot_index >= 0 && slot_index < system_info_.total_slots;
}

bool AmsBackendAfc::load_sensor_at_hub(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string lane_name = slots_.name_of(slot_index);
    if (lane_name.empty())
        return false;
    // AFC_ACE.py: an ACE unit's lanes have no load switch, and AFC reads `load` as the lane
    // staged at the hub.
    for (const AfcUnitInfo& unit : unit_infos_) {
        if (std::find(unit.lanes.begin(), unit.lanes.end(), lane_name) != unit.lanes.end())
            return is_ace_unit_type(unit.type);
    }
    return false;
}

#if HELIX_HAS_PATH_SENSORS
std::vector<PathSensor> AmsBackendAfc::path_sensors() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PathSensor> out;
    const auto state = [](bool reads) {
        return reads ? PathSensorState::Triggered : PathSensorState::Empty;
    };
    for (int i = 0; i < system_info_.total_slots; ++i) {
        const std::string lane = slots_.name_of(i);
        const auto sensors = lane_sensors_.find(lane);
        if (lane.empty() || sensors == lane_sensors_.end()) {
            continue;
        }
        const AmsUnit* unit = system_info_.unit_for_slot(i);
        PathSensor s;
        s.slot = i;
        s.unit = unit ? unit->unit_index : -1;
        if (lane_has_prep_switch(unit_infos_, lane)) {
            s.id = lane + "_prep";
            s.place = PathSensorPlace::LaneEntry;
            s.state = state(sensors->second.prep);
            out.push_back(s);
        }
        s.id = lane + "_load";
        s.place = PathSensorPlace::LaneExit;
        s.state = state(sensors->second.load);
        out.push_back(s);
    }
    for (const AmsUnit& unit : system_info_.units) {
        if (unit.has_hub_sensor) {
            PathSensor s;
            s.id = "hub@" + std::to_string(unit.unit_index);
            s.place = PathSensorPlace::HubOutput;
            s.unit = unit.unit_index;
            s.state = state(unit.hub_sensor_triggered);
            out.push_back(s);
        }
    }
    // With several heads, each head's sensors are on only its own lanes' routes.
    const bool one_head = extruder_sensors_.size() == 1;
    std::vector<const std::pair<const std::string, AfcExtruderSensors>*> heads;
    for (const auto& entry : extruder_sensors_) {
        heads.push_back(&entry);
    }
    std::sort(heads.begin(), heads.end(),
              [](const auto* a, const auto* b) { return a->first < b->first; });
    for (const auto* entry : heads) {
        const std::string& head = entry->first;
        const AfcExtruderSensors& e = entry->second;
        PathSensor s;
        s.shared_route = one_head;
        if (e.start_sensor_fitted.value_or(false)) {
            s.id = head + "_tool_start";
            s.place = PathSensorPlace::ExtruderEntry;
            s.state = state(e.tool_start);
            out.push_back(s);
        }
        if (e.end_sensor_fitted.value_or(false)) {
            s.id = head + "_tool_end";
            s.place = PathSensorPlace::ToolEnd;
            s.state = state(e.tool_end);
            out.push_back(s);
        }
    }
    return out;
}

AmsError AmsBackendAfc::set_path_sensor_enabled(const std::string& /*id*/, bool /*enabled*/) {
    return AmsErrorHelper::not_supported("sensor enable");
}
#endif // HELIX_HAS_PATH_SENSORS

bool AmsBackendAfc::names_extruder_unlocked(const std::string& lane_extruder,
                                            const std::string& section) const {
    // A lane names its extruder by Klipper name, resolved when its frame arrived;
    // the section's own name stands in until configfile maps it.
    return !lane_extruder.empty() &&
           (section == lane_extruder || klipper_extruder_name_unlocked(section) == lane_extruder);
}

void AmsBackendAfc::refresh_heads_unlocked() {
    heads_.clear();
    for (const auto& section : extruder_names_) {
        const std::string klipper = klipper_extruder_name_unlocked(section);
        if (std::none_of(heads_.begin(), heads_.end(),
                         [&](const AfcHead& h) { return h.klipper == klipper; })) {
            heads_.push_back({section, klipper});
        }
    }
    std::stable_sort(heads_.begin(), heads_.end(), [](const AfcHead& a, const AfcHead& b) {
        const auto na = helix::tool_number_for_extruder(a.klipper);
        const auto nb = helix::tool_number_for_extruder(b.klipper);
        if (na.has_value() != nb.has_value()) {
            return na.has_value();
        }
        return na && *na != *nb ? *na < *nb : a.klipper < b.klipper;
    });
}

std::optional<int> AmsBackendAfc::head_of_lane_unlocked(const SlotInfo* lane) const {
    if (lane == nullptr) {
        return std::nullopt;
    }
    if (heads_.size() <= 1) {
        return 0;
    }
    for (size_t h = 0; h < heads_.size(); ++h) {
        if (names_extruder_unlocked(lane->extruder_name, heads_[h].section)) {
            return static_cast<int>(h);
        }
    }
    return std::nullopt;
}

std::optional<int> AmsBackendAfc::head_of_slot_unlocked(int slot) const {
    const auto* entry = slot < 0 ? nullptr : slots_.get(slot);
    return head_of_lane_unlocked(entry != nullptr ? &entry->info : nullptr);
}

int AmsBackendAfc::filament_head_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::max<int>(1, static_cast<int>(heads_.size()));
}

std::optional<int> AmsBackendAfc::head_for_slot(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return head_of_slot_unlocked(slot);
}

std::optional<int> AmsBackendAfc::head_of_extruder_unlocked(const std::string& extruder) const {
    for (size_t h = 0; h < heads_.size(); ++h) {
        if (names_extruder_unlocked(extruder, heads_[h].section)) {
            return static_cast<int>(h);
        }
    }
    return std::nullopt;
}

std::vector<std::string>
AmsBackendAfc::switch_extruders_locked(const std::string& lane_name) const {
    for (const auto& [name, sw] : switches_) {
        const auto lane = sw.lanes.find(lane_name);
        if (lane == sw.lanes.end()) {
            continue;
        }
        // Uncalibrated, the switch cannot route a load anywhere it does not already go.
        if (!sw.answering || !sw.calibrated) {
            return {};
        }
        std::vector<std::string> extruders{lane->second};
        for (const auto& [letter, extruder] : sw.outlets) {
            if (extruder != lane->second) {
                extruders.push_back(extruder);
            }
        }
        return extruders.size() > 1 ? extruders : std::vector<std::string>{};
    }
    return {};
}

std::vector<int> AmsBackendAfc::load_heads_for_slot(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* entry = slot < 0 ? nullptr : slots_.get(slot);
    if (entry == nullptr) {
        return {};
    }
    std::vector<int> heads;
    for (const auto& extruder : switch_extruders_locked(entry->backend_name)) {
        const auto head = head_of_extruder_unlocked(extruder);
        // An outlet on no head this screen knows offers nothing it could name.
        if (!head) {
            return {};
        }
        heads.push_back(*head);
    }
    return heads;
}

AmsError AmsBackendAfc::set_load_head(int slot, int head) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* entry = slot < 0 ? nullptr : slots_.get(slot);
    if (entry == nullptr) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot, system_info_.total_slots - 1);
    }
    const std::vector<std::string> extruders = switch_extruders_locked(entry->backend_name);
    for (size_t i = 0; i < extruders.size(); ++i) {
        if (head_of_extruder_unlocked(extruders[i]) != head) {
            continue;
        }
        // The first is where the lane loads already.
        if (i == 0) {
            load_extruders_.erase(entry->backend_name);
        } else {
            load_extruders_[entry->backend_name] = extruders[i];
        }
        return AmsErrorHelper::success();
    }
    return AmsErrorHelper::invalid_parameter("head " + std::to_string(head));
}

std::optional<bool> AmsBackendAfc::rfid_scan_ready(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string lane = slots_.name_of(slot);
    const auto it = lane.empty() ? rfid_scan_lanes_.end() : rfid_scan_lanes_.find(lane);
    if (it == rfid_scan_lanes_.end()) {
        return std::nullopt;
    }
    return it->second;
}

AmsError AmsBackendAfc::scan_rfid_tag(int slot) {
    std::string lane;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane = slots_.name_of(slot);
        if (lane.empty() || rfid_scan_lanes_.count(lane) == 0) {
            return AmsErrorHelper::not_supported("RFID scan");
        }
    }
    if (!IMoonrakerAPI::is_safe_gcode_param(lane)) {
        return AmsErrorHelper::invalid_parameter("lane name " + lane);
    }
    spdlog::info("[AMS AFC] Scanning the RFID tag of {}", lane);
    return execute_gcode("AFC_RFID_SCAN LANE=" + lane);
}

std::optional<int> AmsBackendAfc::head_source_slot(int head, const AmsSystemInfo& info) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // AFC's T numbers are tools, not heads, so the lane comes from the head: the one seated in it
    // (lane_loaded), else the only one that feeds it.
    if (head >= 0 && static_cast<size_t>(head) < heads_.size()) {
        const auto seated = extruder_sensors_.find(heads_[static_cast<size_t>(head)].section);
        if (seated != extruder_sensors_.end() && !seated->second.lane_loaded.empty()) {
            const int slot = slots_.index_of(seated->second.lane_loaded);
            if (slot >= 0 && head_of_lane_unlocked(info.get_slot_global(slot)) == head) {
                return slot;
            }
        }
    }
    return only_lane_of_head_unlocked(head, info);
}

std::optional<int> AmsBackendAfc::only_lane_of_head_unlocked(int head,
                                                             const AmsSystemInfo& info) const {
    std::optional<int> only;
    for (int slot = 0; slot < info.total_slots; ++slot) {
        if (head_of_lane_unlocked(info.get_slot_global(slot)) != head) {
            continue;
        }
        if (only) {
            return std::nullopt;
        }
        only = slot;
    }
    return only;
}

std::optional<bool> AmsBackendAfc::head_has_filament(int head) const {
    if (head < 0) {
        return std::nullopt;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (heads_.size() > 1) {
            if (static_cast<size_t>(head) >= heads_.size()) {
                return std::nullopt;
            }
            const std::string& section = heads_[static_cast<size_t>(head)].section;
            const auto it = extruder_sensors_.find(section);
            if (it == extruder_sensors_.end()) {
                return std::nullopt;
            }
            if (!it->second.lane_loaded.empty()) {
                return true;
            }
            // Nothing seated and its only lane empty: nothing can be in the
            // head, whatever its sensor reads.
            const AmsSystemInfo info = slots_.build_system_info(system_info_);
            if (const auto only = only_lane_of_head_unlocked(head, info)) {
                const SlotInfo* lane = info.get_slot_global(*only);
                if (lane != nullptr && lane->status == SlotStatus::EMPTY) {
                    return false;
                }
            }
            if (it->second.tool_start || it->second.tool_end) {
                return true;
            }
            // AFC_extruder.tool_start names the sensor's pin, so the head's own
            // status says whether it is fitted; configfile answers until it does.
            bool fitted = false;
            if (const auto from_status = it->second.sensor_fitted()) {
                fitted = *from_status;
            } else if (const auto from_config =
                           extruder_sensor_fitted_.find(helix::text_io::to_lower(section));
                       from_config != extruder_sensor_fitted_.end()) {
                fitted = from_config->second;
            }
            return fitted ? std::optional<bool>(false) : std::nullopt;
        }
    }
    return AmsBackend::head_has_filament(head);
}

bool AmsBackendAfc::slot_has_filament_at_toolhead(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    const std::string lane_name = slots_.name_of(slot_index);
    if (lane_name.empty()) {
        return false;
    }

    // The extruder sensors say something is at a toolhead; lane_loaded says whose. Unpaired, the
    // reading belongs to no lane.
    for (const auto& [ext_name, sensors] : extruder_sensors_) {
        if (sensors.lane_loaded == lane_name) {
            return sensors.tool_start || sensors.tool_end;
        }
    }
    return false;
}

const AfcExtruderSensors*
AmsBackendAfc::extruder_sensors_for_lane_unlocked(const std::string& lane_name) const {
    // 1. The extruder the lane feeds, by Klipper name; the sensors are keyed by section. Another
    // head's sensors say nothing about this lane.
    const auto* entry = lane_name.empty() ? nullptr : slots_.find_by_name(lane_name);
    if (entry != nullptr && !entry->info.extruder_name.empty()) {
        for (const auto& [section, sensors] : extruder_sensors_) {
            if (names_extruder_unlocked(entry->info.extruder_name, section)) {
                return &sensors;
            }
        }
        return nullptr;
    }
    // 2. No lane to go by (bypass, nothing current): the head on the carriage
    //    is the one the filament path runs through.
    if (system_info_.mount_state == MountState::MOUNTED && system_info_.mounted_tool >= 0) {
        const auto it = extruder_sensors_.find(
            afc_extruder_section_for_tool_unlocked(system_info_.mounted_tool));
        if (it != extruder_sensors_.end()) {
            return &it->second;
        }
    }
    // 3. A machine with one head has only one answer.
    if (num_extruders_ <= 1 && extruder_sensors_.size() == 1) {
        return &extruder_sensors_.begin()->second;
    }
    // Several heads and none attributable: a parked head's filament says
    // nothing about this path.
    return nullptr;
}

PathSegment AmsBackendAfc::compute_filament_segment_unlocked() const {
    // The furthest point the sensors see: tool_end is NOZZLE, tool_start TOOLHEAD, the hub OUTPUT,
    // load LANE, prep PREP. Never HUB: a lane's loaded_to_hub is latched at prep.

    // Check toolhead sensors first (furthest along path). Each extruder has its
    // own pair, so the current lane is judged by the head it feeds.
    const std::string current_lane = !current_lane_name_.empty()
                                         ? current_lane_name_
                                         : slots_.name_of(system_info_.current_slot);
    const AfcExtruderSensors* head = extruder_sensors_for_lane_unlocked(current_lane);
    const bool tool_end = head != nullptr && head->tool_end;
    const bool tool_start = head != nullptr && head->tool_start;
    if (tool_end) {
        return PathSegment::NOZZLE;
    }

    if (tool_start) {
        return PathSegment::TOOLHEAD;
    }

    for (const auto& [name, triggered] : hub_sensors_) {
        if (triggered) {
            return PathSegment::OUTPUT;
        }
    }

    // Check per-lane sensors for the current lane
    // If no current lane is set, check all lanes for any activity
    int lane_to_check = -1;
    if (!current_lane_name_.empty()) {
        lane_to_check = slots_.index_of(current_lane_name_);
    }

    if (lane_to_check >= 0) {
        const auto* entry = slots_.get(lane_to_check);
        if (entry) {
            const auto& sensors = lane_sensors_for(current_lane_name_);

            if (sensors.load) {
                return PathSegment::LANE;
            }

            if (sensors.prep) {
                return PathSegment::PREP;
            }
        }
    }

    for (int i = 0; i < slots_.slot_count(); ++i) {
        const auto* entry = slots_.get(i);
        if (!entry)
            continue;
        const auto& sensors = lane_sensors_for(slots_.name_of(i));

        if (sensors.load) {
            return PathSegment::LANE;
        }

        if (sensors.prep) {
            return PathSegment::PREP;
        }
    }

    // No sensors triggered - filament either at spool or absent
    // If we know filament is loaded somewhere, assume SPOOL
    if (system_info_.filament_loaded || system_info_.current_slot >= 0) {
        return PathSegment::SPOOL;
    }

    return PathSegment::NONE;
}

AfcLaneSensors& AmsBackendAfc::lane_sensors_for(const std::string& lane_name) {
    return lane_sensors_[lane_name];
}

const AfcLaneSensors& AmsBackendAfc::lane_sensors_for(const std::string& lane_name) const {
    static const AfcLaneSensors kUnobserved;
    auto it = lane_sensors_.find(lane_name);
    return it != lane_sensors_.end() ? it->second : kUnobserved;
}

} // namespace helix
