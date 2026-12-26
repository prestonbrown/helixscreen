// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_afc.h"

#include "ace_slot_parse.h"
#include "action_prompt_manager.h"
#include "afc_defaults.h"
#include "ams_bypass_policy.h"
#include "ams_device_action_value.h"
#include "ams_fault_event.h"
#include "ams_status_json.h"
#include "config.h"
#include "core/error_reporting.h"
#include "core/observer_factory.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "dryer_request.h"
#include "error_wording.h"
#include "fault_path_position.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "gcode_help.h"
#include "gcode_response_lines.h"
#include "humidity_sensor_types.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "system/afc_message_dedup.h"
#include "toolchanger_addon.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace helix {

namespace {

/// "<what was happening> (timed out)" in the current language.
std::string timed_out_line(const std::string& what) {
    return std::string(lv_tr(what.c_str())) + lv_tr(" (timed out)");
}

/// Whether an AFC.units type token names a unit AFC_ACE.py drives ("ACE", "ACE2").
bool is_ace_unit_type(const std::string& type) {
    return type.rfind("ACE", 0) == 0;
}

/// Why the bowden length cannot be set yet. Translated where it is shown.
constexpr const char* kBowdenUnknownReason = TR_NOOP("Waiting for the hub's bowden length");

/// What an AFC unit type differs in from AFC's defaults. A type with no row has none.
struct AfcUnitTypeRow {
    const char* type; ///< AFC.units' type token
    /// UNIT_CALIBRATION and the lane, bowden and TD-1 calibrations only answer that the
    /// unit has none.
    bool refuses_calibration;
    /// The unit prints its lanes 1 to N, as its lane names count them.
    bool lanes_count_from_one;
    /// Its lanes have no espooler motor, so AFC registers no AFC_RESET_MOTOR_TIME.
    bool no_lane_motor_timer;
    /// Its lanes have no prep switch (AFC_lane.py's ONLY_LOAD_TYPES): a lane's runout is
    /// raised from its load switch, in the same sentence a prep runout uses.
    bool no_prep_switch;
    /// A jog (LANE_MOVE) turns the lane's drive and the lane has a load sensor, so a
    /// strand pushed in by hand can be fed to it. OpenAMS's lane_move moves nothing
    /// (AFC_OpenAMS.py) and an ACE lane has no load sensor (AFC_ACE.py).
    bool hand_feedable;
};

constexpr AfcUnitTypeRow kAfcUnitTypeRows[] = {
    // Elegoo CANVAS (COSMOS's AFC_canvas.py): CALIBRATION_UNSUPPORTED; its lanes are
    // CANVAS_1..4 under labels 1-4 on its front, each driven by a DC motor, not an espooler.
    // canvas.cfg gives each lane `prep: !canvas:FILAMENT0`, so it keeps its prep switch.
    {"canvas", true, true, true, false, false},    {"HTLF", false, false, false, true, true},
    {"Claymore", false, false, false, true, true}, {"OpenAMS", false, false, false, true, false},
    {"ACE", false, false, false, true, false},     {"ACE2", false, false, false, true, false},
};

const AfcUnitTypeRow* afc_unit_type_row(const std::string& type) {
    for (const auto& row : kAfcUnitTypeRows) {
        if (type == row.type) {
            return &row;
        }
    }
    return nullptr;
}

/// Whether @p lane sits in a unit whose lanes have a prep switch. A lane no unit lists has one.
bool lane_has_prep_switch(const std::vector<AfcUnitInfo>& units, const std::string& lane) {
    for (const AfcUnitInfo& unit : units) {
        if (std::find(unit.lanes.begin(), unit.lanes.end(), lane) != unit.lanes.end()) {
            const AfcUnitTypeRow* row = afc_unit_type_row(unit.type);
            return !(row && row->no_prep_switch);
        }
    }
    return true;
}

/// Whether every unit in @p units is a type whose row says @p field.
bool every_unit_type(const std::vector<AfcUnitInfo>& units, bool AfcUnitTypeRow::*field) {
    return !units.empty() && std::all_of(units.begin(), units.end(), [field](const AfcUnitInfo& u) {
        const AfcUnitTypeRow* row = afc_unit_type_row(u.type);
        return row && row->*field;
    });
}

// Extract trailing numeric suffix from a string (e.g., "lane12" → 12, "Turtle_1" → 1).
// Returns INT_MAX if no digits found, so non-numeric names sort last.
int trailing_number(const std::string& s) {
    auto pos = s.find_last_not_of("0123456789");
    if (pos == std::string::npos || pos == s.size() - 1)
        return INT_MAX;
    // An out-of-int-range suffix sorts last, same as a non-numeric name.
    return helix::text_io::parse_leading<int>(s.substr(pos + 1)).value_or(INT_MAX);
}

// Natural sort by trailing number, then lexicographic tiebreak.
// "lane2" < "lane10", "Turtle_1" < "Turtle_2" < "Turtle_10"
bool natural_less(const std::string& a, const std::string& b) {
    int na = trailing_number(a);
    int nb = trailing_number(b);
    if (na != nb)
        return na < nb;
    return a < b;
}

// Split a firmware state token into sentence-case words:
//   "ToolSwap"        → "Tool swap"
//   "SOME_LOUD_STATE" → "Some loud state"
//   "purging_bucket"  → "Purging bucket"
//
// Used as the display fallback for states we have no translation for. AFC emits
// camelCase state values (v1.2.0), and those must never reach the screen raw:
// text that is not a catalog key reaches the UI unchanged.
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
        // camelCase boundary: an uppercase letter that either follows a
        // lowercase/digit ("ToolSwap") or begins a word after an acronym run
        // ("HUBLoading" → "HUB loading").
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

// Display text for AFC's known state vocabulary, keyed by normalized token so a
// rewording (AFC's "Tool swap" → "ToolSwap") keeps its translation. A known
// state returns its untranslated catalog key, which AmsState translates at
// display time so the label follows a language switch. Unknown states fall back
// to humanize_state(): untranslated, but readable.
/// The status line while a hub holds a strand no loaded lane accounts for.
constexpr const char* kHubStrandDetail =
    TR_NOOP("Filament is in the hub with no lane loaded. Clear the hub to load.");
/// The status line while the toolhead sensor reads filament no loaded lane owns.
constexpr const char* kToolheadStrandDetail =
    TR_NOOP("Filament is at the toolhead with no lane loaded.");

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

} // namespace

// Construction / Destruction

AmsBackendAfc::AmsBackendAfc(IMoonrakerAPI* api, IMoonrakerClient* client)
    : AmsSubscriptionBackend(api, client) {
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

    // Seed the error dedup with the last error text a previous session
    // surfaced. AFC latches printer.AFC.message across our restarts, so an
    // unseeded dedup treats the latched text as new and re-toasts it at
    // every connect.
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
    // COSMOS's canvas.cfg deletes the printer's stock runout switch and motion sensor, and the
    // CANVAS watches for runout itself, so saved settings for an absent one are not missing
    // hardware.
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
    // Per-extruder toolhead sensors are <extruder>_tool_start, <extruder>_tool_end.
    // A `pin_tool_start: virtual` one is a software switch whose ENABLE sets AFC's
    // toolhead load state, so it must never be offered as a plain runout toggle.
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
    // Version is informational only (see apply_afc_version_response) — nothing
    // below depends on the result, so this does not need to complete first.
    // Private namespace: lane_data belongs to AFC's own plugin (it deletes that
    // whole namespace on every boot), so HelixScreen keeps only what AFC
    // cannot hold in its own.
    open_lane_record_store("afc", kOverrideNamespace);
    watch_print_lifecycle();

    detect_afc_version();
    detect_afc_commands();

    // If we have discovered lanes (from PrinterCapabilities), initialize them now.
    // This provides immediate lane data for every AFC version. query_lane_data()
    // may later supplement it with colors/materials/spool IDs from the database.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!discovered_lane_names_.empty() && !slots_.is_initialized()) {
            spdlog::info("[AMS AFC] Initializing {} lanes from discovery",
                         discovered_lane_names_.size());
            initialize_slots(discovered_lane_names_);
        }
    }

    // Always attempt the lane_data query. There is no reliable capability flag to
    // gate on: AFC's `lane_data_enabled` reports whether Moonraker has the (now
    // unused) [lane_data] section, NOT whether the database namespace holds data —
    // send_lane_data() writes to the database unconditionally. A live BoxTurtle
    // can report lane_data_enabled=false with a fully populated namespace (seen
    // 2026-07-26).
    // Attempting and adapting is the only correct detection: a missing namespace
    // just errors, and the probe is silent.
    query_lane_data();

    // AFC indexes toolheads by th_extruder_name, which no get_status() carries.
    // configfile.settings is the only published source, so fetch it once here;
    // apply_extruder_object() falls back to the section name until it lands.
    query_afc_configfile_topology();

    // Note: With the early hardware discovery callback architecture, this backend is
    // created and started BEFORE printer.objects.subscribe is called. The notification
    // handler registered above will naturally receive the initial state when the
    // subscription response arrives. No explicit query_initial_state() needed.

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
    // next_lane names the incoming lane of a toolchange and changes only inside one,
    // so it must be listed to reach pending_target_slot after the first snapshot.
    // "current_map" (AFC virtual tools) names which of a multi-tool lane's
    // T-commands is active. Older AFC does not publish it and Moonraker omits
    // what an object does not have, so asking for it is safe against every
    // version.
    //
    // A field list is all Moonraker delivers after the first snapshot, so every
    // key parse_afc_stepper() reads must be here or it updates only at startup.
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
    // Every key parse_buffer() reads except fps_value: the buffer meter draws smoothed_fps
    // against set_point, and the raw fps_value that feeds it changes as often with nothing
    // showing it. The rest change only on a buffer switch or a fault-timer edge.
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
    // plus an ACE's dryer and climate and a CFS unit's lane tags.
    static const json unit_fields = afc::unit_object_fields();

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

    // Detect hardware vs virtual bypass from Klipper object names.
    // AFC creates "filament_switch_sensor virtual_bypass" when no hardware sensor is configured,
    // or uses the existing "filament_switch_sensor bypass" when hardware is present.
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
    // If neither found, keep the default (true — assumes hardware)
}

// stop(), release_subscriptions(), is_running() provided by AmsSubscriptionBackend

// Event System

// set_event_callback() and emit_event() provided by AmsSubscriptionBackend

// State Queries

void AmsBackendAfc::refresh_translated_texts() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (timed_out_what_.empty() || system_info_.action != AmsAction::ERROR ||
        system_info_.operation_detail != timed_out_detail_) {
        return;
    }
    timed_out_detail_ = timed_out_line(timed_out_what_);
    system_info_.operation_detail = timed_out_detail_;
}

AmsSystemInfo AmsBackendAfc::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // Check for stuck operations on every UI poll, not just on status updates.
    // The sidebar's stall watchdog polls this whenever the action is non-IDLE,
    // which is the only clock AFC has left when the printer goes silent
    // mid-operation (network drop, Klipper shutdown). Must run BEFORE the
    // uninitialized-registry early return below or that path skips it.
    const_cast<AmsBackendAfc*>(this)->check_action_timeout();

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
    // An eject AFC runs on its own (LANE_UNLOAD from the console) names its lane only in that
    // lane's status: that is the lane the operation works, not the one in the toolhead. It is
    // the same lane eject the eject queue runs, so it is hidden from the step bar the same way:
    // AFC reports it as an unload, but it never heats or touches the toolhead.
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

AmsError AmsBackendAfc::clear_message_queue() {
    // AFC keeps a persistent message_queue + error_state that won't clear until
    // AFC_CLEAR_MESSAGE is sent. Without this the error dialog reappears
    // immediately because AFC keeps reporting ERROR (#497). Fire-and-forget: a
    // failure here is non-fatal (the command may not be supported on older AFC).
    spdlog::debug("[AMS AFC] Clearing AFC message queue");
    return execute_gcode("AFC_CLEAR_MESSAGE");
}

AmsError AmsBackendAfc::clear_fault(int slot_index) {
    // AFC has no per-lane fault clear; both commands are system-scoped.
    (void)slot_index;
    std::vector<std::string> errored_lanes;

    // Drop any queued LANE_UNLOAD requests, exactly as cancel() does. Clearing a
    // fault means the user wants to stop, not to chain through a pile of pending
    // ejects afterwards. eject_in_flight_ is deliberately NOT cleared — the
    // in-flight LANE_UNLOAD's completion callback still fires and clears it once
    // it sees the empty queue.
    {
        std::lock_guard<std::mutex> lock(eject_queue_mutex_);
        if (!pending_eject_lanes_.empty()) {
            spdlog::info("[AMS AFC] Clear fault: discarding {} queued LANE_UNLOAD request(s)",
                         pending_eject_lanes_.size());
            pending_eject_lanes_.clear();
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Arm the drain. printer.AFC.message is a FIFO head — one clear pops one
        // entry, so a second queued error would otherwise stay on screen and look
        // exactly like the Reset having done nothing. The drain runs until the
        // queue reports empty; kMessageDrainMaxClears is only the runaway guard.
        message_drain_budget_ = kMessageDrainMaxClears;
        message_drain_pending_ = false;
        // Bound the arm in wall-clock time. If the queue was already empty, no
        // later delta will carry `message` at all, so the empty-message disarm
        // below never fires and the budget would otherwise persist indefinitely.
        message_drain_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);

        // Drop the stuck-action latch: the user dismissed the error, so AFC's
        // own state string drives the action again. If AFC is genuinely still
        // stuck the clock restarts from here and re-fires after a full budget,
        // which is bounded and correct.
        if (timed_out_state_.has_value()) {
            spdlog::debug("[AMS AFC] Clear fault: releasing stuck-action latch on '{}'",
                          *timed_out_state_);
            timed_out_state_.reset();
            timed_out_detail_.clear();
            timed_out_what_.clear();
        }
        action_start_time_ = std::chrono::steady_clock::now();

        for (int i = 0; i < slots_.slot_count(); ++i) {
            const auto* entry = slots_.get(i);
            if (entry && entry->info.error.has_value()) {
                errored_lanes.push_back(slots_.name_of(i));
            }
        }
    }

    // Deliberately does NOT route through cancel(): cancel() returns early when
    // the action is IDLE, which is the common case for a queued message — AFC
    // keeps printer.AFC.message populated long after current_state returns to
    // Idle, and AFC_RESET does not touch it.
    spdlog::info("[AMS AFC] Clearing fault (draining message queue, max {} clears)",
                 kMessageDrainMaxClears);
    // execute_gcode_notify, matching cancel(): the user pressed a button, so a
    // failed RESET_FAILURE must surface rather than being logged silently.
    // RESET_FAILURE leaves every lane's status alone, so the lane errors it
    // clears are retired once AFC accepts it.
    auto token = lifetime_.token();
    AmsError failure_reset = execute_gcode_notify(
        "RESET_FAILURE", lv_tr("AFC failure reset complete"), lv_tr("AFC failure reset failed"),
        [this, token, errored_lanes]() {
            token.defer("AmsBackendAfc::fault_cleared",
                        [this, errored_lanes]() { acknowledge_lane_errors(errored_lanes); });
        });
    AmsError message_clear = clear_message_queue();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (message_drain_budget_ > 0) {
            --message_drain_budget_;
        }
    }
    return failure_reset.success() ? message_clear : failure_reset;
}

void AmsBackendAfc::maybe_drain_message_queue() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!message_drain_pending_ || message_drain_budget_ <= 0) {
            return;
        }
        // This is the ONLY place a stale arm is retired — apply_afc_state()'s
        // re-arm has no expiry check of its own. It cannot: an arm goes stale
        // precisely when the queue was already empty at clear_fault() time, and
        // AFC then omits the unchanged `message` key forever, so the
        // empty-message disarm there never runs. The firing decision therefore
        // has to be made here, against the wall clock, or a months-old arm would
        // pop the user's next unrelated error.
        if (std::chrono::steady_clock::now() > message_drain_deadline_) {
            message_drain_budget_ = 0;
            message_drain_pending_ = false;
            return;
        }
        message_drain_pending_ = false;
        --message_drain_budget_;
        if (message_drain_budget_ == 0) {
            // Last permitted clear. If the queue is still non-empty after it,
            // whatever the user sees next is residue we gave up on and this is
            // the only trace of why — apply_afc_state() stops re-arming once
            // the budget is spent, so nothing downstream records it.
            spdlog::warn("[AMS AFC] Message drain reached its {}-clear cap; sending the "
                         "last clear and stopping",
                         kMessageDrainMaxClears);
        }
    }

    spdlog::debug("[AMS AFC] Draining next queued message");
    clear_message_queue();
}

SlotInfo* AmsBackendAfc::cached_slot_locked(int slot_index) {
    auto* entry = slots_.get_mut(slot_index);
    return entry ? &entry->info : nullptr;
}

void AmsBackendAfc::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    // Brand and filament name come back from AFC's firmware observation or the
    // extras record when either still states them; overrides_ is refilled on
    // every read, so a field only a since-deleted record stated is cleared.
    // A backend with no lane id has no lane model to restate them from, and
    // apply_resolved() lays nothing back, so its struct is left as parsed.
    if (!helix::ams::is_lane_id(lane_id(slot_index))) {
        return;
    }
    const auto it = overrides_.find(slot_index);
    helix::ams::clear_lane_only_identity(slot, it == overrides_.end() ? nullptr : &it->second);
}

// get_current_action(), get_current_tool(), get_current_slot(), is_filament_loaded()
// provided by AmsSubscriptionBackend

PathTopology AmsBackendAfc::compute_topology_unlocked() const {
    // AFC mixes hardware within one installation, so the system-wide answer is
    // its units' only where they agree. HUB when the roster is empty: unit
    // objects carry the lane/extruder membership topology is inferred from, and
    // lane-only frames arrive before them.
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

    // Check sensors from furthest to nearest. PathSegment::HUB is deliberately
    // unreachable here: AFC's per-lane loaded_to_hub is latched at prep and
    // never updated, so it cannot distinguish "at hub" from "prepped once" —
    // it read true on every prepped lane while the shared hub sensor read
    // clear. There is no per-slot hub sensor to fall back on for a non-active
    // slot, so below load/prep is the furthest this can honestly report.
    if (sensors.load) {
        return PathSegment::LANE;
    }
    if (sensors.prep) {
        return PathSegment::PREP;
    }

    // Check slot status - if available, assume filament at spool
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

std::optional<int> AmsBackendAfc::head_source_slot(int head, const AmsSystemInfo& info) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // AFC's T numbers are virtual tools, not heads, so the lane comes from the
    // head itself: the lane seated in it (AFC_extruder.lane_loaded), else the
    // only lane that feeds it. Several unseated lanes leave the choice per lane.
    // Lanes are read from the caller's snapshot, as the rest of its head view is.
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

    // The extruder sensors say something is at a toolhead; lane_loaded says
    // whose. Without that pairing the trip is unattributable, and the base
    // contract is explicit that an unknown signal reads false rather than being
    // fabricated onto a lane. Scanning the map rather than indexing by tool
    // number keeps this right when a lane feeds a non-default extruder.
    for (const auto& [ext_name, sensors] : extruder_sensors_) {
        if (sensors.lane_loaded == lane_name) {
            return sensors.tool_start || sensors.tool_end;
        }
    }
    return false;
}

std::vector<helix::RecoveryAction> AmsBackendAfc::build_recovery_actions() const {
    // Caller holds mutex_.
    return recovery_actions_for_lane(current_lane_name_);
}

std::vector<helix::RecoveryAction>
AmsBackendAfc::recovery_actions_for_lane(const std::string& lane) const {
    // Caller holds mutex_.
    std::vector<helix::RecoveryAction> actions;

    // Resume after the user clears the jam (always offered). Resuming a paused
    // print extrudes on the next move, so it needs the hotend up.
    actions.push_back({lv_tr("Resume"), "RESUME", "afc::resume", "primary",
                       /*needs_hot_nozzle=*/true});

    const AfcExtruderSensors* head = extruder_sensors_for_lane_unlocked(lane);
    const bool toolhead_loaded =
        (head != nullptr && (head->tool_start || head->tool_end)) || system_info_.filament_loaded;
    if (toolhead_loaded) {
        // Unload from the toolhead before any eject is possible.
        // Retracts filament back out through the melt zone — cold, it snaps or
        // leaves the plug behind.
        actions.push_back({lv_tr("Unload"), "TOOL_UNLOAD", "afc::tool_unload", "",
                           /*needs_hot_nozzle=*/true});
    } else if (!lane.empty()) {
        // Empty toolhead but a lane is selected — eject that lane. Lane to spool
        // only; the filament never reaches the nozzle, so no heat is required.
        actions.push_back({lv_tr("Eject"), "LANE_UNLOAD LANE=" + lane, "afc::lane_unload", ""});
    }

    // Reset/re-prep all lanes (last resort). Re-prep runs the lane motors up to
    // the hub, not through the toolhead.
    actions.push_back({lv_tr("Recover"), "AFC_RESET", "afc::reset", "danger"});
    return actions;
}

namespace {

/// AFC.py TOOL_LOAD's refusal when the hub sensor reads filament, after the lane name.
constexpr const char* kHubNotClearText = "Hub not clear when trying to load";

/// AFC lane status words that place a lane's filament out on the shared path, past
/// its own lane (AFC_lane.py AFCLaneState).
bool status_on_shared_path(const std::string& status) {
    return status == "Tooled" || status == "Tool Loaded" || status == "Tool Loading" ||
           status == "Tool Unloading" || status == "HUB Loading";
}

bool is_direct_route(const std::string& hub) {
    return hub.empty() || hub == "direct" || hub == "direct_load";
}

} // namespace

int AmsBackendAfc::hub_lane_blocking_locked(const std::string& loading_lane) const {
    // Caller holds mutex_.
    const auto route = lane_hub_routing_.find(loading_lane);
    if (route == lane_hub_routing_.end() || is_direct_route(route->second)) {
        return -1;
    }
    std::vector<std::string> others;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const std::string name = slots_.name_of(i);
        const auto r = lane_hub_routing_.find(name);
        if (name != loading_lane && r != lane_hub_routing_.end() && r->second == route->second) {
            others.push_back(name);
        }
    }
    // Live status first: the lane AFC holds in the toolhead, or whose status word
    // puts it on the shared path. Two such lanes contradict each other.
    std::vector<std::string> live;
    for (const auto& lane : others) {
        const auto sensors = lane_sensors_.find(lane);
        const bool on_path =
            lane == toolhead_lane_ ||
            (sensors != lane_sensors_.end() && status_on_shared_path(sensors->second.status));
        if (on_path) {
            live.push_back(lane);
        }
    }
    if (live.size() > 1) {
        return -1;
    }
    if (live.size() == 1) {
        return slots_.index_of(live.front());
    }
    // Nothing live says: the lane the toolhead last let go of, which a toolchange
    // unloads back through the hub. Any load that finishes clears it.
    if (std::find(others.begin(), others.end(), previous_toolhead_lane_) != others.end()) {
        return slots_.index_of(previous_toolhead_lane_);
    }
    return -1;
}

std::optional<helix::ErrorEvent>
AmsBackendAfc::hub_blocked_event_locked(const std::string& detail) const {
    // Caller holds mutex_.
    if (!helix::text_io::contains_ignore_case(detail, kHubNotClearText)) {
        return std::nullopt;
    }
    const std::string loading = lane_named_by_locked(detail);
    const int loading_slot = slots_.index_of(loading);
    if (loading_slot < 0) {
        return std::nullopt;
    }
    const int hub_slot = hub_lane_blocking_locked(loading);
    const std::string hub_lane = hub_slot >= 0 ? slots_.name_of(hub_slot) : std::string{};

    const std::string body =
        hub_slot >= 0
            ? fmt::format(
                  fmt::runtime(lv_tr("{} couldn't load: {}'s filament is still in the hub.")),
                  loading, hub_lane)
            : fmt::format(fmt::runtime(lv_tr("{} couldn't load: filament is still in the hub.")),
                          loading);

    std::vector<helix::RecoveryAction> actions;
    // AFC's own instruction for this fault: load the lane with its tool macro, then
    // resume. The load is its own step: a load AFC fails it reports and pauses on
    // without raising, so a RESUME sent behind it would resume with nothing loaded.
    // The presenter offers Resume once the status shows the lane loaded. The load
    // pushes filament to the nozzle, so it needs the hotend up.
    const int tool = slots_.tool_for_slot(loading_slot);
    helix::RecoveryAction load;
    load.label = tool >= 0 ? fmt::format(fmt::runtime(lv_tr("Load T{}")), tool)
                           : fmt::format(fmt::runtime(lv_tr("Load {}")), loading);
    // HEAD_LABEL_OK: AFC's T<n> is the lane's own load macro (its map), as AFC's text names it
    load.gcode = tool >= 0 ? "T" + std::to_string(tool) : "CHANGE_TOOL LANE=" + loading;
    load.log_tag = "afc::load_lane";
    load.style = "primary";
    load.needs_hot_nozzle = true;
    load.requires_paused = true;
    load.waits_for_clear_hub = true;
    load.resume_after_load_lane = loading_slot;
    actions.push_back(std::move(load));
    if (hub_slot >= 0) {
        // Lane to spool only: no heat.
        actions.push_back({fmt::format(fmt::runtime(lv_tr("Eject {}")), hub_lane),
                           "LANE_UNLOAD LANE=" + hub_lane, "afc::lane_unload", ""});
    }
    actions.push_back({lv_tr("Recover"), "AFC_RESET", "afc::reset", "danger"});

    helix::ErrorEvent e = helix::make_ams_fault_event(
        helix::ErrorSource::AFC, lv_tr("Filament System Error"), body, std::move(actions));
    e.raw_detail = detail;
    e.hub_blocked = helix::HubBlockedLoad{
        loading_slot, hub_slot, hub_lane,
        fmt::format(fmt::runtime(lv_tr("The hub is clear. {} can load now.")), loading)};
    return e;
}

std::optional<helix::ErrorEvent> AmsBackendAfc::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fault_event_locked(std::string(), current_lane_name_);
}

std::optional<helix::ErrorEvent>
AmsBackendAfc::current_error_with_cause(const std::string& cause) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string lane = current_lane_name_;
    if (lane.empty()) {
        lane = lane_named_by_locked(cause);
    }
    return fault_event_locked(cause, lane);
}

std::optional<helix::ErrorEvent> AmsBackendAfc::fault_event_locked(const std::string& cause,
                                                                   const std::string& lane) const {
    // error_state_ is the exact condition that produced the AmsAction::ERROR
    // edge the bridge fired on. Upstream's AFC_error.py set_error_state() is the
    // ONLY writer of afc.error_state, and it assigns current_state = State.ERROR
    // on the very next line, so the two cannot diverge — "Error" reaching
    // ams_action_from_string() and error_state_ being true are the same event.
    //
    // The stuck-action latch (apply_action_timeout_latch_locked) also drives the
    // action to ERROR without AFC ever setting error_state. Returning nullopt
    // there is deliberate: that fault is ours, not AFC's, and it keeps its
    // existing last-resort toast rather than claiming a recovery set for a
    // condition the firmware does not agree is an error.
    if (!error_state_) {
        return std::nullopt;
    }

    if (auto hub_blocked = hub_blocked_event_locked(
            !cause.empty()
                ? cause
                : (last_message_type_ == "error" ? last_seen_message_ : std::string{}))) {
        return hub_blocked;
    }

    helix::ErrorEvent e =
        helix::make_ams_fault_event(helix::ErrorSource::AFC, lv_tr("Filament System Error"),
                                    /*detail=*/"", recovery_actions_for_lane(lane));
    if (!cause.empty()) {
        e.detail = cause;
        return e;
    }

    // AFC.message is a FIFO *peek* (_get_message(clear=False)) that
    // RESET_FAILURE does not pop, so it can still hold the text of an
    // already-resolved fault. Only trust it while AFC itself still types the
    // queued message as an error; otherwise fall back to the action mapping's
    // detail, which at minimum names what was being attempted.
    if (last_message_type_ == "error" && !last_seen_message_.empty()) {
        e.detail = last_seen_message_;
    } else if (!system_info_.operation_detail.empty() &&
               system_info_.operation_detail != last_seen_message_) {
        // operation_detail is only a useful fallback when it describes the
        // OPERATION. apply_afc_state overwrites it with the queued message text
        // for any message type, so without this inequality the branch above
        // would reject a warning-typed message and this one would hand the same
        // string straight back.
        e.detail = lv_tr(system_info_.operation_detail.c_str());
    } else {
        e.detail = lv_tr("The filament system reported an error");
    }

    return e;
}

std::optional<helix::ErrorEvent>
AmsBackendAfc::classify_error(const std::string& raw_line,
                              const helix::ClassifyContext& ctx) const {
    // Only `!!` emergency lines are candidates.
    if (!helix::is_bang_line(raw_line)) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    std::string detail = helix::strip_bang_prefix(raw_line);

    // 1) Toolhead jam / break (handle_toolhead_runout signature).
    const bool is_jam = helix::text_io::contains_ignore_case(detail, "tool_end") &&
                        (helix::text_io::contains_ignore_case(detail, "jam") ||
                         helix::text_io::contains_ignore_case(detail, "break") ||
                         helix::text_io::contains_ignore_case(detail, "runout detected"));
    if (is_jam) {
        return helix::make_ams_fault_event(helix::ErrorSource::AFC, lv_tr("Toolhead jam"), detail,
                                           build_recovery_actions());
    }

    // 2) A load the hub refused, during a print: its own wording and actions.
    if (ctx.is_paused) {
        if (auto hub_blocked = hub_blocked_event_locked(detail)) {
            return hub_blocked;
        }
    }

    // 3) Catch-all: any pausing !! while AFC is in an error state.
    if (ctx.is_paused && error_state_) {
        return helix::make_ams_fault_event(helix::ErrorSource::AFC, lv_tr("Filament System Error"),
                                           detail, build_recovery_actions());
    }

    // 4) Not an AFC-owned fault — let the generic classifier handle it.
    return std::nullopt;
}

std::vector<AmsBackend::ToolchangePhase>
AmsBackendAfc::toolchange_phase_template(StepOperationType op) const {
    // Mirrors AFC's real CHANGE_TOOL, which is TOOL_UNLOAD(old) then
    // TOOL_LOAD(new). The purge-to-bucket, kick and wipe all live in
    // do_poop_kick_wipe(), which TOOL_LOAD calls only AFTER load_sequence()
    // succeeds — the poop purges the old colour out THROUGH the newly fed
    // filament, so it cannot precede the feed. Verified against upstream
    // v1.1.0 and v1.2.0.
    //
    // AFC has exactly one purge (the poop macro, `poop_cmd`) and one wipe
    // (`wipe_cmd`/AFC_BRUSH), so there is no "Purge" distinct from the poop and
    // no "Clean nozzle" distinct from the brush.
    //
    // The wipe runs TWICE, straddling the kick. Upstream order is
    // poop -> wipe -> kick -> wipe, unchanged across both releases:
    // AFC.py do_poop_kick_wipe() v1.2.0:1390-1413, and the same sequence inline
    // in TOOL_LOAD at v1.1.0:1417-1440. All four macros narrate at the shipped
    // default `variable_verbose: 1` (config/AFC_Macro_Vars.cfg:17), so the
    // router sees poop, brush, kick, brush.
    //
    // The phases are therefore ordered by FIRST occurrence — poop, brush, kick —
    // not by the order a naive reading of the macro names suggests. Listing kick
    // before brush makes the published index run 4 -> 6 -> 5 -> 6 on every stock
    // toolchange: the bar jumps to "Brush nozzle", snaps back to "Kick away",
    // then forward again. The bar has no notion of a repeated step, so the
    // trailing wipe re-reports the brush phase; AmsState::set_narration_phase()
    // latches the high-water index and swallows it.
    //
    // The unload's cut and tip steps follow AFC's unload_sequence(): do_tool_cut_tip_form() runs
    // the toolhead cut (tool_cut) and then tip forming (form_tip), each when its flag is on, both
    // before the retract out of the toolhead. No step shows for a flag that is off or not yet
    // known. A hub cut, after the retract, has no step: AFC narrates nothing for it, so it could
    // never light.
    // The purge, brush and kick steps follow the [AFC] poop, wipe and kick flags the same way:
    // AFC runs each macro only when its flag is on. Until AFC.cfg has loaded all three show.
    TipConfig tip;
    ServiceStepConfig service;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tip = unload_tip_steps_locked();
        if (service_step_config_)
            service = *service_step_config_;
    }
    const auto with_service_steps = [service](std::vector<ToolchangePhase> phases) {
        const auto drop = [&phases](const char* id) {
            phases.erase(std::remove_if(phases.begin(), phases.end(),
                                        [id](const ToolchangePhase& p) { return p.id == id; }),
                         phases.end());
        };
        if (!service.poop)
            drop("poop");
        if (!service.wipe)
            drop("brush");
        if (!service.kick)
            drop("kick");
        return phases;
    };
    const auto with_tip = [tip](std::vector<ToolchangePhase> phases) {
        const auto unload = std::find_if(phases.begin(), phases.end(),
                                         [](const ToolchangePhase& p) { return p.id == "unload"; });
        if (unload == phases.end())
            return phases;
        std::vector<ToolchangePhase> before;
        if (tip.tool_cut)
            before.push_back({"cut", "Cut tip", true});
        if (tip.form_tip)
            before.push_back({"form_tip", "Form tip", true});
        phases.insert(unload, before.begin(), before.end());
        return phases;
    };
    switch (op) {
    case StepOperationType::LOAD_SWAP:
        return with_tip(with_service_steps({
            {"heat", "Heat nozzle", false},
            {"unload", "Unload filament", false},
            {"feed", "Feed filament", false},
            {"poop", "Purge to bucket", true},
            {"brush", "Brush nozzle", true},
            {"kick", "Kick away", true},
            {"load", "Load complete", false},
        }));
    case StepOperationType::LOAD_FRESH:
        return with_service_steps({
            {"heat", "Heat nozzle", false},
            {"feed", "Feed filament", false},
            {"poop", "Purge to bucket", true},
            {"brush", "Brush nozzle", true},
            {"kick", "Kick away", true},
            {"load", "Load complete", false},
        });
    case StepOperationType::UNLOAD:
        return with_tip({
            {"heat", "Heat nozzle", false},
            {"unload", "Retract filament", false},
        });
    }
    return {};
}

std::optional<std::string>
AmsBackendAfc::match_narration_phase(const std::string& narration) const {
    if (narration.empty())
        return std::nullopt;

    // Normalize to lowercase words joined by single spaces. Punctuation and
    // separator style then stop mattering, so "AFC_Brush: Clean Nozzle",
    // "AFC Brush - Clean nozzle" and "[AFC_Brush] Clean Nozzle!" all match the
    // same needle. This matcher IS the step-bar model and upstream owns the
    // wording, so it has to tolerate rewording that keeps the same words.
    std::string s;
    s.reserve(narration.size());
    for (unsigned char c : narration) {
        if (std::isalnum(c) != 0) {
            s.push_back(static_cast<char>(std::tolower(c)));
        } else if (!s.empty() && s.back() != ' ') {
            s.push_back(' ');
        }
    }
    while (!s.empty() && s.back() == ' ')
        s.pop_back();
    if (s.empty())
        return std::nullopt;

    auto has = [&](const char* needle) { return s.find(needle) != std::string::npos; };
    // Order matters: more specific phrases first.
    if (has("is now loaded in toolhead") || has("load complete") || has("loaded in toolhead"))
        return "load";
    // Must precede the "feed" needles below: AFC announces the old lane coming
    // out as "Unloading lane1", and normalized "unloading lane1" CONTAINS the
    // substring "loading lane" — checked later it would resolve to feed and the
    // bar would skip forward over the unload.
    if (has("unload"))
        return "unload";
    // AFC_BRUSH is the only wipe. It emits "AFC_Brush: Clean Nozzle" at the
    // default variable_verbose=1 and "AFC_Brush: Move to Brush." only at
    // verbose>1, so both spellings must land on the same phase or the step never
    // lights on a stock install.
    if (has("clean nozzle") || has("cleaning nozzle") || has("brush"))
        return "brush";
    // The poop macro IS the purge; it says "Starting poop" at verbose 1 and
    // "Move To Purge Location" at verbose>1. One phase, both spellings.
    if (has("purg") || has("poop"))
        return "poop";
    if (has("kick"))
        return "kick";
    // Every AFC_Cut line is part of the cut, "Performing Quick Tip Form" included, so this
    // precedes the tip-forming needle.
    if (s.rfind("afc cut ", 0) == 0)
        return "cut";
    // AFC_form_tip.py prefixes every step "AFC-TIP-FORM:", its retraction step included, so
    // this precedes the retract needle.
    if (has("tip form"))
        return "form_tip";
    // Before the retract needle: AFC_Cut says "Retract Filament for Cut", which
    // is part of the cut, not the old filament coming out of the toolhead.
    if (has("cut"))
        return "cut";
    if (has("retract")) // UNLOAD ends on this step; keep it reachable (#1046)
        return "unload";
    if (has("to hub") || has("feed") || has("loading lane"))
        return "feed";
    if (has("heat"))
        return "heat";
    return std::nullopt;
}

namespace {

/// Lowercase the line and split it on whitespace. Punctuation stays attached, so
/// AFC's `t:0` and `lane3` each stay a single token and the token COUNT is a
/// usable anchor.
std::vector<std::string> split_lower_words(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (unsigned char c : line) {
        if (std::isspace(c) != 0) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

} // namespace

std::optional<std::string>
AmsBackendAfc::match_bare_narration_phase(const std::string& line) const {
    // Unlike match_narration_phase(), this runs on the printer's OPEN console —
    // M105 reports, `echo:` chatter and the gcode filename all land here, and the
    // filename is user-controlled. So each shape below is anchored on fixed words
    // AND on position/count; nothing is a free substring test. `File opened:
    // haircut.gcode` must not read as a Cut-tip step.
    //
    // Shapes are verbatim from AFC's own logger calls, captured in
    // tests/unit/test_afc_fixture_contract.cpp, captured from a live BoxTurtle:
    //
    //   Loading lane3                          -> feed
    //   Unloading lane1                        -> cut, form_tip or unload (unload_first_phase())
    //   AFC-TIP-FORM: <step>                   -> form_tip
    //   AFC-TIP-FORM: Done                     -> unload
    //   lane3 is now loaded in toolhead t:0    -> load
    //   Lane lane1 unload done t:0             -> unload
    //   Setting extruder temperature to 220.0 and waiting for extruder to reach temperature
    //                                          -> heat
    //
    // TOOL_UNLOAD names the lane before it cuts or forms the tip, and tip
    // forming reports its own Done, so the lane line lights the first of those
    // steps and Done moves the bar to the retract.
    //
    // TOOL_LOAD and TOOL_UNLOAD name the lane BEFORE _check_extruder_temp()
    // heats for it, so on a cold nozzle "Loading lane0" is followed by the heat
    // wait. AmsState holds the bar on heat through that wait and returns it to
    // the lane's phase once the nozzle is hot. Only the waiting form is a heat:
    // a lowered target is set without one.
    //
    // Deliberately NOT mapped, because the step template has no phase for them:
    // `Tool Change - lane1 -> lane3`, `Total change time: t:0`, and the #1183
    // no-op `lane1 already loaded` — the last of which must especially not read
    // as a completed load.
    const std::vector<std::string> t = split_lower_words(line);
    if (t.size() < 2)
        return std::nullopt;

    // Exactly the verb plus the lane name. AFC emits `'Loading ' + lane.name`,
    // so any trailing words mean this is somebody else's line.
    if (t.size() == 2) {
        if (t[0] == "loading")
            return "feed";
        if (t[0] == "unloading")
            return unload_first_phase();
    }

    // AFC_form_tip.tip_form() prefixes every step, its cooldown wait and its
    // re-heat included; "Done" ends it and TOOL_UNLOAD retracts next.
    if (t[0] == "afc-tip-form:")
        return t.size() == 2 && t[1] == "done" ? "unload" : "form_tip";

    // Five fixed words in fixed positions after the lane name. The trailing
    // `t:<n>` is optional so pre-toolchanger AFC builds still match.
    if (t.size() >= 6 && t[1] == "is" && t[2] == "now" && t[3] == "loaded" && t[4] == "in" &&
        t[5] == "toolhead")
        return "load";

    if (t.size() >= 4 && t[0] == "lane" && t[2] == "unload" && t[3] == "done")
        return "unload";

    static const std::vector<std::string> kHeatWaitTail = {
        "and", "waiting", "for", "extruder", "to", "reach", "temperature"};
    if (t.size() == 5 + kHeatWaitTail.size() && t[0] == "setting" && t[1] == "extruder" &&
        t[2] == "temperature" && t[3] == "to" &&
        std::equal(kHeatWaitTail.begin(), kHeatWaitTail.end(), t.begin() + 5))
        return std::string(kHeatPhaseId);

    return std::nullopt;
}

std::optional<int> AmsBackendAfc::narrated_heat_target_deci(const std::string& line) const {
    if (match_bare_narration_phase(line) != std::optional<std::string>(kHeatPhaseId))
        return std::nullopt;
    // "Setting extruder temperature to <T> and waiting ...": T is the fifth word.
    const std::vector<std::string> t = split_lower_words(line);
    const auto celsius = helix::text_io::parse_double(t[4]);
    if (!celsius || *celsius <= 0)
        return std::nullopt;
    return static_cast<int>(*celsius * 10.0 + 0.5);
}

std::optional<StepOperationType> AmsBackendAfc::firmware_step_operation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Before v1.2.0 AFC leaves next_lane naming the lane CHANGE_TOOL loaded, so
    // unloading that very lane is a TOOL_UNLOAD of its own.
    const bool stale_next_lane =
        system_info_.action == AmsAction::UNLOADING && next_lane_ == toolhead_lane_;
    if (toolchange_in_progress_ && !stale_next_lane)
        return StepOperationType::LOAD_SWAP;
    switch (system_info_.action) {
    case AmsAction::UNLOADING:
        return StepOperationType::UNLOAD;
    case AmsAction::LOADING:
        return StepOperationType::LOAD_FRESH;
    default:
        return std::nullopt;
    }
}

std::string AmsBackendAfc::unload_first_phase() const {
    // TOOL_UNLOAD names the lane, then cuts, then forms the tip, then retracts. A step after
    // the cut cannot light first: the bar only advances, so it would swallow the cut's own
    // lines. AFC_Cut prints no line when the cut ends, so the cut step holds until the next
    // step's own line (tip forming, or the unload's end).
    std::lock_guard<std::mutex> lock(mutex_);
    const TipConfig tip = unload_tip_steps_locked();
    if (tip.tool_cut)
        return "cut";
    if (tip.form_tip)
        return "form_tip";
    return "unload";
}

bool AmsBackendAfc::is_narration_drift_candidate(const std::string& line) const {
    const std::string s = helix::text_io::to_lower(line);

    // Every AFC narration line either names the system (`AFC_Cut:`, `AFC_Brush:`)
    // or names a lane. Looser than the matchers on purpose: the hint exists to
    // catch upstream REWORDING, which by definition no matcher recognizes. A
    // false positive costs one deduped debug line.
    if (s.find("afc") == std::string::npos && s.find("lane") == std::string::npos)
        return false;

    // ...minus the lines AFC emits every toolchange that have no phase by design.
    // Without this the log would report them as drift forever.
    static constexpr const char* kKnownPhaseless[] = {
        "tool change",
        "toolchange",
        "already loaded",
        "total change time",
        "rotation distance reset",
    };
    for (const char* known : kKnownPhaseless) {
        if (s.find(known) != std::string::npos)
            return false;
    }
    return true;
}

bool AmsBackendAfc::idle_for_strand_fault_locked() const {
    // The same print check as the unclaimed-toolhead prompt: a job holding the machine owns
    // the path, and its own faults speak for it.
    const bool printing =
        api_ && job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
    return !printing && !error_state_ && !bypass_active_ &&
           system_info_.action == AmsAction::IDLE && !system_info_.hidden_operation;
}

bool AmsBackendAfc::toolhead_holds_unowned_strand_locked() const {
    return idle_for_strand_fault_locked() && toolhead_filament_unaccounted_locked();
}

std::string AmsBackendAfc::stranded_hub_locked() const {
    if (!idle_for_strand_fault_locked()) {
        return {};
    }
    auto seated = [this](const std::string& lane) {
        if (lane == toolhead_lane_)
            return true;
        for (const auto& [ext_name, ext] : extruder_sensors_) {
            if (ext.lane_loaded == lane)
                return true;
        }
        return false;
    };
    for (const auto& [hub, triggered] : hub_sensors_) {
        if (!triggered)
            continue;
        // Only a hub a lane loads through: a direct lane's routing names no hub.
        bool routed = false;
        bool owned = false;
        for (const auto& [lane, lane_hub] : lane_hub_routing_) {
            if (lane_hub != hub)
                continue;
            routed = true;
            owned = owned || seated(lane);
        }
        if (routed && !owned)
            return hub;
    }
    return {};
}

bool AmsBackendAfc::track_hub_strand_locked() {
    if (stranded_hub_locked().empty()) {
        hub_strand_since_.reset();
        return false;
    }
    if (hub_strand_since_)
        return false;
    hub_strand_since_ = std::chrono::steady_clock::now();
    return true;
}

void AmsBackendAfc::watch_print_lifecycle() {
    if (!api_ || !lv_is_initialized())
        return;
    auto& print = api_->printer_state().print_state();
    print_lifecycle_observer_ = helix::ui::observe_print_lifecycle(
        print.get_print_lifecycle_subject(), this,
        [](AmsBackendAfc* self, PrintState) { self->on_print_lifecycle_changed(); },
        print.get_static_subjects_lifetime());
}

void AmsBackendAfc::on_print_lifecycle_changed() {
    bool arm = false;
#if HELIX_HAS_AMS_STATISTICS
    bool print_ended = false;
#endif
    {
        std::lock_guard<std::mutex> lock(mutex_);
        arm = track_hub_strand_locked();
#if HELIX_HAS_AMS_STATISTICS
        const bool active =
            api_ && job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
        print_ended = job_was_active_ && !active;
        job_was_active_ = active;
#endif
    }
    if (arm)
        arm_hub_strand_timer();
#if HELIX_HAS_AMS_STATISTICS
    // A print's toolchanges and cuts are in afc_stats once it ends.
    if (print_ended)
        refresh_statistics();
#endif
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::arm_hub_strand_timer() {
    auto tok = lifetime_.token();
    tok.defer("AmsBackendAfc::arm_hub_strand_timer", [this]() {
        if (!lv_is_initialized())
            return;
        // A touch past the hold, so the read that follows sees it elapsed.
        hub_strand_timer_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                auto* self = static_cast<AmsBackendAfc*>(lv_timer_get_user_data(timer));
                self->hub_strand_timer_.reset();
                self->emit_event(EVENT_STATE_CHANGED);
            },
            static_cast<uint32_t>(kHubStrandHold.count() + 100), this));
        lv_timer_set_repeat_count(hub_strand_timer_.get(), 1);
    });
}

std::optional<std::chrono::steady_clock::time_point>
AmsBackendAfc::prep_staging_ends_locked(const std::string& lane_name) const {
    const auto sensors = lane_sensors_.find(lane_name);
    if (sensors == lane_sensors_.end())
        return std::nullopt;
    const AfcLaneSensors& s = sensors->second;
    int slot = -1;
    // An ACE says what it does itself.
    if (ace_slot_of_locked(lane_name, slot) || !s.prep || s.load || s.status == "Error" ||
        !s.prep_since)
        return std::nullopt;
    return *s.prep_since + kPrepStagingWindow;
}

void AmsBackendAfc::arm_prep_staging_timer_locked() {
    const auto now = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> next;
    for (const auto& [lane, sensors] : lane_sensors_) {
        const auto ends = prep_staging_ends_locked(lane);
        if (ends && *ends > now && (!next || *ends < *next))
            next = ends;
    }
    if (!next)
        return;
    // A touch past the window, so the refresh that follows sees it elapsed.
    const auto delay =
        std::chrono::duration_cast<std::chrono::milliseconds>(*next - now).count() + 100;
    auto tok = lifetime_.token();
    tok.defer("AmsBackendAfc::arm_prep_staging_timer", [this, delay]() {
        if (!lv_is_initialized())
            return;
        prep_staging_timer_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                auto* self = static_cast<AmsBackendAfc*>(lv_timer_get_user_data(timer));
                self->prep_staging_timer_.reset();
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    changed = self->refresh_lane_motion_locked();
                    // Another lane's window may still be open.
                    self->arm_prep_staging_timer_locked();
                }
                if (changed)
                    self->emit_event(EVENT_STATE_CHANGED);
            },
            static_cast<uint32_t>(delay), this));
        lv_timer_set_repeat_count(prep_staging_timer_.get(), 1);
    });
}

bool AmsBackendAfc::hub_holds_unowned_strand_locked() const {
    // Held, not a flash: filament crossing the sensor on insertion or a settle must not raise it.
    return !stranded_hub_locked().empty() && hub_strand_since_ &&
           std::chrono::steady_clock::now() - *hub_strand_since_ >= kHubStrandHold;
}

const AfcExtruderSensors*
AmsBackendAfc::extruder_sensors_for_lane_unlocked(const std::string& lane_name) const {
    // 1. The extruder the lane feeds. The lane names it by Klipper name; the
    //    sensors are keyed by AFC_extruder section, which resolves to that name.
    //    A lane that names a head reads that head or nothing: another head's
    //    sensors say nothing about it.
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
    // Must be called with mutex_ held!
    // Returns the furthest point filament has reached based on sensor states.
    //
    // Sensor progression (AFC hub topology):
    //   SPOOL → PREP → LANE → HUB → OUTPUT → TOOLHEAD → NOZZLE
    //
    // Mapping from sensors:
    //   tool_end_sensor   → NOZZLE (filament at nozzle tip)
    //   tool_start_sensor → TOOLHEAD (filament entered toolhead)
    //   hub_sensor        → OUTPUT (filament past hub, heading to toolhead)
    //   load              → LANE (filament in lane between prep and hub)
    //   prep              → PREP (filament at prep sensor, past spool)
    //   (no sensors)      → NONE or SPOOL depending on context
    //
    // PathSegment::HUB is deliberately unreachable here. AFC's per-lane
    // loaded_to_hub is latched at prep and never updated, so it cannot
    // distinguish "at hub" from "prepped once"; the hub sensor already covers
    // the real transition as OUTPUT. HUB stays in the enum for Happy Hare.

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

    // Check hub sensors (any hub triggered means filament past hub)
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

// Moonraker Status Update Handling

void AmsBackendAfc::handle_status(const nlohmann::json& params) {
    bool state_changed = false;
    bool arm_strand_hold = false;
    std::string deferred_error_event; // Collect error event to emit outside lock

    // Read the whole frame before taking mutex_; only applying it needs the lock.
    const afc::StatusFrame frame = afc::parse_status_frame(params);

    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Track whether apply_afc_state set current_slot from current_load/current_lane.
        // When set, the reconciliation block must not overwrite it (tool changers have
        // ALL lanes loaded, so scanning for first loaded lane picks the wrong one).
        bool current_slot_set_by_afc_state = false;

        // Distinct from the flag above, which is true whichever WAY the AFC object
        // spoke — a named current_load sets it too. This one means specifically
        // "AFC said nothing is at the toolhead", and only apply_mount_state()
        // consults it. Both are per-frame locals on purpose: a value that latches
        // never moves again (#1229), and a variable reborn every frame cannot
        // latch.
        bool afc_stated_unloaded = false;

        if (frame.afc) {
            apply_afc_state(*frame.afc, deferred_error_event, current_slot_set_by_afc_state,
                            afc_stated_unloaded);
            state_changed = true;
        }

        // Legacy: also check for lowercase "afc" (older AFC versions)
        if (frame.afc_legacy) {
            apply_afc_state(*frame.afc_legacy, deferred_error_event, current_slot_set_by_afc_state,
                            afc_stated_unloaded);
            state_changed = true;
        }

        // Learn which prefix this firmware publishes lanes under, then fire the
        // one-shot feature probe. The probe CANNOT read a status frame: the
        // subscription is field-scoped (afc_stepper_fields in
        // moonraker_discovery_sequence.cpp) and does not request
        // filament_name/multi_color_hexes/initial_weight, so those keys never
        // arrive here on any AFC version. Reading such a frame reports "legacy" on a
        // v1.2.0 BoxTurtle. Only an explicit unscoped
        // printer.objects.query returns the whole lane object.
        if (!feature_level_checked_ && lane_object_prefix_.empty() && frame.first_lane_key) {
            const std::string& k = *frame.first_lane_key;
            lane_object_prefix_ = k.rfind("AFC_stepper ", 0) == 0 ? "AFC_stepper " : "AFC_lane ";
            probe_feature_level(k);
        }

        // Parse AFC_stepper lane objects for sensor states
        // Keys like "AFC_stepper lane1", "AFC_stepper lane2", etc.
        bool lanes_updated = false;
        for (int i = 0; i < slots_.slot_count(); ++i) {
            std::string lane_name = slots_.name_of(i);
            if (auto it = frame.stepper_lanes.find(lane_name); it != frame.stepper_lanes.end()) {
                apply_lane_status(i, lane_name, it->second);
                state_changed = true;
                lanes_updated = true;
            }
        }

        // Parse AFC_lane objects (OpenAMS lanes use this prefix instead of AFC_stepper)
        // Same schema as AFC_stepper
        for (int i = 0; i < slots_.slot_count(); ++i) {
            std::string lane_name = slots_.name_of(i);
            if (auto it = frame.lane_lanes.find(lane_name); it != frame.lane_lanes.end()) {
                apply_lane_status(i, lane_name, it->second);
                state_changed = true;
                lanes_updated = true;
            }
        }

        // This frame's lanes stated their own spools under the mapping it set up,
        // which is the moment a parked lane_data payload exists to wait for.
        if (lanes_updated && !firmware_mapped_lanes_.empty() && !lane_data_parking_closed_) {
            lane_data_parking_closed_ = true;
            pending_tool_lane_data_.reset();
        }

        // After processing lane updates, reconcile filament_loaded from the slot
        // statuses. Unconditional: no AFC version publishes a filament_loaded
        // key on the AFC object (AFC.py get_status, v1.1.0 and v1.2.0:2531-2564),
        // so the per-lane scan is the only authority there has ever been.
        if (lanes_updated && slots_.is_initialized()) {
            bool any_loaded = false;
            int loaded_slot = -1;
            for (int i = 0; i < slots_.slot_count(); ++i) {
                const auto* entry = slots_.get(i);
                if (entry && entry->info.status == SlotStatus::LOADED) {
                    any_loaded = true;
                    loaded_slot = i;
                    break;
                }
            }
            // A machine with a carriage seats every lane in its own head, so the
            // first LOADED lane says nothing about which head is mounted:
            // apply_mount_state() alone decides current_slot and filament_loaded.
            const bool carriage_machine = num_extruders_ > 1 || carriage_can_be_empty_;
            if (!carriage_machine) {
                system_info_.filament_loaded = any_loaded;
                // Only set current_slot as fallback when AFC state didn't provide
                // an authoritative value.
                if (!current_slot_set_by_afc_state) {
                    const int scanned = any_loaded ? loaded_slot : -1;
                    if (scanned != system_info_.current_slot) {
                        spdlog::debug("[AMS AFC] Reconciliation: current_slot={} (from lane scan, "
                                      "was {})",
                                      scanned, system_info_.current_slot);
                    }
                    system_info_.current_slot = scanned;
                }
            }
        }

        // Parse AFC_hub objects for hub sensor state
        // Keys like "AFC_hub Turtle_1"
        for (const auto& hub_name : hub_names_) {
            if (auto it = frame.hubs.find(hub_name); it != frame.hubs.end()) {
                apply_hub(hub_name, it->second);
                state_changed = true;
            }
        }

        if (apply_oams_environment(frame.environment)) {
            state_changed = true;
        }

        // Parse AFC_extruder for toolhead sensors (multi-extruder support)
        // Track the slot BEFORE extruder parsing so we can detect if an active
        // tool's lane_loaded updated current_slot (more authoritative than the
        // default tool_to_slot_map used by reconciliation below).
        int slot_before_extruder = system_info_.current_slot;
        // The toolchanger block below runs after the extruders, so this frame's
        // swap state is read from the frame itself. "error" says nothing about a
        // swap, so the previous reading stands.
        const bool swap_in_flight = frame.toolchanger && !frame.toolchanger->status.empty() &&
                                            frame.toolchanger->status != "error"
                                        ? frame.toolchanger->status == "changing"
                                        : system_info_.mount_state == MountState::CHANGING;
        bool extruder_set_active_slot = false;
        if (!extruder_names_.empty()) {
            for (const auto& ext_name : extruder_names_) {
                if (auto it = frame.extruders.find(ext_name); it != frame.extruders.end()) {
                    apply_extruder_object(ext_name, swap_in_flight, it->second);
                    state_changed = true;
                }
            }
        } else {
            // Backward compat: single extruder fallback
            if (auto it = frame.extruders.find("extruder"); it != frame.extruders.end()) {
                apply_extruder_object("extruder", swap_in_flight, it->second);
                state_changed = true;
            }
        }
        // If an active tool's extruder updated current_slot, don't let
        // reconciliation override it with the default tool_to_slot_map
        if (system_info_.current_slot != slot_before_extruder && system_info_.current_tool >= 0) {
            extruder_set_active_slot = true;
        }

        // Parse unit-level Klipper objects (AFC_BoxTurtle, AFC_OpenAMS, AFC_vivid).
        // These build the multi-unit layout (apply_unit_object →
        // rebuild_unit_map_from_klipper → reorganize_slots), so they MUST run before
        // anything that resolves a lane to a unit. Parsing buffers first resolves
        // every buffer in the first frame against the synthetic single unit
        // initialize_slots() creates, and a five-unit rig puts all five buffers
        // on unit 0.
        for (auto& unit_info : unit_infos_) {
            if (auto it = frame.units.find(unit_info.klipper_key); it != frame.units.end()) {
                apply_unit_object(unit_info, it->second);
                if (it->second.ace) {
                    apply_ace_unit(unit_info, *it->second.ace);
                }
                if (it->second.cfs_lane_tags) {
                    for (const auto& [lane, tag] : *it->second.cfs_lane_tags) {
                        if (tag) {
                            cfs_lane_tags_[lane] = *tag;
                        } else {
                            cfs_lane_tags_.erase(lane);
                        }
                    }
                }
                state_changed = true;
            }
        }

        // A unit's topology also depends on its lanes' hub routing and the
        // printer's extruder count, and AFC does not re-send a unit object when
        // either changes.
        if (unit_topology_stale_) {
            unit_topology_stale_ = false;
            refresh_all_unit_topologies();
            state_changed = true;
        }

        // Parse AFC_buffer objects for buffer health and fault data
        for (const auto& buf_name : buffer_names_) {
            if (auto it = frame.buffers.find(buf_name); it != frame.buffers.end()) {
                apply_buffer(buf_name, it->second);
                state_changed = true;
            }
        }

        // Parse toolchanger.tool_number from Klipper status updates.
        // In mixed toolchanger + AFC systems, when a print starts and the
        // slicer sends a tool command (e.g. T0), Klipper updates
        // toolchanger.tool_number before AFC firmware sends its own update.
        // Without this, current_tool stays stale and the reconciliation
        // block below picks the wrong slot.
        if (frame.toolchanger) {
            const afc::ToolchangerDelta& tc = *frame.toolchanger;
            if (tc.tool_number) {
                int tool_num = *tc.tool_number;
                if (tool_num != system_info_.current_tool) {
                    spdlog::debug("[AMS AFC] Toolchanger tool_number update: T{} (was T{})",
                                  tool_num, system_info_.current_tool);
                    system_info_.current_tool = tool_num;
                    state_changed = true;
                }
            }

            // Record what is on the carriage as a fact. The derivation that acts
            // on it runs once, after every parser has had its say (#1229).
            // `status` gates the read: mid-change Klipper sets tool_number to the
            // incoming tool before it is physically picked up, so a raw read
            // would report MOUNTED during the swap.
            const MountState previous_mount = system_info_.mount_state;
            if (!tc.status.empty()) {
                toolchanger_error_ = tc.status == "error";
            }
            // Only "changing" is a swap in flight. "uninitialized" and "initializing"
            // follow every Klipper restart with the carriage in whatever state it
            // was left, so they read the carriage like "ready" does. "error" says
            // nothing about what is mounted, so the previous reading stands.
            if (tc.status == "changing") {
                system_info_.mount_state = MountState::CHANGING;
                system_info_.mounted_tool = -1;
            } else if (tc.status == "error") {
                // keep mount_state and mounted_tool as they were
            } else if (system_info_.current_tool >= 0) {
                system_info_.mount_state = MountState::MOUNTED;
                system_info_.mounted_tool = system_info_.current_tool;
            } else {
                system_info_.mount_state = MountState::NONE;
                system_info_.mounted_tool = -1;
            }

            if (system_info_.mount_state != previous_mount) {
                spdlog::debug("[AMS AFC] Mount state: {} -> {} (tool T{})",
                              mount_state_to_string(previous_mount),
                              mount_state_to_string(system_info_.mount_state),
                              system_info_.mounted_tool);
                state_changed = true;
            }
        }

        // Tool changer reconciliation: when we have a live tool-to-slot
        // mapping and an active tool, the tool authoritatively determines
        // current_slot. During tool swaps current_load may briefly go null
        // while current_tool already reflects the new tool.
        // Skip if AFC_extruder already set the slot for the active tool —
        // lane_loaded is more authoritative than the tool-to-slot map.
        // Uses the registry's live mapping (updated from lane "map" fields).
        // current_tool is the outgoing tool until the swap lands, so no pass
        // during one.
        if (!extruder_set_active_slot && !current_slot_set_by_afc_state &&
            system_info_.mount_state != MountState::CHANGING && slots_.is_initialized() &&
            system_info_.current_tool >= 0) {
            int tool = system_info_.current_tool;
            int slot = slots_.slot_for_tool(tool);
            if (slot >= 0 && slot < slots_.slot_count()) {
                if (system_info_.current_slot != slot) {
                    spdlog::debug("[AMS AFC] Tool changer reconciliation: T{} -> slot {} "
                                  "(was {})",
                                  tool, slot, system_info_.current_slot);
                }
                system_info_.current_slot = slot;
                system_info_.filament_loaded = true;
            }
        }

        // The lane scans above answer for lanes only, so they read an engaged
        // bypass as an empty toolhead.
        apply_bypass_to_system_info();
        // Filament the unit moves on its own reads from this frame's lanes and units together.
        lanes_seen_ = lanes_seen_ || slots_.slot_count() > 0;
        if (refresh_lane_motion_locked()) {
            state_changed = true;
        }

        // Single authority for machines that have a carriage. Runs last, so it
        // overrides whatever the individual parsers negotiated among themselves
        // (#1229). No-op on every backend without a toolchanger.
        apply_mount_state(extruder_set_active_slot, afc_stated_unloaded);
        refresh_carriage_can_be_empty_locked();
        arm_strand_hold = track_hub_strand_locked();

        // Backstop for a frame that never terminates the operation. Runs with
        // mutex_ held; the emit happens below, outside it. A flip to ERROR is
        // itself a state change worth publishing even on a frame that touched
        // nothing else.
        const AmsAction action_before_timeout = system_info_.action;
        check_action_timeout();
        if (system_info_.action != action_before_timeout) {
            state_changed = true;
        }
    }

    if (arm_strand_hold) {
        arm_hub_strand_timer();
    }

    // Emit events OUTSIDE the lock to avoid deadlock with callbacks
    if (!deferred_error_event.empty()) {
        emit_event(kEventError, deferred_error_event);
    }

    // Pop the next queued AFC message if a clear_fault() drain is in flight.
    // Must be outside the lock — clear_message_queue() sends gcode.
    maybe_drain_message_queue();

    if (state_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendAfc::apply_state_string(const std::string& raw, const char* source) {
    bool recognized = true;
    system_info_.action = ams_action_from_string(raw, &recognized);
    system_info_.operation_detail = afc_state_detail(raw);
    // Keys the stuck-action latch. Deliberately the raw wire token, not the
    // humanized detail: two different states can share a display label.
    last_raw_state_ = raw;

    // AFC reporting anything busy means it has taken the operation over, so its
    // own state machine owns completion from here and the pending macro ack must
    // keep its hands off — forcing IDLE underneath a live 67s toolchange would
    // truncate it. A re-echoed "Idle" is deliberately NOT taking over: that is
    // exactly the no-op this mechanism exists to catch (#1183), so it leaves the
    // pending dispatch alone. (The ack's own value guard makes that case a
    // no-op anyway, since the frame already produced the IDLE transition the UI
    // needed.)
    if (pending_dispatch_action_.has_value() && system_info_.action != AmsAction::IDLE) {
        spdlog::debug("[AMS AFC] AFC took over the dispatched operation ({} from {} '{}')",
                      ams_action_to_string(system_info_.action), source, raw);
        pending_dispatch_action_.reset();
    }

    if (!recognized && !raw.empty() && unknown_state_warned_.insert(raw).second) {
        // Schema drift: AFC reported a state outside our known vocabulary. The
        // fuzzy fallback picked an action, but the mapping is a guess and the
        // detail text is machine-humanized rather than translated. Logged once
        // per distinct string so a rename shows up in logs instead of silently
        // reading as IDLE.
        spdlog::warn("[AMS AFC] Unrecognized {} '{}' — mapped to {} by fallback. AFC may have "
                     "reworded its state vocabulary; update ams_action_from_string().",
                     source, raw, ams_action_to_string(system_info_.action));
    }

    spdlog::trace("[AMS AFC] {}: {} ({} -> '{}')", source,
                  ams_action_to_string(system_info_.action), raw, system_info_.operation_detail);
}

void AmsBackendAfc::apply_toolchange_hold_locked(AmsAction action_at_frame_start,
                                                 const std::string& detail_at_frame_start) {
    if (error_state_) {
        // The change is over: AFC's CHANGE_TOOL returns on an error, and one
        // older than v1.2.0 leaves next_lane set behind it.
        toolchange_in_progress_ = false;
    }

    const bool afc_reports_idle = ams_action_from_string(last_raw_state_) == AmsAction::IDLE;
    if (!afc_reports_idle) {
        // AFC's own busy state drives the action again.
        toolchange_hold_.reset();
        return;
    }

    if (!toolchange_in_progress_) {
        if (toolchange_hold_.has_value()) {
            release_toolchange_hold_locked();
        }
        return;
    }

    if (!toolchange_hold_.has_value()) {
        const AmsAction a = action_at_frame_start;
        if (a == AmsAction::IDLE || a == AmsAction::ERROR || a == AmsAction::PAUSED) {
            return;
        }
        toolchange_hold_ = a;
        toolchange_hold_detail_ = detail_at_frame_start;
        toolchange_hold_since_ = std::chrono::steady_clock::now();
        spdlog::debug("[AMS AFC] Idle mid toolchange: holding {}", ams_action_to_string(a));
    }

    system_info_.action = *toolchange_hold_;
    // A message arriving with the Idle is newer than the held detail; only the
    // Idle's own label is replaced.
    if (system_info_.operation_detail == afc_state_detail(last_raw_state_)) {
        system_info_.operation_detail = toolchange_hold_detail_;
    }
}

void AmsBackendAfc::apply_load_target_locked() {
    // AFC reports the lane in the toolhead, which during a lane change is the outgoing one;
    // next_lane names the incoming one for the whole change, including a T-change from gcode.
    if (toolchange_in_progress_ && system_info_.next_slot >= 0 &&
        ams_action_is_busy(system_info_.action)) {
        system_info_.pending_target_slot = system_info_.next_slot;
    } else if (system_info_.action == AmsAction::IDLE || system_info_.action == AmsAction::ERROR) {
        system_info_.pending_target_slot = -1;
    }
}

void AmsBackendAfc::release_toolchange_hold_locked() {
    spdlog::debug("[AMS AFC] Toolchange hold on {} released",
                  ams_action_to_string(*toolchange_hold_));
    toolchange_hold_.reset();
    toolchange_hold_detail_.clear();
    system_info_.action = AmsAction::IDLE;
    system_info_.pending_target_slot = -1;
    system_info_.operation_detail = afc_state_detail(last_raw_state_);
}

void AmsBackendAfc::apply_action_timeout_latch_locked() {
    if (!timed_out_state_.has_value()) {
        return;
    }

    if (*timed_out_state_ != last_raw_state_) {
        // AFC moved on to a genuinely different state: the stuck operation
        // resolved, or something replaced it. Stop overriding and let the
        // firmware drive the action again.
        spdlog::info("[AMS AFC] Stuck-action latch released: '{}' -> '{}'", *timed_out_state_,
                     last_raw_state_);
        timed_out_state_.reset();
        timed_out_detail_.clear();
        timed_out_what_.clear();
        return;
    }

    // Same stuck string as when the budget blew. AFC re-derives the action from
    // that string on every frame, so without this override the normal mapping
    // would put the backend straight back into the busy action, the frame-level
    // change would restart the clock, and the whole thing would flap between
    // busy and ERROR for as long as AFC stays stuck.
    system_info_.action = AmsAction::ERROR;
    system_info_.pending_target_slot = -1;
    system_info_.operation_detail = timed_out_detail_;
}

void AmsBackendAfc::check_action_timeout() {
    // Already latched: the budget has fired for this state string and the clock
    // means nothing until AFC reports something else. apply_action_timeout_
    // latch_locked() owns the state from here.
    if (timed_out_state_.has_value()) {
        return;
    }

    // A held action is not AFC's: it reports Idle, so latching that token as
    // stuck would force ERROR onto every later Idle frame. The hold has its own
    // bound and ends on the Idle AFC is actually reporting.
    if (toolchange_hold_.has_value()) {
        if (std::chrono::steady_clock::now() - toolchange_hold_since_ >=
            std::chrono::seconds(kHeatingTimeoutSeconds)) {
            spdlog::warn("[AMS AFC] Toolchange hold on {} outlived {}s; showing AFC's Idle",
                         ams_action_to_string(*toolchange_hold_), kHeatingTimeoutSeconds);
            release_toolchange_hold_locked();
            // A next_lane left set behind a change that ended must not hold the
            // next plain load or unload too.
            toolchange_in_progress_ = false;
        }
        return;
    }

    const AmsAction a = system_info_.action;
    // IDLE has no operation to time out and ERROR is already the terminal state
    // this would produce. PAUSED is legitimately indefinite — AFC is waiting on
    // the user to clear a jam or swap a spool, and failing that into ERROR would
    // discard a prompt they are in the middle of answering.
    if (a == AmsAction::IDLE || a == AmsAction::ERROR || a == AmsAction::PAUSED) {
        return;
    }

    int limit = kActionTimeoutSeconds;
    if (a == AmsAction::SELECTING) {
        limit = kSelectingTimeoutSeconds;
    } else if (a == AmsAction::HEATING) {
        limit = kHeatingTimeoutSeconds;
    } else if (a == AmsAction::PURGING) {
        limit = kPurgingTimeoutSeconds;
    } else if (a == AmsAction::LOADING || a == AmsAction::UNLOADING) {
        limit = kLoadUnloadTimeoutSeconds;
    }

    const auto elapsed = std::chrono::steady_clock::now() - action_start_time_;
    if (elapsed < std::chrono::seconds(limit)) {
        return;
    }

    spdlog::warn("[AMS AFC] {} (state '{}') timed out after {}s of a {}s budget, surfacing ERROR",
                 ams_action_to_string(a), last_raw_state_,
                 std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), limit);

    // Preserve what was happening as the error description so the error-center
    // bridge shows more than a bare failure.
    // The bare timeout is a catalog key; the suffixed form joins two phrases, so
    // it is composed here and re-worded by refresh_translated_texts().
    timed_out_what_ = system_info_.operation_detail;
    timed_out_detail_ = timed_out_what_.empty()
                            ? std::string(TR_NOOP("Filament operation timed out"))
                            : timed_out_line(timed_out_what_);
    system_info_.operation_detail = timed_out_detail_;
    system_info_.action = AmsAction::ERROR;
    system_info_.pending_target_slot = -1;

    // Only latch when AFC itself is driving the action. The latch keys on
    // last_raw_state_, and for an action this backend set optimistically at
    // dispatch that token is still AFC's previous state — usually "Idle".
    // Latching it would have apply_action_timeout_latch_locked() re-force ERROR
    // on every subsequent "Idle" frame for the rest of the session. There is
    // nothing to flap against in that case anyway: AFC is not re-deriving this
    // action from a string, so the next frame simply maps "Idle" to IDLE and
    // the operation ends.
    if (pending_dispatch_action_.has_value() && a == *pending_dispatch_action_) {
        pending_dispatch_action_.reset();
        return;
    }
    timed_out_state_ = last_raw_state_;
}

uint64_t AmsBackendAfc::begin_dispatch_locked(AmsAction action, int target_slot) {
    // A newer dispatch supersedes any older one whose ack is still in flight:
    // that ack presents a stale generation and finalize_dispatch_after_macro()
    // drops it, so it can never resolve the operation now running.
    const uint64_t generation = ++dispatch_generation_;
    pending_dispatch_action_ = action;

    // The user starting a new operation supersedes the previous one's stuck
    // state, exactly as clear_fault() does. Leaving the latch armed would have
    // the next status frame re-force ERROR over the action just set and the new
    // operation would never be visible at all. If AFC really is still wedged,
    // the clock restarts here and the budget re-fires — bounded and correct.
    if (timed_out_state_.has_value()) {
        spdlog::debug("[AMS AFC] New dispatch: releasing stuck-action latch on '{}'",
                      *timed_out_state_);
        timed_out_state_.reset();
        timed_out_detail_.clear();
        timed_out_what_.clear();
    }

    system_info_.action = action;
    system_info_.pending_target_slot = target_slot;
    // Otherwise the sidebar keeps showing the finished operation's detail until
    // AFC's first frame, which for a no-op never comes.
    switch (action) {
    case AmsAction::UNLOADING:
        system_info_.operation_detail = TR_NOOP("Unloading");
        break;
    case AmsAction::SELECTING:
        system_info_.operation_detail = TR_NOOP("Tool swap");
        break;
    default:
        system_info_.operation_detail = TR_NOOP("Loading");
        break;
    }

    // apply_afc_state() stamps the action clock once per status frame; a
    // dispatch happens outside any frame, so it has to stamp its own. Without
    // this the new action inherits however long the previous one had already
    // been running and check_action_timeout() can fire on its first poll.
    action_start_time_ = std::chrono::steady_clock::now();

    spdlog::debug("[AMS AFC] Dispatch #{}: action set optimistically to {}", generation,
                  ams_action_to_string(action));
    return generation;
}

void AmsBackendAfc::abandon_dispatch(uint64_t generation) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (generation != dispatch_generation_ || !pending_dispatch_action_.has_value()) {
            return;
        }
        pending_dispatch_action_.reset();
        system_info_.action = AmsAction::IDLE;
        system_info_.pending_target_slot = -1;
        system_info_.operation_detail.clear();
        action_start_time_ = std::chrono::steady_clock::now();
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::finalize_dispatch_after_macro(uint64_t generation) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // "Is the action still mine?" — three ways it can be someone else's:
        //   * a newer dispatch bumped the generation;
        //   * AFC reported a busy state, so apply_state_string() handed the
        //     operation to AFC's own state machine and cleared the pending mark;
        //   * something moved the action off the value this dispatch set —
        //     AFC echoing "Idle" (which already produced the transition the UI
        //     needed), or the stuck-action timeout latching ERROR.
        // In all three the operation is already resolved or is still legitimately
        // running, and forcing IDLE would either lie or truncate it.
        if (generation != dispatch_generation_ || !pending_dispatch_action_.has_value() ||
            system_info_.action != *pending_dispatch_action_) {
            spdlog::debug("[AMS AFC] Macro ack for dispatch #{} resolves nothing (current action "
                          "{}, generation {})",
                          generation, ams_action_to_string(system_info_.action),
                          dispatch_generation_);
            return;
        }

        // The macro ran to completion and AFC never reported doing anything —
        // the "lane3 already loaded" no-op. The gcode ack is the only completion
        // signal that exists for it (#1183).
        spdlog::info("[AMS AFC] Macro complete (gcode ack) with no AFC state change -> IDLE");
        pending_dispatch_action_.reset();
        system_info_.action = AmsAction::IDLE;
        system_info_.pending_target_slot = -1;
        system_info_.operation_detail.clear();
        action_start_time_ = std::chrono::steady_clock::now();
        changed = true;
    }
    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

AmsError AmsBackendAfc::dispatch_operation(std::string gcode, AmsAction action, int target_slot) {
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        generation = begin_dispatch_locked(action, target_slot);
    }
    // Publish the optimistic action immediately: this is the transition the
    // filament panel's completion observer needs to see start before it can
    // ever see one end.
    emit_event(EVENT_STATE_CHANGED);

    // A failed homing move means the payload never ships, so no ack or AFC state follows it,
    // and none follows a macro Klipper rejects. Both errors still reach the gcode error
    // router: these legs only unwind.
    AmsError result = ensure_homed_then(
        std::move(gcode), [this, generation]() { finalize_dispatch_after_macro(generation); },
        [this, generation](const MoonrakerError& err) {
            // The macro may still be running; AFC's own state or the stuck-action budget ends it.
            if (err.type == MoonrakerErrorType::TIMEOUT) {
                return;
            }
            spdlog::warn("[AMS AFC] Dispatch #{} rejected: {}", generation, err.message);
            abandon_dispatch(generation);
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs, /*skip_homing=*/false,
        /*silent=*/true, /*caller_surfaces_errors=*/false,
        [this, generation](const MoonrakerError& err) {
            spdlog::error("[AMS AFC] Homing before dispatch #{} failed: {}", generation,
                          err.message);
            abandon_dispatch(generation);
        });

    if (!result) {
        // The gcode never left: no IMoonrakerAPI, or the send was refused. No ack
        // will ever arrive, so undo the optimistic action instead of leaving the
        // UI busy until the stuck-action budget expires.
        spdlog::warn("[AMS AFC] Dispatch #{} failed to send ({}), reverting optimistic action",
                     generation, result.technical_msg);
        abandon_dispatch(generation);
    }
    return result;
}

void AmsBackendAfc::apply_afc_state(const afc::StateDelta& afc, std::string& deferred_error_event,
                                    bool& current_slot_set_by_afc_state,
                                    bool& afc_stated_unloaded) {
    // Stuck-action clock: captured here and compared at the very bottom of this
    // function. See the tail block for why the comparison is frame-scoped.
    const AmsAction action_at_frame_start = system_info_.action;
    const std::string detail_at_frame_start = system_info_.operation_detail;
    const int extruders_at_frame_start = num_extruders_;

    // Version, when upstream supplies it here (AFCProject/AFC-Klipper-Add-On
    // PR #807 adds AFC.version to get_status()). Prefer status when present and
    // fall back to whatever detect_afc_version() found.
    //
    // INFORMATIONAL ONLY — do not gate behaviour on the value. AFC_VERSION is a
    // hand-bumped literal that has already drifted from the release tag (it sat at
    // 1.1.37 through the whole v1.2.0 release; #807 moves it to 1.2.1). Presence of
    // the field is the only trustworthy signal. Capabilities stay feature-detected.
    if (afc.version && *afc.version != afc_version_) {
        afc_version_ = *afc.version;
        system_info_.version = *afc.version;
        spdlog::info("[AMS AFC] AFC version from status: {} (informational; capabilities "
                     "are feature-detected)",
                     *afc.version);
    }

    const std::string& loaded_lane = afc.loaded_lane;

    // Delta semantics: only reconsider the active lane when AFC actually mentions
    // it. A present string sets it, a present null clears it, and absence leaves
    // it alone — AFC omits unchanged keys, and clearing on absence would drop the
    // attribution on the next unrelated delta (message, state, toolchange count).
    if (afc.mentions_lane || afc.mentions_load) {
        active_load_lane_ = loaded_lane;
    }

    // Track current_load on its own, in addition to folding it into
    // active_load_lane_ above. The two answer different questions and AFC
    // publishes them from different variables:
    //
    //   current_load  = AFC.current          — set by set_loaded(), cleared by
    //                                          set_unloaded(). The lane the
    //                                          extruder is actually gripping.
    //   current_lane  = AFC.current_loading  — set at the top of TOOL_LOAD and
    //                                          TOOL_UNLOAD, cleared only on
    //                                          success. The lane a toolchange
    //                                          is WORKING ON, loaded or not.
    //
    // active_load_lane_ prefers current_lane because attribution wants the lane
    // being worked. "Is the toolhead occupied" wants current_load and only
    // current_load — see can_recover_lane_position()'s toolhead guard.
    if (afc.mentions_load) {
        std::string now = afc.current_load.value_or("");
        if (!now.empty()) {
            // A load finished: whatever an earlier unload left in the hub went through.
            previous_toolhead_lane_.clear();
        } else if (!toolhead_lane_.empty()) {
            previous_toolhead_lane_ = toolhead_lane_;
        }
        toolhead_lane_ = std::move(now);
    }

    // What the toolhead holds is current_load's alone. current_lane names a lane
    // AFC was working on, and a load that failed leaves it set with nothing
    // loaded. A frame that does not mention current_load leaves this alone.
    const std::string stated_load =
        afc.mentions_load ? afc.current_load.value_or("") : std::string{};
    if (!stated_load.empty()) {
        int slot_index = slots_.index_of(stated_load);
        if (slot_index >= 0) {
            system_info_.current_slot = slot_index;
            current_slot_set_by_afc_state = true;
            int mapped = slots_.tool_for_slot(slot_index);
            if (mapped >= 0) {
                system_info_.current_tool = mapped;
                spdlog::trace("[AMS AFC] Derived current_tool T{} from slot {}", mapped,
                              slot_index);
            }
            spdlog::debug("[AMS AFC] Current load: '{}' (slot {})", stated_load,
                          system_info_.current_slot);
        } else {
            spdlog::warn("[AMS AFC] Current load '{}' not found in slot registry ({} slots) "
                         "— toolhead loaded state will not display correctly",
                         stated_load, slots_.slot_count());
        }
    }

    // Filament-loaded state is DERIVED. The AFC object has never published a
    // "filament_loaded" key, nor a "current_tool" one (AFC.py get_status(),
    // v1.2.0 and v1.1.0), so the tool number only ever comes from the
    // slot→tool mapping resolved above.
    if (!stated_load.empty()) {
        system_info_.filament_loaded = true;
        spdlog::debug("[AMS AFC] Filament loaded=true (current_load='{}')", stated_load);
    } else if (afc.mentions_load) {
        system_info_.filament_loaded = false;
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
        current_slot_set_by_afc_state = true;
        // A mounted tool must not re-elect a slot behind this. The carriage still
        // decides WHICH tool is current; it does not get to invent filament AFC
        // just told us is not there.
        afc_stated_unloaded = true;
        spdlog::debug("[AMS AFC] Filament unloaded (current_load=null)");
    }

    // current_state is the only state key the AFC object publishes; "status"
    // exists only on AFC_lane and AFC_extruder.
    if (afc.current_state) {
        apply_state_string(*afc.current_state, "current_state");
    }

    if (afc.toolchange_index) {
        system_info_.current_toolchange = *afc.toolchange_index;
        spdlog::trace("[AMS AFC] Current toolchange index {}", system_info_.current_toolchange);
    }
    if (afc.number_of_toolchanges) {
        system_info_.number_of_toolchanges = *afc.number_of_toolchanges;
        spdlog::trace("[AMS AFC] Total toolchanges: {}", system_info_.number_of_toolchanges);
    }

    // Message object for operation detail, error events, and toast notifications
    if (afc.message) {
        const std::string& msg_text = afc.message->text;
        const std::string& msg_type = afc.message->type;
        if (!msg_text.empty()) {
            system_info_.operation_detail = msg_text;

            // A message is still queued behind the one we just cleared. Ask
            // the caller to pop another once it has released mutex_.
            if (message_drain_budget_ > 0) {
                message_drain_pending_ = true;
            }
        }

        // Track message type for per-lane error severity mapping
        last_message_type_ = msg_type;

        if (msg_text.empty()) {
            // Error cleared - reset dedup tracking and the visible detail.
            // operation_detail outranks the action-derived string in
            // AmsState::recompute_action_detail(), so leaving it set pins the
            // sidebar status label to a stale error indefinitely.
            system_info_.operation_detail.clear();
            last_seen_message_.clear();
            last_error_msg_.clear();
            last_message_type_.clear();
            dedup_seed_.clear();
            message_drain_budget_ = 0;
            message_drain_pending_ = false;
            // The next occurrence of any text is a new event, including
            // in a later session.
            AfcMessageDedup::instance().record_cleared();
        } else if (msg_text != last_seen_message_) {
            last_seen_message_ = msg_text;
            rederive_lane_sensors_locked();
            if (msg_type == "warning" || msg_type == "error") {
                ++system_info_.firmware_alert_count;
            }

            // The seed answers one question — is the text at the queue head
            // the one a previous session already surfaced — so it is spent
            // on the first message this session judges. Anything later is
            // this session's own event, even when the queue never reported
            // empty in between (the drain can stop on its budget or its
            // deadline and leave the message field populated forever).
            const bool surfaced_by_previous_session = (msg_text == dedup_seed_);
            dedup_seed_.clear();

            // An error the wording table calls quiet is AFC's own bookkeeping:
            // it stops nothing, so it raises no error event and goes to
            // notification history only.
            const bool quiet = msg_type == "error" && helix::error_wording::is_quiet(msg_text);

            // Defer error event for emission outside lock (avoids deadlock)
            if (msg_type == "error" && !quiet && msg_text != last_error_msg_ &&
                !surfaced_by_previous_session) {
                last_error_msg_ = msg_text;
                deferred_error_event = msg_text;
                // A lane failing outside a print (handle_lane_failure with
                // pause=False) stays at status Error and never raises
                // error_state; this message is its only trace.
                rearm_acknowledged_lanes_locked(lane_named_by_locked(msg_text));
                // Persist for the next session's dedup seed: this text has
                // now been surfaced, and a restart must not re-toast it.
                AfcMessageDedup::instance().record_error(msg_text);
            }

            // Only suppress during states that actively move filament.
            // Heating, tip forming, cutting, purging are stationary —
            // a sensor change there indicates a real problem.
            const bool operation_active = system_info_.action == AmsAction::LOADING ||
                                          system_info_.action == AmsAction::UNLOADING ||
                                          system_info_.action == AmsAction::SELECTING;

            // Prompt lines apply on the main thread, so whether an AFC prompt
            // is up is only known after the lines queued ahead of this
            // message have run. Decide there.
            helix::ui::queue_update(
                "AmsBackendAfc::dispatch_message",
                [msg_text, msg_type, quiet, operation_active, surfaced_by_previous_session]() {
                    // An AFC action:prompt on screen already tells the user.
                    const bool afc_prompt_active =
                        helix::ActionPromptManager::is_showing() &&
                        afc::is_afc_prompt_title(helix::ActionPromptManager::current_prompt_name());

                    if (afc_prompt_active || operation_active || quiet) {
                        // Notification history only (no toast)
                        spdlog::debug("[AMS AFC] Toast suppressed (prompt={}, op={}, quiet={}): {}",
                                      afc_prompt_active, operation_active, quiet, msg_text);
                        publish_history_entry(NoticeSeverity::INFO, "AFC", msg_text, "afc_message");
                    } else if (msg_type == "error" && surfaced_by_previous_session) {
                        // A previous session already surfaced this text and AFC
                        // latched it; recorded in operation_detail, not
                        // re-toasted.
                        spdlog::debug("[AMS AFC] Latched message already surfaced by a previous "
                                      "session, not toasted: {}",
                                      msg_text);
                    } else if (msg_type == "error") {
                        NOTIFY_ERROR_T("AFC", "{}", msg_text);
                    } else if (msg_type == "warning") {
                        NOTIFY_WARNING_T("AFC", "{}", msg_text);
                    } else {
                        NOTIFY_INFO_T("AFC", "{}", msg_text);
                    }
                });
        }
    }

    // Lanes object, on the AFC versions that provide one
    if (afc.lanes) {
        apply_lane_data(*afc.lanes);
    }

    if (afc.units) {
        // Capture unit-to-lane mapping for multi-unit reorganization
        unit_lane_map_ = afc.units->lane_map;
        unit_infos_.clear();
        for (const auto& ref : afc.units->refs) {
            AfcUnitInfo info;
            info.type = ref.type;
            info.name = ref.name;
            info.klipper_key = ref.klipper_key;
            spdlog::debug("[AMS AFC] Parsed string unit: type='{}' name='{}' key='{}'", info.type,
                          info.name, info.klipper_key);
            unit_infos_.push_back(std::move(info));
        }
        refresh_carriage_can_be_empty_locked();

        // Update existing unit names and connection status (object format)
        const auto& entries = afc.units->entries;
        for (size_t i = 0; i < entries.size() && i < system_info_.units.size(); ++i) {
            if (!entries[i]) {
                continue;
            }
            if (entries[i]->name) {
                system_info_.units[i].name = *entries[i]->name;
            }
            if (entries[i]->connected) {
                system_info_.units[i].connected = *entries[i]->connected;
            }
        }

        // If we got unit-lane data from object format, re-organize into multi-unit layout.
        // NOTE: This runs under mutex_ lock (held by handle_status caller),
        // so system_info_ modifications are safe from concurrent get_system_info() reads.
        if (!unit_lane_map_.empty()) {
            if (!slots_.is_initialized() && !discovered_lane_names_.empty()) {
                initialize_slots(discovered_lane_names_);
            }
            if (slots_.is_initialized()) {
                reorganize_slots();
            }
        }
    }

    if (afc.hubs) {
        hub_names_ = *afc.hubs;
        hub_sensors_.clear();
        hub_cut_.clear();
        refresh_tip_method_locked();
        spdlog::debug("[AMS AFC] Discovered {} hubs", hub_names_.size());
    }

    if (afc.buffers) {
        buffer_names_ = *afc.buffers;
    }

    // Top-level AFC.extruders, a flat name list (for multi-extruder iteration)
    if (afc.extruders) {
        extruder_names_ = *afc.extruders;
        refresh_heads_unlocked();
        spdlog::debug("[AMS AFC] Discovered {} extruder names from AFC state",
                      extruder_names_.size());

        // Derive the extruder list from the names, because the status
        // subscription is the ONLY surface that reaches us and it does not carry
        // AFC.system. Upstream writes str["system"]['num_extruders'] in exactly
        // two places — _webhooks_status() (the /printer/afc/status HTTP endpoint,
        // which we never call) and save_vars() (the vars file).
        //
        // Order is preserved verbatim: the per-extruder device actions
        // (bowden_T<i>, led_extruder_T<i>, ...) address extruders_ by position.
        // That position is not a T number; T numbers belong to lanes.
        if (!extruder_names_.empty()) {
            num_extruders_ = static_cast<int>(extruder_names_.size());

            // Seed only what is missing. A system-sourced record carries
            // per-extruder lane_loaded and available lanes that a bare name
            // cannot, so never overwrite one that is already populated.
            for (const auto& ext_name : extruder_names_) {
                auto it =
                    std::find_if(extruders_.begin(), extruders_.end(),
                                 [&](const AfcExtruderInfo& e) { return e.name == ext_name; });
                if (it == extruders_.end()) {
                    AfcExtruderInfo info;
                    info.name = ext_name;
                    extruders_.push_back(std::move(info));
                }
            }
        }
    }

    // Lane AFC has pre-staged for the NEXT toolchange (AFC.next_lane). Same
    // delta rule as current_lane: a string resolves it, a clear clears it, and
    // absence leaves the previous value alone. Resolution can fail while the
    // slot registry is still empty; next_slot then stays -1 and the next frame
    // that mentions the lane fixes it.
    if (afc.next_lane) {
        if (afc.next_lane->has_value()) {
            std::string next = **afc.next_lane;
            int next_idx = next.empty() ? -1 : slots_.index_of(next);
            system_info_.next_slot = next_idx;
            if (next.empty()) {
                toolchange_in_progress_ = false;
            } else if (next != next_lane_) {
                // Before AFC v1.2.0 a CHANGE_TOOL that failed or found its lane
                // already loaded left next_lane set, so only a lane newly named,
                // and not the one already in the toolhead, starts a change.
                toolchange_in_progress_ = next != toolhead_lane_;
            }
            next_lane_ = std::move(next);
            spdlog::trace("[AMS AFC] Next lane: '{}' (slot {})", next_lane_, next_idx);
        } else {
            system_info_.next_slot = -1;
            toolchange_in_progress_ = false;
            next_lane_.clear();
        }
    }

    // Firmware holds a restorable toolhead position (set when an error
    // interrupted a print mid-move).
    if (afc.position_saved) {
        system_info_.position_saved = *afc.position_saved;
    }

    if (afc.spoolman_configured) {
        afc_spoolman_configured_ = *afc.spoolman_configured;
    }
    if (afc.spoolman) {
        system_info_.spoolman_url = *afc.spoolman;
    }

    // T-commands AFC registered with Klipper (v1.2.0+). Consumed by the per-lane
    // map cross-check in apply_lane_status; re-arm its dedup whenever the set
    // changes so a genuinely new mismatch is not swallowed by an earlier warning.
    if (afc.maps && *afc.maps != afc_tool_cmds_) {
        afc_tool_cmds_ = *afc.maps;
        tool_cmd_missing_warned_.clear();
        spdlog::debug("[AMS AFC] AFC registered {} tool commands", afc_tool_cmds_.size());
    }

    // Virtual-tools firmware marker (#832). Presence alone flips the
    // reset-mapping macro name — reading the bool would pin every stock install
    // to the old name on the very firmware that deregistered it.
    if (afc.multiple_tool_mapping) {
        afc_reset_mapping_renamed_ = true;
    }
    if (afc.multiple_tool_mapping_on) {
        afc_multiple_tool_mapping_ = *afc.multiple_tool_mapping_on;
    }

    if (afc.quiet_mode) {
        afc_quiet_mode_ = *afc.quiet_mode;
    }
    if (afc.led_state) {
        afc_led_state_ = *afc.led_state;
    }

    // system.num_extruders and system.extruders (toolchanger support)
    if (afc.num_extruders) {
        num_extruders_ = *afc.num_extruders;
        spdlog::debug("[AMS AFC] num_extruders: {}", num_extruders_);
    }
    if (num_extruders_ != extruders_at_frame_start) {
        unit_topology_stale_ = true;
    }
    if (afc.system_extruders) {
        toolhead_led_state_.clear();
        extruders_ = *afc.system_extruders;
        for (const auto& info : extruders_) {
            spdlog::debug("[AMS AFC] Extruder '{}': lane_loaded='{}', {} lanes", info.name,
                          info.lane_loaded, info.available_lanes.size());
        }
    }

    if (afc.error_state) {
        const bool was_in_error = error_state_;
        error_state_ = *afc.error_state;
        if (error_state_ && !was_in_error) {
            // A new error: AFC publishes no status delta for a lane that fails
            // again while still marked Error, so an acknowledged lane shows again.
            rearm_acknowledged_lanes_locked(std::string());
        }
        if (error_state_) {
            // Where AFC's own sentence places the stop, when it names one: the toolhead
            // sensors arrive in a later object of the same frame, so the sensors read here can
            // lag the fault. Otherwise the furthest sensor reached (mutex_ already held).
            const auto said = faultpath::fault_position(last_seen_message_);
            error_segment_ = said ? *said : compute_filament_segment_unlocked();
        } else {
            error_segment_ = PathSegment::NONE;
        }
    }

    // When bypass is active, current_slot = -2 (convention from Happy Hare)
    if (afc.bypass_state) {
        const bool was_bypass = bypass_active_;
        bypass_active_ = *afc.bypass_state;
        // A lone bypass_state:false delta carries no lane data, and nothing else
        // would release the bypass sentinel until the next lane frame.
        if (was_bypass && !bypass_active_ && system_info_.current_slot == -2) {
            system_info_.current_slot = -1;
            system_info_.filament_loaded = false;
        }
        apply_bypass_to_system_info();
    }

    // AFC keeps the head of its message queue until a client sends
    // AFC_CLEAR_MESSAGE, so an error message outlives the fault it reported and
    // would pin the status label through a print that runs fine. It describes
    // the filament system only while AFC is in error.
    if (!error_state_ && last_message_type_ == "error" &&
        system_info_.operation_detail == last_seen_message_) {
        system_info_.operation_detail.clear();
    }

    // Needs next_lane and error_state, both parsed above, and runs before the
    // latch so a latched ERROR still outranks a held action.
    apply_toolchange_hold_locked(action_at_frame_start, detail_at_frame_start);
    apply_load_target_locked();

    // Stuck-action bookkeeping (see check_action_timeout)
    //
    // Re-assert the latch last so it outranks both the state->action mapping
    // above and the AFC.message block, which also writes operation_detail.
    apply_action_timeout_latch_locked();

    // Stamp the action clock once per status frame, and only when the action
    // actually changed across the WHOLE frame.
    //
    // This deliberately does NOT live in apply_state_string(). That helper runs
    // on every frame AFC sends and up to twice within one (the legacy "status"
    // field, then the authoritative "current_state"). An unconditional stamp
    // there would restart the budget on every delta so it could never elapse;
    // an "action changed" stamp there would misfire whenever those two fields
    // disagree inside a single frame. Either way the timeout would never fire,
    // which is the bug this whole mechanism exists to prevent.
    if (system_info_.action != action_at_frame_start) {
        action_start_time_ = std::chrono::steady_clock::now();
    }
}

// AFC Object Parsing (AFC_stepper, AFC_hub, AFC_extruder)

void AmsBackendAfc::apply_lane_status(int slot_index, const std::string& lane_name,
                                      const afc::LaneStatusDelta& data) {
    auto* entry = slots_.get_mut(slot_index);
    if (!entry) {
        spdlog::trace("[AMS AFC] Invalid slot index {} for lane: {}", slot_index, lane_name);
        return;
    }

    auto& sensors = lane_sensors_for(lane_name);
    // The first lane frame states what was staged before we connected; a delta after it
    // carries prep only when the sensor changed.
    const bool prep_rose = lanes_seen_ && data.prep && *data.prep && !sensors.prep;
    if (data.prep) {
        sensors.prep = *data.prep;
    }
    if (data.load) {
        sensors.load = *data.load;
    }
    if (prep_rose) {
        sensors.prep_since = std::chrono::steady_clock::now();
        if (!sensors.load)
            arm_prep_staging_timer_locked();
    }
    if (data.loaded_to_hub) {
        sensors.loaded_to_hub = *data.loaded_to_hub;
    }
    if (data.buffer_status) {
        sensors.buffer_status = *data.buffer_status;
    }
    if (data.filament_status) {
        sensors.filament_status = *data.filament_status;
    }
    // Severity colour for the lane's status LED. Firmware splits one
    // get_filament_status() string into filament_status + this hex, so the two
    // always describe the same condition.
    if (data.filament_status_led) {
        sensors.filament_status_led = *data.filament_status_led;
    }
    if (data.dist_hub) {
        sensors.dist_hub = *data.dist_hub;
    }
    if (data.status) {
        sensors.status = *data.status;
    }
    if (data.unit_position) {
        lane_unit_positions_[lane_name] = *data.unit_position;
    }
    // Presence is latched: a lane that once reported a selector still has one,
    // and a delta that omits the key must not read as "selector cleared".
    if (data.selector) {
        sensors.has_selector = true;
        sensors.selector = *data.selector;
    }
    // A capability list, not a reading — AFC omits the key on lanes with none.
    if (data.endstops) {
        sensors.endstops = *data.endstops;
    }

    auto& slot = entry->info;

    // Firmware's own running account of this lane, which every block below
    // updates alongside its write to `slot`. The lane observations at the end
    // of this function are built from this and never from `slot`: the two
    // agree on what AFC reported, and only this one is safe from the override
    // merge that runs in between.
    auto& firmware = lane_firmware_readings_[lane_name];

    apply_lane_identity(slot, firmware, data.identity);

    if (data.td1_color) {
        if (data.td1_color->kind == ams::ColorReadingKind::Observed) {
            slot.scanned_color_rgb = data.td1_color->rgb;
        } else if (data.td1_color->kind == ams::ColorReadingKind::Cleared) {
            slot.scanned_color_rgb.reset();
        }
    }
    if (data.td1_td) {
        slot.scanned_td = *data.td1_td;
    }
    if (data.td1_scan_time) {
        slot.scanned_time = *data.td1_scan_time;
    }

    if (data.multi_color_hexes) {
        slot.multi_color_hexes = *data.multi_color_hexes;
    }

    // Recommended bed temperature (AFC v1.2.0+; v1.1.x carries it in lane_data
    // only). A clear is the eject.
    if (data.bed_temp) {
        slot.bed_temp = data.bed_temp->value_or(0);
    }

    // Both ends of the nozzle pair get the one recommended temperature.
    // SlotInfo models the nozzle as min/max because that is what RFID and the
    // filament DB supply, and the UI preheats to the midpoint — so writing only
    // the low end would target (spool + DB max) / 2, a temperature neither
    // source asked for. A clear is the eject: letting a stale value ride would
    // preheat the next spool to the last one's temperature.
    if (data.extruder_temp) {
        const int temp = data.extruder_temp->value_or(0);
        slot.nozzle_temp_min = temp;
        slot.nozzle_temp_max = temp;
    }

    // The ONLY weight source for AFC: AFC_lane.get_status() has carried a live
    // `weight` since v1.1.0, and none of the lane_data staleness (see
    // apply_lane_data) can reach it.
    //
    // A zero beside no material and no colour is the state AFC's own
    // clear_values() and a Clear Spool leave behind, so it reads as unknown
    // rather than an empty spool. A spool metered down to zero keeps its
    // material and stays at zero.
    if (data.weight) {
        const float weight = *data.weight;
        if (weight == 0.0f && !firmware.cache.material && !firmware.cache.color_rgb) {
            slot.remaining_weight_g = -1.0f;
            firmware.metered.remaining_weight_g.reset();
        } else {
            slot.remaining_weight_g = weight;
            firmware.metered.remaining_weight_g = weight;
        }
    }

    // Full-spool weight (AFC v1.2.0+), ONLY for lanes with a Spoolman link.
    //
    // The field is espooler_values.full_weight, a configured unit-level constant
    // that Spoolman overwrites with the spool's real initial_weight when a spool
    // is linked. Every lane reports it, empty ones included, so adopting it
    // ungated would render an ejected lane as "0 / 1000 g".
    //
    // Deliberately does NOT clear on unlink: total_weight_g also comes from the
    // Spoolman weight poll and from user overrides, and neither should be wiped
    // because AFC dropped its own link.
    //
    // On a frame carrying no spool_id the gate reads the merged id, which may be
    // the user's retained link rather than AFC's. The value admitted is still
    // this frame's own, so nothing user-authored is filed.
    if (slot.spoolman_id > 0 && data.initial_weight && *data.initial_weight > 0.0f) {
        slot.total_weight_g = *data.initial_weight;
        firmware.metered.total_weight_g = *data.initial_weight;
    }

    // Whether AFC itself retains this lane's spool metadata across an eject.
    // When false, clear_values() wipes colour/material/weight in firmware and
    // our override store is the only thing that puts the user's identity back.
    if (data.remember_spool) {
        lane_remember_spool_[lane_name] = *data.remember_spool;
    }

    // Filament presence BEFORE this frame's recompute — the spool-id
    // re-assert below fires on the empty -> loaded EDGE, so it needs the
    // lane's prior state, and slot.status is that state until rewritten.
    const SlotStatus status_at_frame_start = slot.status;

    // Only recompute status when the frame says something about presence.
    // Partial updates (e.g., weight-only) must not regress the slot from
    // LOADED to AVAILABLE by defaulting tool_loaded to false.
    if (data.presence_reading) {
        slot.status = afc::lane_slot_status(data.tool_loaded.value_or(false),
                                            data.status.value_or(""), sensors.prep, sensors.load);
    }

    // The empty -> loaded edge. Both LOADED (toolhead) and AVAILABLE (hub) mean filament is
    // present, so an AVAILABLE -> LOADED promotion within one load is NOT a new edge.
    const bool filament_present_now =
        slot.status == SlotStatus::LOADED || slot.status == SlotStatus::AVAILABLE;
    const bool filament_present_before = status_at_frame_start == SlotStatus::LOADED ||
                                         status_at_frame_start == SlotStatus::AVAILABLE;
    if (filament_present_before && !filament_present_now) {
        const auto remembers = lane_remember_spool_.find(lane_name);
        // AFC's own setting, where the lane reports one, decides what an
        // eject keeps. A lane that never reported it is left to HelixScreen's
        // "Keep Spool Info on Eject".
        if (remembers != lane_remember_spool_.end() && !remembers->second) {
            forget_lane_spool_locked(slot_index, lane_name);
        }
    }
    if (filament_present_now && !filament_present_before) {
        // The edge is an insert, and the spool_id binding is AFC's
        // only word on what went in: a lane the plugin names keeps its
        // details silently (same spool, or the re-bind verdict swaps them),
        // and a lane it leaves unnamed asks. The notice re-checks its own
        // guards (print-feeding lane, lane with nothing to clear) on the UI
        // thread (prestonbrown/helixscreen#1710). An insert is an edge out
        // of an OBSERVED empty: initialize_slots() writes UNKNOWN, so a
        // loaded lane's first frame at boot or reconnect is a baseline
        // sighting, and asking "same spool?" per lane per boot would train
        // the notice away.
        const int firmware_id = firmware.cache.spoolman_id.value_or(0);
        if (firmware_id <= 0 && status_at_frame_start == SlotStatus::EMPTY) {
            helix::ui::queue_update("AmsBackendAfc::apply_lane_status", [slot_index] {
                helix::publish_ui_request(
                    {helix::UiRequestKind::OfferClearAfterUnverifiedInsert, slot_index});
            });
        }
    }

    // Translate what AFC has reported into the lane source model. Every value
    // read here comes from `firmware`, never from `slot`: `slot` is entry->info,
    // which persists across frames, and apply_resolved_lane() has rewritten it
    // with the user's own declarations on every previous frame (and does so
    // again further down). Filing one of those as something a vendor store
    // remembers is the confusion this model exists to end.
    //
    // The cache and the meter are filed on every frame because they are
    // accumulated rather than assembled from this frame. Re-filing them
    // unchanged is what lets a delta naming one key leave the rest of the lane
    // alone, where a record built from the frame would narrow it.
    const ams::LaneId lane = lane_id(slot_index);
    ams::ingest(lane, firmware.cache);
    ams::ingest(lane, firmware.metered);
    // The meter's remaining weight is AFC's own lane `weight`, which SET_WEIGHT
    // writes, so it echoes an edit's remaining weight even though it ranks as
    // Metered. Its total is the espooler's configured full weight, which no
    // HelixScreen write sets, so it answers nothing.
    ams::Observation weight_echo(ams::ObservationSource::Metered);
    weight_echo.remaining_weight_g = firmware.metered.remaining_weight_g;
    ams::echo_pending(lane, weight_echo);

    // Presence is the one reading AFC can stop having: prep, load and
    // tool_loaded are real sensors, and a frame naming none of them is not a
    // sensor reporting an empty lane. A record is written whole, so filing one
    // here would erase a reading instead of repeating it. No frame, no ingest -
    // the lane keeps what the sensors last said.
    if (data.presence_reading) {
        ams::Observation sensed(ams::ObservationSource::Sensed);
        sensed.present = filament_present_now;
        ams::ingest(lane, sensed);
    }

    // Last, because this READS the lane model: every ingest above has to have
    // landed, the binding has to have been reconciled, and slot.status has to
    // be this frame's, or the lane paints a reading one frame stale or a
    // binding that was just dropped. The clear goes first because the struct
    // persists across frames: a brand only an unlinked spool stated would
    // otherwise outlive the link.
    prepare_lane_repaint_locked(slot_index, slot);
    apply_resolved_lane(slot, slot_index);

    if (data.status) {
        if (*data.status == "Error") {
            if (acknowledged_lane_errors_.count(lane_name) == 0) {
                slot.error = lane_error_locked(lane_name);
                spdlog::debug("[AMS AFC] Lane {} (slot {}): error state - {}", lane_name,
                              slot_index, slot.error->message);
            }
        } else {
            acknowledged_lane_errors_.erase(lane_name);
            if (slot.error.has_value()) {
                spdlog::debug("[AMS AFC] Lane {} (slot {}): error cleared", lane_name, slot_index);
                slot.error.reset();
            }
        }
    }

    spdlog::trace("[AMS AFC] Lane {} (slot {}): prep={} load={} hub={} status={}", lane_name,
                  slot_index, sensors.prep, sensors.load, sensors.loaded_to_hub,
                  slot_status_to_string(slot.status));

    // Tool mapping from the "map" / "current_map" pair. These are DELTAS, so an
    // ABSENT field means "unchanged" and must NOT clear the mapping. Only a
    // PRESENT value is authoritative:
    //   map: string "T0"        → AFC before virtual tools; one tool per lane
    //   map: array ["T0", ...]  → AFC with virtual tools (#605)
    //   map: null/empty/junk    → unmapped, clear
    //   current_map: "T11"      → which of map's tools the lane is ACTUALLY on
    //
    // The two fields move independently — AFC_ADD_MAPPING sends map alone, a tool
    // change within a lane sends current_map alone — so each is handled on its own
    // and the chosen tool is recomputed from whatever we know after both.
    if (data.current_map) {
        // A lane with one tool may report current_map as null or "": upstream
        // describes it as holding the active tool "when more than one T(n) is mapped
        // to that lane". Empty therefore means "no news", never "unmap" — map is the
        // only field that may unmap a lane.
        if (!data.current_map->empty())
            lane_current_tool_[lane_name] = data.current_map->front();
    }

    if (data.map || data.current_map) {
        // A current_map-only delta carries no tool list. That is not a problem: the
        // lane's tools did not change, only which of them is active, and the
        // remembered pick below is enough to retarget on its own.
        const bool has_map = data.map.has_value();
        const std::vector<int> tools = data.map.value_or(std::vector<int>{});

        if (has_map && tools.empty()) {
            // Present-but-null, empty list, or malformed → authoritative unmap.
            // Forget the remembered pick too, so a later remap that happens to list
            // the same tool cannot resurrect it without AFC restating current_map.
            lane_current_tool_.erase(lane_name);
            lane_map_tools_.erase(lane_name);
            slots_.clear_tool_mapping(slot_index);
            if (auto* entry = slots_.get_mut(slot_index))
                entry->info.lane_tools.clear();
            firmware_mapped_lanes_.erase(lane_name);
        } else {
            if (has_map) {
                lane_map_tools_[lane_name] = tools;
            }
            // One tool per lane is all SlotRegistry can express: set_tool_mapping()
            // drops the slot's previous tool from the forward map, so writing N tools
            // for one lane would leave only the last one reachable. Prefer the tool
            // AFC named in current_map; it is the only authority on which one a
            // multi-tool lane is driving. Fall back to the LOWEST when AFC has not
            // told us — pre-#605 firmware, or before the first current_map arrives.
            // That fallback is arbitrary-but-stable, not a claim about AFC's
            // ordering: its list is not sorted. The extras are not tracked, so a tool
            // change to one of them will not resolve to this lane until the registry
            // models many-to-one.
            const auto remembered = lane_current_tool_.find(lane_name);
            std::optional<int> tool_num;

            if (remembered != lane_current_tool_.end() &&
                (!has_map ||
                 std::find(tools.begin(), tools.end(), remembered->second) != tools.end())) {
                // map stays the authority on which tools a lane owns; current_map
                // only SELECTS among them. A remembered tool that a present map no
                // longer lists is stale (AFC_REMOVE_MAPPING) or drift we do not
                // understand — either way, drop it and fall back.
                tool_num = remembered->second;
            } else {
                if (remembered != lane_current_tool_.end())
                    lane_current_tool_.erase(remembered);
                if (!tools.empty())
                    tool_num = *std::min_element(tools.begin(), tools.end());
            }

            // No value means a current_map-only delta we could not corroborate and
            // no list to fall back on. Treat it as a partial delta and keep the
            // existing mapping — falling through here must NOT skip the rest of the
            // lane apply below, so this is a guard rather than an early return.
            if (tool_num.has_value()) {
                const int chosen = *tool_num;

                // Firmware-sourced: this is AFC's own `map` field coming back over
                // the subscription, which is the only write here that proves the
                // printer applied a mapping (#1270). apply_user_edit()'s write is NOT
                // this — that one is our own intent, sent as SET_MAP.
                slots_.set_tool_mapping(slot_index, chosen,
                                        helix::printer::SlotRegistry::MappingSource::Firmware);
                firmware_mapped_lanes_.insert(lane_name);
                spdlog::trace("[AMS AFC] Lane {} mapped to tool T{}", lane_name, chosen);

                // The lane's whole list, for display only: mapped_tool stays the one tool
                // that resolves a tool change.
                if (auto* entry = slots_.get_mut(slot_index)) {
                    const auto listed = lane_map_tools_.find(lane_name);
                    entry->info.lane_tools =
                        (listed != lane_map_tools_.end() && listed->second.size() > 1)
                            ? listed->second
                            : std::vector<int>{};
                }

                // A T(n)-keyed lane_data payload that arrived before any mapping
                // existed could not resolve its records. This mapping may be the
                // one they were waiting for, and query_lane_data() is one-shot —
                // replay is their only second chance. apply_lane_data() re-parks
                // whatever still resolves to nothing.
                if (pending_tool_lane_data_.has_value()) {
                    std::vector<afc::LaneDataRecord> pending = std::move(*pending_tool_lane_data_);
                    pending_tool_lane_data_.reset();
                    apply_lane_data(pending);
                }

                if (tools.size() > 1 && multi_tool_warned_lanes_.insert(lane_name).second) {
                    // Logged in AFC's own order, which is not sorted.
                    std::string tool_list;
                    for (int t : tools)
                        tool_list += (tool_list.empty() ? "T" : ", T") + std::to_string(t);
                    spdlog::warn("[AMS AFC] Lane {} maps to {} tools ({}) — virtual tools (AFC "
                                 "#605); using T{}, the rest are not tracked",
                                 lane_name, tools.size(), tool_list, chosen);
                }

                // Cross-check against the T-commands AFC actually registered with
                // Klipper (AFC.maps, v1.2.0+). A lane claiming a tool that has no
                // registered command means change_tool() would send gcode the
                // firmware does not know. Diagnostic only — the lane's own map field
                // stays authoritative, since maps is absent entirely before v1.2.0.
                // Checks only the tool we actually mapped, for the same reason the
                // extras are dropped above.
                const std::string map_cmd = "T" + std::to_string(chosen);
                if (!afc_tool_cmds_.empty() &&
                    std::find(afc_tool_cmds_.begin(), afc_tool_cmds_.end(), map_cmd) ==
                        afc_tool_cmds_.end() &&
                    tool_cmd_missing_warned_.insert(chosen).second) {
                    spdlog::warn("[AMS AFC] Lane {} maps to {} but AFC registered no such command "
                                 "({} registered) — a tool change to T{} would fail",
                                 lane_name, map_cmd, afc_tool_cmds_.size(), chosen);
                }
            }
        }
    }

    if (data.hub) {
        auto [route, inserted] = lane_hub_routing_.try_emplace(lane_name, *data.hub);
        if (inserted || route->second != *data.hub) {
            route->second = *data.hub;
            if (lane_in_applied_unit(lane_name)) {
                unit_topology_stale_ = true;
            }
        }
        spdlog::trace("[AMS AFC] Lane {} hub routing: {}", lane_name, *data.hub);
    }

    // AFC names the extruder SECTION here; SlotInfo::extruder_name is documented
    // as the Klipper name and its consumers parse it as one, so resolve at this
    // boundary rather than leaving every reader to guess which it holds.
    // Dedup works either way (it compares strings), so an unanswered configfile
    // costs identity, never the grouping.
    if (data.extruder) {
        slot.extruder_name = klipper_extruder_name_unlocked(*data.extruder);
    }

    // Endless spool backup from "runout_lane"
    if (data.runout_lane) {
        if (data.runout_lane->has_value()) {
            const std::string& backup_lane = **data.runout_lane;
            int backup_idx = slots_.index_of(backup_lane);
            if (backup_idx >= 0) {
                slots_.set_backup(slot_index, backup_idx);
                spdlog::trace("[AMS AFC] Lane {} runout backup: {} (slot {})", lane_name,
                              backup_lane, backup_idx);
            }
        } else {
            slots_.set_backup(slot_index, -1);
            spdlog::trace("[AMS AFC] Lane {} runout backup: disabled", lane_name);
        }
    }
}

bool AmsBackendAfc::printer_retains_spool_info() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // ALL semantics: any lane at remember_spool = false clears on eject. A
    // lane that never reported the key is not retaining either.
    if (!every_lane_reports_remember_spool_locked()) {
        return false;
    }
    return std::all_of(lane_remember_spool_.begin(), lane_remember_spool_.end(),
                       [](const auto& entry) { return entry.second; });
}

bool AmsBackendAfc::firmware_owns_spool_retention() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return every_lane_reports_remember_spool_locked();
}

bool AmsBackendAfc::every_lane_reports_remember_spool_locked() const {
    return !lane_remember_spool_.empty() &&
           static_cast<int>(lane_remember_spool_.size()) == slots_.slot_count();
}

AmsError AmsBackendAfc::set_firmware_spool_retention(bool keep) {
    std::vector<std::string> lanes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < slots_.slot_count(); ++i) {
            lanes.push_back(slots_.name_of(i));
        }
    }
    // AFC saves the value per lane in its own config; the next status frame
    // reports it back.
    for (const auto& lane : lanes) {
        AmsError err = execute_gcode(
            fmt::format("AFC_SET_REMEMBER_SPOOL LANE={} REMEMBER_SPOOL={}", lane, keep ? 1 : 0));
        if (!err) {
            return err;
        }
    }
    return AmsErrorHelper::success();
}

void AmsBackendAfc::forget_lane_spool_locked(int slot_index, const std::string& lane_name) {
    // AFC's remember_spool is off for this lane, so AFC's eject cleared it.
    // HelixScreen clears the same lane: every record of what the spool was,
    // whoever declared it, goes, and the lane shows what AFC reports.
    spdlog::info("[AMS AFC] Lane {} (slot {}): remember_spool off, forgetting the ejected spool",
                 lane_name, slot_index);
    note_local_link_dropped_locked(slot_index);
    helix::ams::clear_persisted_override(override_store_.get(), overrides_, slot_index,
                                         backend_log_tag());
    helix::ams::reset_lane_to_machine_readings(lane_id(slot_index));
}

void AmsBackendAfc::apply_unit_hub_sensor_locked(AmsUnit& unit) const {
    // The unit object's hub list names the hubs (an OpenAMS hub is not named
    // after its unit). unit_infos_ is in AFC's order and system_info_.units
    // sorted, so the unit is matched by name, never by index. A lone unit keeps
    // the name the backend first gave it, and every hub is its own.
    const bool lone_unit = system_info_.units.size() == 1 && unit_infos_.size() == 1;
    for (const auto& uinfo : unit_infos_) {
        if (uinfo.hubs.empty() ||
            (!lone_unit && uinfo.type + " " + uinfo.name != unit.name && uinfo.name != unit.name)) {
            continue;
        }
        unit.has_hub_sensor = true;
        unit.hub_sensor_triggered =
            std::any_of(uinfo.hubs.begin(), uinfo.hubs.end(), [this](const std::string& h) {
                auto it = hub_sensors_.find(h);
                return it != hub_sensors_.end() && it->second;
            });
        return;
    }
    // Before the unit object arrives: a hub named after the unit's instance.
    for (const std::string& name : {unit.name, unit.display_name}) {
        if (auto it = hub_sensors_.find(name); it != hub_sensors_.end()) {
            unit.has_hub_sensor = true;
            unit.hub_sensor_triggered = it->second;
            return;
        }
    }
}

void AmsBackendAfc::apply_hub(const std::string& hub_name, const afc::HubDelta& data) {
    if (data.state) {
        const bool state = *data.state;
        hub_sensors_[hub_name] = state;
        spdlog::trace("[AMS AFC] Hub sensor {}: {}", hub_name, state);

        for (auto& unit : system_info_.units) {
            apply_unit_hub_sensor_locked(unit);
        }
    }

    if (data.cut) {
        hub_cut_[hub_name] = *data.cut;
        refresh_tip_method_locked();
    }

    // Kept per hub: a CANVAS's 8 mm hub at the toolhead and a Box Turtle's long bowden can
    // sit on one printer, and each slider must show and set its own hub's length.
    if (data.bowden_length) {
        hub_bowden_lengths_[hub_name] = *data.bowden_length;
        spdlog::trace("[AMS AFC] Hub {} bowden length: {}mm", hub_name, *data.bowden_length);
    }
}

std::string AmsBackendAfc::bowden_hub_unlocked(int tool_index) const {
    if (tool_index >= 0 && tool_index < static_cast<int>(extruders_.size())) {
        const std::string& ext_name = extruders_[static_cast<size_t>(tool_index)].name;
        for (const auto& unit : unit_infos_) {
            if (!unit.hubs.empty() && std::find(unit.extruders.begin(), unit.extruders.end(),
                                                ext_name) != unit.extruders.end()) {
                return unit.hubs[0];
            }
        }
    }
    return hub_names_.empty() ? std::string() : hub_names_[0];
}

std::optional<float> AmsBackendAfc::hub_bowden_length_unlocked(const std::string& hub) const {
    const auto it = hub_bowden_lengths_.find(hub);
    return it == hub_bowden_lengths_.end() ? std::nullopt : std::optional<float>(it->second);
}

void AmsBackendAfc::apply_buffer(const std::string& buffer_name, const afc::BufferDelta& data) {
    // Remember which lanes this buffer serves. AFC rebuilds the whole status
    // dict every poll but Moonraker forwards only the CHANGED keys, so a frame
    // that moves `state` alone carries no `lanes` and could not otherwise be
    // routed to a unit.
    if (data.lanes) {
        buffer_lane_names_[buffer_name] = *data.lanes;
    }

    // Accumulate into this buffer's own record, so the update is a
    // read-modify-write of what THIS buffer last reported. Reading back the
    // owning unit's copy instead would fold in whatever buffer most recently
    // claimed that unit.
    BufferHealth& health = buffer_health_[buffer_name];
    afc::apply_buffer_delta(health, data);

    spdlog::trace("[AMS AFC] Buffer {}: fault_detect={} dist={} sensitivity={} state={} "
                  "active_lane={} mult={} rot_dist={} fault_timer={}",
                  buffer_name, health.fault_detection_enabled, health.distance_to_fault,
                  health.error_sensitivity, health.state, health.active_lane, health.multiplier,
                  health.rotation_distance, health.fault_timer);

    // Buffer health lives at unit level — the buffer sits between hub and
    // toolhead, not per-lane.
    apply_buffer_health_to_units();
}

bool AmsBackendAfc::apply_oams_environment(
    const std::vector<afc::OamsEnvironmentReading>& readings) {
    for (const auto& reading : readings) {
        auto& env = oams_env_[reading.unit];
        if (reading.temperature_c) {
            env.temperature_c = *reading.temperature_c;
        }
        if (reading.humidity_pct) {
            env.humidity_pct = *reading.humidity_pct;
            env.has_humidity = true;
        }
    }
    if (readings.empty()) {
        return false;
    }
    apply_unit_environment();
    return true;
}

void AmsBackendAfc::apply_ace_unit(const AfcUnitInfo& unit_info, const afc::AceUnitDelta& data) {
    AfcAceUnit& ace = ace_units_[unit_info.type + " " + unit_info.name];
    if (ace.name.empty()) {
        ace.name = unit_info.name;
        ace.dryer = helix::ace::ace_pro_dryer_info();
    }
    if (data.dryer_status) {
        ace.has_dryer = true;
        ace.dryer.active = afc::ace_dryer_running(*data.dryer_status);
    }
    if (data.dryer_target_c) {
        ace.dryer.target_temp_c = *data.dryer_target_c;
    }
    if (data.dryer_duration_min) {
        ace.dryer.duration_min = *data.dryer_duration_min;
    }
    if (data.dryer_remaining_min) {
        ace.dryer.remaining_min = *data.dryer_remaining_min;
    }
    if (data.slot_tags) {
        ace.slot_tags = *data.slot_tags;
    }
    // The action names what the ACE does only while it is busy; at rest it is stale or empty.
    if (data.status)
        ace.busy = *data.status == "busy";
    if (data.status || data.action) {
        ace.action = ace.busy && data.action ? afc::parse_ace_action(*data.action)
                     : ace.busy              ? ace.action
                                             : std::nullopt;
    }
    if (data.temperature_c || data.humidity_pct) {
        EnvironmentData env = ace.environment.value_or(EnvironmentData{});
        if (data.temperature_c) {
            env.temperature_c = *data.temperature_c;
            ace.dryer.current_temp_c = *data.temperature_c;
        }
        if (data.humidity_pct) {
            env.humidity_pct = *data.humidity_pct;
            env.has_humidity = true;
        }
        ace.environment = env;
    }
    apply_unit_environment();
}

const AmsBackendAfc::AfcAceUnit* AmsBackendAfc::ace_unit_locked(int unit) const {
    if (unit < 0 || static_cast<size_t>(unit) >= system_info_.units.size()) {
        return nullptr;
    }
    const auto it = ace_units_.find(system_info_.units[static_cast<size_t>(unit)].name);
    return it != ace_units_.end() && it->second.has_dryer ? &it->second : nullptr;
}

DryerInfo AmsBackendAfc::get_dryer_info(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const AfcAceUnit* ace = ace_unit_locked(unit);
    return ace ? ace->dryer : DryerInfo{};
}

AmsError AmsBackendAfc::start_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    (void)fan_pct;
    auto err = check_preconditions();
    if (!err.success()) {
        return err;
    }
    std::string name;
    DryerInfo dryer;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const AfcAceUnit* ace = ace_unit_locked(unit);
        if (!ace) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        name = ace->name;
        dryer = ace->dryer;
    }
    if (!IMoonrakerAPI::is_safe_gcode_param(name)) {
        return AmsErrorHelper::invalid_parameter("unit name " + name);
    }
    const auto limits = DryerLimits::of(dryer);
    const auto verdict = classify_dryer_request(limits, temp_c, duration_min);
    if (!verdict.accepted()) {
        return dryer_refusal_error(verdict, limits);
    }
    spdlog::info("[AMS AFC] Starting ACE dryer on {}: {}°C for {} minutes", name, temp_c,
                 duration_min);
    return execute_gcode(fmt::format("AFC_ACE_DRY UNIT={} TEMP={} DURATION={}", name,
                                     static_cast<int>(temp_c), duration_min));
}

AmsError AmsBackendAfc::stop_drying(int unit) {
    std::string name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const AfcAceUnit* ace = ace_unit_locked(unit);
        if (!ace) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        name = ace->name;
    }
    if (!IMoonrakerAPI::is_safe_gcode_param(name)) {
        return AmsErrorHelper::invalid_parameter("unit name " + name);
    }
    spdlog::info("[AMS AFC] Stopping ACE dryer on {}", name);
    return execute_gcode("AFC_ACE_DRY_STOP UNIT=" + name);
}

AmsError AmsBackendAfc::update_drying(float temp_c, int duration_min, int fan_pct, int unit) {
    return restart_drying(*this, temp_c, duration_min, fan_pct, unit);
}

bool AmsBackendAfc::supports_tool_park() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return has_toolchanger_unit_locked();
}

AmsError AmsBackendAfc::do_park_active_tool() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_toolchanger_unit_locked()) {
            return AmsErrorHelper::not_supported("Tool park");
        }
        if (system_info_.mount_state == MountState::CHANGING) {
            return AmsErrorHelper::busy("tool change");
        }
        if (system_info_.mount_state != MountState::MOUNTED) {
            return AmsErrorHelper::not_loaded();
        }
    }
    // AFC's own command, never raw UNSELECT_TOOL: it also updates AFC's extruder status,
    // lane LEDs and active spool.
    spdlog::info("[AMS AFC] Parking the current tool: AFC_UNSELECT_TOOL");
    return dispatch_operation("AFC_UNSELECT_TOOL", AmsAction::UNLOADING);
}

bool AmsBackendAfc::has_toolchanger_unit_locked() const {
    return std::any_of(unit_infos_.begin(), unit_infos_.end(),
                       [](const AfcUnitInfo& u) { return u.type == "Toolchanger"; });
}

void AmsBackendAfc::refresh_carriage_can_be_empty_locked() {
    carriage_can_be_empty_ =
        has_toolchanger_unit_locked() || system_info_.mount_state != MountState::UNKNOWN;
}

bool AmsBackendAfc::fault_concerns_carriage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return toolchanger_error_;
}

bool AmsBackendAfc::head_is_mountable_locked(const std::string& klipper_name) const {
    if (!configfile_answered_) {
        return true;
    }
    // A lane parsed before configfile answered still holds the section name,
    // and AFC_SELECT_TOOL accepts either, so either one matches.
    const std::string wanted = helix::text_io::to_lower(klipper_name);
    return std::any_of(toolchanger_extruder_sections_.begin(), toolchanger_extruder_sections_.end(),
                       [&](const std::string& section) {
                           return section == wanted ||
                                  helix::text_io::to_lower(
                                      klipper_extruder_name_unlocked(section)) == wanted;
                       });
}

void AmsBackendAfc::apply_unit_environment() {
    for (auto& unit : system_info_.units) {
        const auto ace = ace_units_.find(unit.name);
        if (ace != ace_units_.end() && ace->second.environment) {
            unit.environment = ace->second.environment;
            has_unit_environment_ = true;
        }
    }
    if (oams_env_.empty()) {
        return;
    }
    const auto openams_units =
        std::count_if(unit_infos_.begin(), unit_infos_.end(),
                      [](const AfcUnitInfo& u) { return u.type == "OpenAMS"; });
    for (auto& unit : system_info_.units) {
        const AfcUnitInfo* info = nullptr;
        for (const auto& ui : unit_infos_) {
            if (ui.type == "OpenAMS" &&
                (ui.type + " " + ui.name == unit.name ||
                 (unit_infos_.size() == 1 && system_info_.units.size() == 1))) {
                info = &ui;
                break;
            }
        }
        if (!info) {
            continue;
        }
        // The sensor is named after the [AFC_OAMS] controller the unit's `oams`
        // option points at; the unit's own name is the fallback when
        // configfile has not answered, and a lone unit with a lone sensor needs
        // no name to pair them.
        const std::string unit_key = helix::text_io::to_lower(info->name);
        const auto cfg = unit_oams_names_.find(unit_key);
        auto env = oams_env_.find(cfg != unit_oams_names_.end() ? cfg->second : unit_key);
        if (env == oams_env_.end() && openams_units == 1 && oams_env_.size() == 1) {
            env = oams_env_.begin();
        }
        if (env != oams_env_.end()) {
            unit.environment = env->second;
            has_unit_environment_ = true;
        }
    }
}

void AmsBackendAfc::apply_buffer_health_to_units() {
    for (const auto& [buffer_name, health] : buffer_health_) {
        auto lanes_it = buffer_lane_names_.find(buffer_name);
        if (lanes_it == buffer_lane_names_.end()) {
            continue;
        }
        AmsUnit* unit = nullptr;
        std::string matched_lane;
        for (const auto& lane_name : lanes_it->second) {
            int lane_idx = slots_.index_of(lane_name);
            if (lane_idx < 0) {
                continue;
            }
            // One buffer per unit — first lane that resolves decides.
            unit = system_info_.get_unit_for_slot(lane_idx);
            if (unit) {
                matched_lane = lane_name;
                break;
            }
        }
        // Log the attribution only when it changes. This runs on every frame
        // carrying a buffer OR a unit object, so an unconditional line here is
        // per-buffer-per-unit spam — and it is exactly the line that has to stay
        // readable in a bundle, because a buffer landing on the wrong unit is what
        // it is there to show.
        const int resolved = unit ? unit->unit_index : -1;
        auto attribution = buffer_unit_attribution_.find(buffer_name);
        const bool changed =
            attribution == buffer_unit_attribution_.end() || attribution->second != resolved;
        buffer_unit_attribution_[buffer_name] = resolved;

        if (!unit) {
            if (changed) {
                spdlog::trace("[AMS AFC] Buffer {}: no unit resolved yet", buffer_name);
            }
            continue;
        }
        unit->buffer_health = health;
        if (changed) {
            spdlog::debug("[AMS AFC] Buffer {} health set on unit {} (via lane {})", buffer_name,
                          unit->unit_index, matched_lane);
        }
    }
}

void AmsBackendAfc::apply_extruder_object(const std::string& ext_name, bool swap_in_flight,
                                          const afc::ExtruderObjectDelta& data) {
    // Per-extruder copy, keyed so slot_has_filament_at_toolhead() can attribute a
    // trip to the lane this extruder holds. Absent fields leave the previous
    // value alone — Moonraker sends deltas, and a frame that carries only
    // lane_loaded must not silently clear the sensors.
    AfcExtruderSensors& sensors = extruder_sensors_[ext_name];

    if (data.tool_start) {
        sensors.tool_start = *data.tool_start;
    }
    if (data.tool_end) {
        sensors.tool_end = *data.tool_end;
    }
    // The pin options, read as the configfile's are: AFC publishes them raw.
    auto fitted = [](const afc::Clearable<std::string>& pin) {
        return pin->has_value() && afc::toolhead_sensor_pin_fitted(**pin);
    };
    if (data.tool_start_pin) {
        sensors.start_sensor_fitted = fitted(data.tool_start_pin);
    }
    if (data.tool_end_pin) {
        sensors.end_sensor_fitted = fitted(data.tool_end_pin);
    }
    if (data.tool_stn) {
        sensors.tool_stn = data.tool_stn;
    }
    if (data.tool_stn_unload) {
        sensors.tool_stn_unload = data.tool_stn_unload;
    }
    if (data.tool_sensor_after_extruder) {
        sensors.tool_sensor_after_extruder = data.tool_sensor_after_extruder;
    }

    // has_on_shuttle records whether we may draw any conclusion at all — "not
    // reported" and "reported false" mean very different things when deciding
    // whether a slot is current.
    if (data.on_shuttle) {
        sensors.on_shuttle = *data.on_shuttle;
        sensors.has_on_shuttle = true;
    }

    // A clear is AFC saying "nothing seated here", which is information:
    // drop the attribution. Absent is silence.
    if (data.lane_loaded) {
        sensors.lane_loaded = data.lane_loaded->value_or("");
    }

    // An entry is created for every AFC_extruder object we see so callers can
    // distinguish "tool known, nothing happening" from "tool never reported".
    // Older AFC omits the fields and leaves the defaults in place.
    {
        AfcToolState& ts = tool_states_[ext_name];
        if (data.status) {
            ts.status = *data.status;
        }
        if (data.next_pickup) {
            ts.next_pickup = *data.next_pickup;
        }
        if (data.is_standalone) {
            ts.is_standalone = *data.is_standalone;
        }
    }

    if (data.lane_loaded && data.lane_loaded->has_value()) {
        const std::string& lane = **data.lane_loaded;
        int loaded_slot = slots_.index_of(lane);
        if (loaded_slot >= 0) {
            // Tool number comes from the extruder's th_extruder_name, NOT from
            // the AFC_extruder SECTION name — AFC itself indexes on
            // `config.get("extruder_name", <section name>)` (AFC_extruder.py,
            // consumed in AFC_Toolchanger.py, both v1.2.0). The two coincide on
            // `[AFC_extruder extruder1]` and diverge on anything else, e.g.
            // `[AFC_extruder e1]\nextruder_name: extruder1`. -1 means
            // "unknown", and an unknown tool makes no attribution claim at all.
            const int ext_tool = tool_index_for_extruder_unlocked(ext_name);

            // Only update current_slot if this extruder is the active tool
            // or no authoritative source has set it yet
            bool is_active_tool = (ext_tool >= 0) && (system_info_.current_tool >= 0) &&
                                  (ext_tool == system_info_.current_tool);
            if (ext_tool < 0) {
                spdlog::trace("[AMS AFC] Extruder {}: lane_loaded={} ignored (tool number "
                              "unresolved)",
                              ext_name, lane);
            } else if (swap_in_flight) {
                // Mid-swap no head is on the carriage yet, so no lane is current.
                spdlog::trace("[AMS AFC] Extruder {}: lane_loaded={} ignored (swap in flight)",
                              ext_name, lane);
            } else if (system_info_.current_slot < 0 || is_active_tool) {
                current_lane_name_ = lane;
                system_info_.current_slot = loaded_slot;
                spdlog::trace("[AMS AFC] Extruder {} (T{}): lane_loaded={} -> slot {}", ext_name,
                              ext_tool, lane, loaded_slot);
            } else {
                spdlog::trace("[AMS AFC] Extruder {} (T{}): lane_loaded={} ignored "
                              "(active tool=T{}, current_slot={})",
                              ext_name, ext_tool, lane, system_info_.current_tool,
                              system_info_.current_slot);
            }
        }
    }

    spdlog::trace("[AMS AFC] Extruder {}: tool_start={} tool_end={} lane={}", ext_name,
                  sensors.tool_start, sensors.tool_end, current_lane_name_);
}

void AmsBackendAfc::apply_unit_object(AfcUnitInfo& unit_info, const afc::UnitObjectDelta& data) {
    if (data.lanes) {
        unit_info.lanes = *data.lanes;
    }
    if (data.extruders) {
        unit_info.extruders = *data.extruders;
    }
    if (data.hubs) {
        unit_info.hubs = *data.hubs;
    }
    if (data.buffers) {
        unit_info.buffers = *data.buffers;
    }

    refresh_unit_topology(unit_info);
    for (auto& unit : system_info_.units) {
        apply_unit_hub_sensor_locked(unit);
    }

    spdlog::debug("[AMS AFC] Unit object '{}': {} lanes, {} extruders, {} hubs, {} buffers → {}",
                  unit_info.klipper_key, unit_info.lanes.size(), unit_info.extruders.size(),
                  unit_info.hubs.size(), unit_info.buffers.size(),
                  path_topology_to_string(unit_info.topology));

    rebuild_unit_map_when_complete();
}

void AmsBackendAfc::refresh_unit_topology(AfcUnitInfo& unit_info) {
    // The per-lane "hub" field ("direct" vs hub name) is the authoritative
    // source; the extruder/hub counts decide when it is unavailable.
    afc::UnitTopology topo = afc::derive_unit_topology(
        unit_info.lanes, unit_info.extruders.size(), unit_info.hubs.size(),
        static_cast<size_t>(std::max(num_extruders_, 0)), lane_hub_routing_);
    unit_info.topology = topo.topology;
    unit_info.lane_is_hub_routed = std::move(topo.lane_is_hub_routed);
}

void AmsBackendAfc::refresh_all_unit_topologies() {
    // A MIXED unit can keep its topology while one lane moves between a hub and
    // a direct route, so the per-lane routing is compared as well.
    bool routing_changed = false;
    for (auto& unit_info : unit_infos_) {
        if (unit_info.lanes.empty())
            continue;
        const PathTopology before = unit_info.topology;
        const std::vector<bool> routed_before = unit_info.lane_is_hub_routed;
        refresh_unit_topology(unit_info);
        routing_changed = routing_changed || unit_info.topology != before ||
                          unit_info.lane_is_hub_routed != routed_before;
    }
    if (routing_changed) {
        rebuild_unit_map_when_complete();
    }
}

bool AmsBackendAfc::lane_in_applied_unit(const std::string& lane_name) const {
    return std::any_of(unit_infos_.begin(), unit_infos_.end(), [&](const AfcUnitInfo& ui) {
        return std::find(ui.lanes.begin(), ui.lanes.end(), lane_name) != ui.lanes.end();
    });
}

void AmsBackendAfc::rebuild_unit_map_when_complete() {
    // Reorganize only when ALL known units have lane data.
    // Triggering early (e.g., >=2) causes the slot registry rebuild to consume
    // stashed lane data before all units are accounted for, resulting in the
    // last-processed unit getting empty/default slot values.
    int units_with_lanes = 0;
    for (const auto& ui : unit_infos_) {
        if (!ui.lanes.empty()) {
            units_with_lanes++;
        }
    }
    if (units_with_lanes == static_cast<int>(unit_infos_.size())) {
        spdlog::debug("[AMS AFC] All {}/{} units have lane data, triggering reorganize",
                      units_with_lanes, unit_infos_.size());
        rebuild_unit_map_from_klipper();
    } else {
        spdlog::debug("[AMS AFC] Waiting for unit data: {}/{} units have lanes", units_with_lanes,
                      unit_infos_.size());
    }
}

void AmsBackendAfc::rebuild_unit_map_from_klipper() {
    unit_lane_map_.clear();
    for (const auto& ui : unit_infos_) {
        if (!ui.lanes.empty()) {
            // Use the full "Type Name" as map key for reorganize_slots
            // which uses unit names for AmsUnit::name
            std::string display_name = ui.type + " " + ui.name;
            unit_lane_map_[display_name] = ui.lanes;
        }
    }

    if (!unit_lane_map_.empty()) {
        if (!slots_.is_initialized() && !discovered_lane_names_.empty()) {
            initialize_slots(discovered_lane_names_);
        }
        if (slots_.is_initialized()) {
            reorganize_slots();

            // Set per-unit topology on AmsUnit structs from unit_infos_.
            // unit_infos_ is in AFC JSON order, system_info_.units is alphabetically sorted.
            // Must match by name, not by index.
            for (const auto& ui : unit_infos_) {
                std::string display_name = ui.type + " " + ui.name;
                for (auto& sys_unit : system_info_.units) {
                    if (sys_unit.name == display_name) {
                        sys_unit.topology = ui.topology;
                        sys_unit.lane_is_hub_routed = ui.lane_is_hub_routed;
                        // An ACE's LANE_UNLOAD stops short of its spring-loaded feeder,
                        // which keeps the strand until its lever is pressed.
                        sys_unit.unload_leaves_strand_gripped = is_ace_unit_type(ui.type);
                        // For HUB units, derive physical tool label from extruder
                        // name. An unrecognisable name leaves hub_tool_label at its
                        // -1 "absent" default rather than inventing a number.
                        // ui.extruders holds AFC SECTION names, so this must go
                        // through the resolver — parsing them directly leaves every
                        // unit at -1 on a renamed config and defeats the
                        // cross-unit nozzle merge entirely.
                        if (ui.topology == PathTopology::HUB && ui.extruders.size() == 1) {
                            const int n = tool_index_for_extruder_unlocked(ui.extruders[0]);
                            if (n >= 0) {
                                sys_unit.hub_tool_label = n;
                            }
                        }
                        break;
                    }
                }
            }

            spdlog::debug("[AMS AFC] Reorganized {} units from unit-level objects",
                          unit_infos_.size());
            if (every_unit_type(unit_infos_, &AfcUnitTypeRow::lanes_count_from_one)) {
                system_info_.lanes_count_from_zero = false;
            } else {
                system_info_.lanes_count_from_zero.reset();
            }
        }
    }
}

// Version Detection

bool AmsBackendAfc::apply_afc_version_response(const nlohmann::json& response) {
    const nlohmann::json& value = afc::database_item_value(response);
    if (!value.is_object())
        return false;

    const auto version = value.find("version");
    if (version == value.end() || !version->is_string())
        return false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        afc_version_ = version->get<std::string>();
        system_info_.version = afc_version_;
    }
    // Informational only — never gate behavior on this. AFC removed the code that
    // writes the afc-install namespace (its commit 7d20db7, #451, 2025-06-16), so
    // the value is either absent or frozen at whatever it was before that date. A
    // live BoxTurtle can report "1.0.0" while its payload proves it 1.0.32-era
    // (seen 2026-07-26). Capabilities are detected from the data itself instead.
    spdlog::info("[AMS AFC] Reported AFC version: {} (informational; capabilities are "
                 "feature-detected)",
                 afc_version_);
    return true;
}

bool AmsBackendAfc::status_has_modern_fields(const nlohmann::json& lane_status) {
    return lane_status.contains("filament_name") || lane_status.contains("multi_color_hexes") ||
           lane_status.contains("initial_weight");
}

void AmsBackendAfc::probe_feature_level(const std::string& lane_object) {
    // An explicit, UNSCOPED query — no "fields" key, so Moonraker returns the
    // whole object. This is the only way to see the v1.2.0 keys: the standing
    // subscription enumerates its fields and does not ask for them.
    if (!client_ || feature_level_checked_) {
        return;
    }
    const nlohmann::json params =
        helix::json_util::objects_params(helix::json_util::null_object({lane_object.c_str()}));

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token, lane_object](const nlohmann::json& response) {
            token.defer("AmsBackendAfc::probe_feature_level", [this, response, lane_object]() {
                const auto* lane =
                    json_util::find_path(response, "result", "status", lane_object.c_str());
                if (!lane) {
                    spdlog::debug("[AMS AFC] Feature probe: no status for '{}'", lane_object);
                    return;
                }
                std::lock_guard<std::mutex> lock(mutex_);
                check_afc_feature_level(*lane);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[AMS AFC] Feature probe query failed: {}", err.message);
        });
}

void AmsBackendAfc::check_afc_feature_level(const nlohmann::json& lane_status) {
    // Runs once, on the COMPLETE object returned by probe_feature_level()'s
    // explicit query — never on a status frame. See status_has_modern_fields().
    if (feature_level_checked_) {
        return;
    }
    feature_level_checked_ = true;

    const bool modern = status_has_modern_fields(lane_status);

    // Side effects only for a backend actually wired to a printer. An unwired
    // one is a harness fixture replaying a synthetic payload — most such
    // payloads carry none of the v1.2.0 keys and so read as legacy, which would
    // mean a config write and an upgrade toast per fixture (126 of them across
    // the [ams] suite) advising nobody to upgrade nothing.
    if (!client_) {
        spdlog::debug("[AMS AFC] Feature level probe: no client, advisory skipped");
        return;
    }

    spdlog::info("[AMS AFC] Feature level: AFC {} the v1.2.0 lane fields",
                 modern ? "publishes" : "does NOT publish");

    auto* config = Config::get_instance();
    constexpr const char* kNoticeShownKey = "/ams/afc_upgrade_notice_shown";

    if (modern) {
        // Re-arm, so a downgrade is reported again rather than silently accepted.
        if (config->get<bool>(kNoticeShownKey, false)) {
            config->set<bool>(kNoticeShownKey, false);
            config->save();
        }
        return;
    }

    if (config->get<bool>(kNoticeShownKey, false)) {
        return; // Already told them once; do not nag on every boot.
    }
    config->set<bool>(kNoticeShownKey, true);
    config->save();

    // Advisory, not an error — nothing is broken, some detail is just missing.
    // Names the version for the user's benefit even though the trigger is
    // capability: "1.2.0" is actionable, "your payload lacks filament_name" is not.
    //
    // Leads with multi-color because that is the part the upgrade uniquely buys.
    // Filament names do NOT require it when Spoolman is configured: the identity
    // cache resolves vendor/name from the lane's spool_id and
    // resolve_filament_label() already uses it, so a pre-1.2.0 lane
    // shows "LDO Industry Blue" even while being told to upgrade
    // "for filament names". Multi-color is different — the automatic lane sync
    // only ever gets multi_color_hexes from lane_data, since apply_spool_to_slot()
    // (the one path that copies Spoolman's) serves manual external-spool
    // assignment, not the AFC lane refresh.
    //
    // Deliberately not branched on is_spoolman_available(): the feature probe and
    // Spoolman discovery both land during startup with no ordering guarantee, and
    // this notice is latched to fire once ever — a mis-timed read would pin the
    // wrong variant permanently. One sentence that is true either way costs
    // nothing and cannot go stale.
    publish_history_entry(
        NoticeSeverity::INFO, lv_tr("AFC Update Available"),
        lv_tr("Upgrade to AFC 1.2.0 or newer for multi-color spools. It also adds filament "
              "names, which otherwise need Spoolman."),
        "afc_message");
}

bool AmsBackendAfc::apply_lane_data_response(const nlohmann::json& response) {
    const nlohmann::json& value = afc::database_item_value(response);
    if (!value.is_object())
        return false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        apply_lane_data(afc::parse_lane_data(value));
    }
    return true;
}

void AmsBackendAfc::detect_afc_version() {
    if (!client_) {
        spdlog::warn("[AMS AFC] Cannot detect version: client is null");
        return;
    }

    // Query Moonraker database for AFC install version
    // Method: server.database.get_item
    // Namespace: afc-install (contains {"version": "1.0.0"})
    nlohmann::json params = {{"namespace", "afc-install"}};

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "server.database.get_item", params,
        [this, token](const nlohmann::json& response) {
            // L081 Mechanism C: marshal member writes + downstream calls to main.
            token.defer("AmsBackendAfc::detect_afc_version_success",
                        [this, response]() { apply_afc_version_response(response); });
        },
        [this, token](const MoonrakerError& err) {
            // L081 Mechanism C: marshal member writes to main.
            token.defer("AmsBackendAfc::detect_afc_version_error", [this, message = err.message]() {
                spdlog::warn("[AMS AFC] Could not detect AFC version: {}", message);
                std::lock_guard<std::mutex> lock(mutex_);
                afc_version_ = "unknown";
                system_info_.version = "unknown";
                // Don't query lane_data - we'll rely on discovered lanes from capabilities
            });
        },
        0,   // default timeout
        true // silent — probe only, don't show toast or log at error level
    );
}

void AmsBackendAfc::detect_afc_commands() {
    if (!client_) {
        return;
    }

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.gcode.help", nlohmann::json::object(),
        [this, token](const nlohmann::json& response) {
            token.defer("AmsBackendAfc::detect_afc_commands_success",
                        [this, response]() { apply_gcode_help_response(response); });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[AMS AFC] Could not list gcode commands: {}", err.message);
        },
        0,   // default timeout
        true // silent: a probe, the actions it gates simply stay hidden
    );
}

bool AmsBackendAfc::apply_gcode_help_response(const nlohmann::json& response) {
    const auto has_toolhead_cal = gcode_help_lists(response, "AFC_TOOLHEAD_CALIBRATION");
    if (!has_toolhead_cal) {
        return false;
    }
    // Both lane commands are LANE-keyed mux commands, which Klipper lists once
    // under the bare name.
    const bool has_spool_temp = gcode_help_lists(response, "AFC_SET_SPOOL_TEMP").value_or(false);
    const bool has_filament_info = gcode_help_lists(response, "SET_FILAMENT_INFO").value_or(false);
    const bool has_filament_id = gcode_help_lists(response, "SET_FILAMENT_ID").value_or(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        has_toolhead_calibration_ = *has_toolhead_cal;
        has_spool_temp_command_ = has_spool_temp;
        has_filament_info_command_ = has_filament_info;
        has_filament_id_command_ = has_filament_id;
    }
    spdlog::debug("[AMS AFC] AFC_TOOLHEAD_CALIBRATION {}, AFC_SET_SPOOL_TEMP {}, "
                  "SET_FILAMENT_INFO {}, SET_FILAMENT_ID {}",
                  *has_toolhead_cal ? "available" : "not registered",
                  has_spool_temp ? "available" : "not registered",
                  has_filament_info ? "available" : "not registered",
                  has_filament_id ? "available" : "not registered");
    return true;
}

// Initial State Query

void AmsBackendAfc::query_initial_state() {
    if (!client_) {
        spdlog::warn("[AMS AFC] Cannot query initial state: client is null");
        return;
    }

    // Build list of AFC objects to query
    // We need to get the current state since we were created after the subscription
    // response was processed
    nlohmann::json objects_to_query;

    objects_to_query["AFC"] = nullptr;

    for (int i = 0; i < slots_.slot_count(); ++i) {
        std::string key = "AFC_stepper " + slots_.name_of(i);
        objects_to_query[key] = nullptr;
    }

    // Add AFC_lane objects (OpenAMS lanes use this prefix instead of AFC_stepper)
    for (int i = 0; i < slots_.slot_count(); ++i) {
        std::string key = "AFC_lane " + slots_.name_of(i);
        objects_to_query[key] = nullptr;
    }

    for (const auto& hub_name : hub_names_) {
        std::string key = "AFC_hub " + hub_name;
        objects_to_query[key] = nullptr;
    }

    // Add AFC_extruder objects (multi-extruder support)
    if (!extruder_names_.empty()) {
        for (const auto& ext_name : extruder_names_) {
            std::string key = "AFC_extruder " + ext_name;
            objects_to_query[key] = nullptr;
        }
    } else {
        // Backward compat: single extruder
        objects_to_query["AFC_extruder extruder"] = nullptr;
    }

    // Add unit-level Klipper objects (AFC_BoxTurtle, AFC_OpenAMS, AFC_vivid)
    for (const auto& unit_info : unit_infos_) {
        objects_to_query[unit_info.klipper_key] = nullptr;
    }

    spdlog::debug("[AMS AFC] Querying initial state for {} objects", objects_to_query.size());
    const nlohmann::json params = helix::json_util::objects_params(std::move(objects_to_query));

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token](const nlohmann::json& response) {
            // L081 Mechanism C: handle_status mutates members + emits events.
            token.defer("AmsBackendAfc::query_initial_state_success", [this, response]() {
                // Response structure:
                // {"jsonrpc": "2.0", "result": {"eventtime": ..., "status": {...}}, "id": ...}
                const auto* status = json_util::find_path(response, "result", "status");
                if (status && status->is_object()) {
                    handle_status(*status);
                    spdlog::info("[AMS AFC] Initial state loaded");
                } else {
                    spdlog::warn("[AMS AFC] Initial state query returned unexpected format");
                }
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[AMS AFC] Failed to query initial state: {}", err.message);
        });
}

// Lane Data Queries

void AmsBackendAfc::query_lane_data() {
    if (!client_) {
        spdlog::warn("[AMS AFC] Cannot query lane data: client is null");
        return;
    }

    // Query Moonraker database for AFC lane_data.
    //
    // The namespace is top-level "lane_data" with one key per lane — AFC's
    // send_lane_data() POSTs {"namespace":"lane_data","key":<lane>,"value":{…}}.
    // Asking for namespace "AFC" key "lane_data" fails: Moonraker
    // answers with a 404 ("Key 'lane_data' in namespace 'AFC' not found"), so that
    // query can never succeed.
    //
    // No key: fetch the whole namespace so result.value is {lane → data}, which is
    // the shape apply_lane_data expects.
    nlohmann::json params = {{"namespace", "lane_data"}};

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "server.database.get_item", params,
        [this, token](const nlohmann::json& response) {
            // L081 Mechanism C: apply_lane_data mutates members under lock; emit on main.
            token.defer("AmsBackendAfc::query_lane_data_success", [this, response]() {
                // apply_lane_data_response takes the lock; emit OUTSIDE it to
                // avoid deadlock with callbacks.
                if (apply_lane_data_response(response)) {
                    emit_event(EVENT_STATE_CHANGED);
                }
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[AMS AFC] Failed to query lane_data: {}", err.message);
        });
}

namespace {
constexpr const char* kSkewVariable = "variable_disable_skew_correction";
} // namespace

helix::ams::SkewSupport AmsBackendAfc::skew_support() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!afc_disables_skew_)
        return {};
    return {helix::ams::SkewSupport::Kind::TurnsOff, "gcode_macro _afc_global_vars", kSkewVariable};
}

AmsBackendAfc::ConfigfileTopology
AmsBackendAfc::parse_configfile_topology(const nlohmann::json& response) {
    ConfigfileTopology topo;
    auto* result = helix::json_util::find_object(response, "result");
    if (result == nullptr) {
        return topo;
    }
    auto* status = helix::json_util::find_object(*result, "status");
    if (status == nullptr) {
        return topo;
    }
    auto* configfile = helix::json_util::find_object(*status, "configfile");
    if (configfile == nullptr) {
        return topo;
    }
    auto* settings = helix::json_util::find_object(*configfile, "settings");
    if (settings == nullptr) {
        return topo;
    }
    topo.answered = true;
    topo.long_move_speeds = afc::parse_long_move_speeds(*settings);

    // Klipper lowercases both section headers and option keys in
    // configfile.settings, so `[AFC_extruder T1]` arrives as
    // "afc_extruder t1". The section suffix is matched
    // case-insensitively against the names AFC.extruders publishes.
    static constexpr const char* kExtruderPrefix = "afc_extruder ";
    static constexpr const char* kOpenamsPrefix = "afc_openams ";
    for (auto it = settings->begin(); it != settings->end(); ++it) {
        const std::string key = helix::text_io::to_lower(it.key());
        if (key == "afc_form_tip" && it.value().is_object()) {
            topo.tip_form = helix::tip::values_from_settings(it.value());
            continue;
        }
        if (key == "gcode_macro _afc_global_vars" && it.value().is_object()) {
            topo.disables_skew = it.value().contains(kSkewVariable);
            continue;
        }
        if (key == "afc" && it.value().is_object()) {
            topo.form_tip_cmd = helix::json_util::safe_string(it.value(), "form_tip_cmd");
            if (const auto* v = helix::json_util::find_member(it.value(), "tool_cut")) {
                topo.tool_cut = helix::json_util::as_bool(*v);
            }
            if (const auto* v = helix::json_util::find_member(it.value(), "form_tip")) {
                topo.form_tip = helix::json_util::as_bool(*v);
            }
#if HELIX_HAS_AMS_STATISTICS
            topo.tool_cut_threshold =
                helix::json_util::read_field<int64_t>(it.value(), "tool_cut_threshold");
#endif
            continue;
        }
        if (key.rfind(kOpenamsPrefix, 0) == 0 && it.value().is_object()) {
            const auto oams = it.value().find("oams");
            if (oams != it.value().end() && oams->is_string()) {
                topo.oams_names[key.substr(std::strlen(kOpenamsPrefix))] =
                    helix::text_io::to_lower(oams->get<std::string>());
            }
            continue;
        }
        if (key.rfind(kExtruderPrefix, 0) != 0 || !it.value().is_object()) {
            continue;
        }
        auto wired = [&](const char* option) {
            const auto pin = it.value().find(option);
            return pin != it.value().end() && pin->is_string() &&
                   afc::toolhead_sensor_pin_fitted(pin->get<std::string>());
        };
        topo.extruder_sensor_fitted[key.substr(std::strlen(kExtruderPrefix))] =
            wired("pin_tool_start") || wired("pin_tool_end");
        // Klipper tracks an option read with a None default only when it is
        // set, so presence alone says the section joined a toolchanger unit.
        if (it.value().contains("toolchanger_unit")) {
            topo.toolchanger_extruders.insert(key.substr(std::strlen(kExtruderPrefix)));
        }
        const auto name = it.value().find("extruder_name");
        if (name == it.value().end() || !name->is_string()) {
            continue;
        }
        topo.extruder_names[key.substr(std::strlen(kExtruderPrefix))] = name->get<std::string>();
    }
    return topo;
}

void AmsBackendAfc::apply_configfile_topology(ConfigfileTopology topo) {
    if (!topo.answered) {
        spdlog::debug("[AMS AFC] configfile.settings absent — AFC_extruder tool "
                      "indices stay derived from section names");
        return;
    }
    bool sensor_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        extruder_klipper_names_ = std::move(topo.extruder_names);
        refresh_heads_unlocked();
        unit_oams_names_ = std::move(topo.oams_names);
        toolchanger_extruder_sections_ = std::move(topo.toolchanger_extruders);
        long_move_speeds_ = std::move(topo.long_move_speeds);
        tip_form_values_ = topo.tip_form;
        form_tip_cmd_ = std::move(topo.form_tip_cmd);
        afc_tool_cut_setting_ = topo.tool_cut;
#if HELIX_HAS_AMS_STATISTICS
        tool_cut_threshold_ = topo.tool_cut_threshold.value_or(afc::kDefaultToolCutThreshold);
#endif
        afc_form_tip_setting_ = topo.form_tip;
        afc_disables_skew_ = topo.disables_skew;
        // What Klipper runs wins over the AFC.cfg copy and any runtime switch before it.
        if (topo.form_tip && tip_config_ && !form_tip_runtime_) {
            tip_config_->form_tip = *topo.form_tip;
            refresh_tip_method_locked();
        }
        if (!topo.extruder_sensor_fitted.empty()) {
            extruder_sensor_fitted_ = std::move(topo.extruder_sensor_fitted);
            sensor_changed = refresh_unit_toolhead_sensors_unlocked();
        }
        apply_unit_environment();
        // Settings were read. Only now does an absent extruder_name
        // mean the config lacks one rather than that we have not asked.
        configfile_answered_ = true;
        // A newly-arrived mapping can resolve a name that already
        // warned; let it warn again if it still cannot be resolved.
        extruder_tool_index_warned_.clear();
        spdlog::debug("[AMS AFC] configfile: {} AFC_extruder -> Klipper extruder names",
                      extruder_klipper_names_.size());

        // This query races the first status frames: it can land 17ms after the
        // units are first mapped, so every toolhead label would be derived from
        // names that could not be resolved yet. Redo that derivation now rather
        // than carrying wrong labels until AFC happens to push another unit frame.
        if (!extruder_klipper_names_.empty() && !unit_infos_.empty()) {
            rebuild_unit_map_from_klipper();
        }
    }
    // The units already reported the old answer; repaint now rather than at
    // the next status frame.
    if (sensor_changed)
        emit_event(EVENT_STATE_CHANGED);
}

bool AmsBackendAfc::unit_toolhead_sensor_fitted(
    const std::vector<std::string>& unit_extruders,
    const std::unordered_map<std::string, bool>& fitted) {
    bool any_unknown = unit_extruders.empty();
    for (const auto& name : unit_extruders) {
        const auto it = fitted.find(name);
        if (it == fitted.end())
            any_unknown = true;
        else if (it->second)
            return true;
    }
    if (!any_unknown)
        return false;
    if (fitted.empty())
        return true;
    const bool first = fitted.begin()->second;
    const bool agree = std::all_of(fitted.begin(), fitted.end(),
                                   [first](const auto& entry) { return entry.second == first; });
    return agree ? first : true;
}

bool AmsBackendAfc::refresh_unit_toolhead_sensors_unlocked() {
    // A unit status names AFC_extruder sections; a lane names its extruder by
    // Klipper name once configfile has answered, so map those back to sections.
    auto section_of = [this](const std::string& extruder) {
        std::string name = helix::text_io::to_lower(extruder);
        if (extruder_sensor_fitted_.count(name))
            return name;
        for (const auto& [section, klipper_name] : extruder_klipper_names_) {
            if (helix::text_io::to_lower(klipper_name) == name)
                return section;
        }
        return name;
    };

    bool changed = false;
    for (auto& unit : system_info_.units) {
        std::vector<std::string> extruders;
        auto add = [&](const std::string& extruder) {
            if (extruder.empty())
                return;
            std::string section = section_of(extruder);
            if (std::find(extruders.begin(), extruders.end(), section) == extruders.end())
                extruders.push_back(std::move(section));
        };
        for (const auto& info : unit_infos_) {
            if (info.type + " " + info.name == unit.name || info.name == unit.name) {
                for (const auto& extruder : info.extruders)
                    add(extruder);
                break;
            }
        }
        for (int i = 0; i < unit.slot_count; ++i) {
            if (const auto* entry = slots_.get(unit.first_slot_global_index + i))
                add(entry->info.extruder_name);
        }
        const bool fitted = unit_toolhead_sensor_fitted(extruders, extruder_sensor_fitted_);
        changed |= unit.has_toolhead_sensor != fitted;
        unit.has_toolhead_sensor = fitted;
    }
    return changed;
}

void AmsBackendAfc::query_afc_configfile_topology(std::function<void()> on_done) {
    if (!client_) {
        if (on_done) {
            on_done();
        }
        return;
    }

    // configfile has no sub-field selector in Moonraker — asking for "settings"
    // returns the entire resolved config. Accepted once at startup because it is
    // the only place th_extruder_name and the [AFC_Toolchanger] section are
    // observable.
    const nlohmann::json params = helix::json_util::configfile_params({"settings"});

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token, on_done](const nlohmann::json& response) {
            // WS thread: reduce the whole resolved config to a few names here so
            // the deferred body carries only those, not a copy of the DOM.
            // L081 Mechanism C: the body mutates members under mutex_.
            token.defer("AmsBackendAfc::query_afc_configfile_topology_success",
                        [this, on_done, topo = parse_configfile_topology(response)]() mutable {
                            apply_configfile_topology(std::move(topo));
                            if (on_done) {
                                on_done();
                            }
                        });
        },
        [token, on_done](const MoonrakerError& err) {
            if (on_done) {
                token.defer("AmsBackendAfc::query_afc_configfile_topology_error", on_done);
            }
            spdlog::debug("[AMS AFC] Failed to query configfile: {} — tool indices stay derived "
                          "from section names",
                          err.message);
        });
}

std::string AmsBackendAfc::klipper_extruder_name_unlocked(const std::string& section_name) const {
    // configfile-sourced th_extruder_name is authoritative — it is what AFC
    // itself indexes on, and the section name is free to be anything. Taken
    // only when it actually names an extruder: AFC accepts any value
    // containing "extruder" (AFC_extruder.py:384), so a config can carry one
    // that no numbering can read, and the section name is the better guess
    // then. Checking here rather than at each caller keeps one fallback chain.
    const auto it = extruder_klipper_names_.find(helix::text_io::to_lower(section_name));
    if (it != extruder_klipper_names_.end() && helix::tool_number_for_extruder(it->second)) {
        return it->second;
    }
    // Fall back to the section name. `[AFC_extruder extruder1]` is what AFC's
    // own docs show and what every published config uses, and on v1.1.0 (no
    // extruder_name option at all) it is the ONLY thing that exists.
    return section_name;
}

std::string AmsBackendAfc::afc_extruder_section_for_tool_unlocked(int tool_index) const {
    if (tool_index < 0) {
        return "";
    }
    for (const auto& section : extruder_names_) {
        const auto n = helix::tool_number_for_extruder(klipper_extruder_name_unlocked(section));
        if (n && *n == tool_index) {
            return section;
        }
    }
    return "";
}

int AmsBackendAfc::tool_index_for_extruder_unlocked(const std::string& ext_name) const {
    // Mirrors AFC_Toolchanger.py:231-232 (v1.2.0):
    //     name = lane.extruder_obj.th_extruder_name
    //     tool_index = 0 if name == "extruder" else int(name.replace("extruder", ""))
    // helix::tool_number_for_extruder() is that grammar, hardened and shared —
    // it is the only copy, so a toolhead cannot be numbered one way here and
    // another way in the badge or lane-attribution path.
    if (const auto n = helix::tool_number_for_extruder(klipper_extruder_name_unlocked(ext_name))) {
        return *n;
    }

    // Before configfile answers, "unresolvable" is not established. A section
    // whose name is not `extruder<N>` MUST carry extruder_name or AFC refuses
    // to start (AFC_extruder.py:384 rejects any th_extruder_name without
    // "extruder" in it), so on every machine that boots at all the answer
    // exists and has merely not arrived — the query races the first status
    // frames by milliseconds. A warning here would tell users to add an
    // option they are already required to have. query_afc_configfile_topology() clears
    // the warned set when it lands, so a config that genuinely lacks one still
    // gets told, once, with the evidence in hand.
    if (!configfile_answered_) {
        spdlog::debug("[AMS AFC] Tool number for AFC_extruder '{}' unresolved for now — "
                      "configfile.settings has not answered yet",
                      ext_name);
        return -1;
    }

    if (extruder_tool_index_warned_.insert(ext_name).second) {
        const auto it = extruder_klipper_names_.find(helix::text_io::to_lower(ext_name));
        if (it != extruder_klipper_names_.end()) {
            spdlog::warn("[AMS AFC] Cannot determine a tool number for AFC_extruder '{}': its "
                         "extruder_name is '{}', which is not a Klipper extruder object name "
                         "(expected `extruder` or `extruder<N>`). Lane attribution for this "
                         "toolhead is disabled (it is NOT being assumed to be T0).",
                         ext_name, it->second);
        } else {
            spdlog::warn("[AMS AFC] Cannot determine a tool number for AFC_extruder '{}': the "
                         "section name carries no extruder index and configfile.settings has no "
                         "extruder_name for it. Lane attribution for this toolhead is disabled "
                         "(it is NOT being assumed to be T0). Set `extruder_name: extruder<N>` in "
                         "the [AFC_extruder {}] section.",
                         ext_name, ext_name);
        }
    }
    return -1;
}

void AmsBackendAfc::apply_lane_identity(SlotInfo& slot, LaneFirmwareReadings& firmware,
                                        const afc::LaneIdentity& identity) {
    if (identity.color) {
        if (identity.color->kind == ams::ColorReadingKind::Observed) {
            slot.color_rgb = identity.color->rgb;
            firmware.cache.color_rgb = identity.color->rgb;
        } else if (identity.color->kind == ams::ColorReadingKind::Cleared) {
            slot.color_rgb = kAmsDefaultSlotColor;
            firmware.cache.color_rgb.reset();
        }
    }

    if (identity.material) {
        slot.material = *identity.material;
        if (slot.material.empty()) {
            firmware.cache.material.reset();
        } else {
            firmware.cache.material = slot.material;
        }
    }

    // Empty is a deliberate clear: clear_values() writes the name as "" on
    // eject. apply_resolved_lane() runs after this, so a user-entered name
    // still wins.
    if (identity.spool_name) {
        slot.spool_name = *identity.spool_name;
        if (slot.spool_name.empty()) {
            firmware.cache.spool_name.reset();
        } else {
            firmware.cache.spool_name = slot.spool_name;
        }
    }

    // A null spool_id unlinks; without it an ejected lane keeps reading as
    // linked and a later edit's Spoolman write aims at the wrong spool.
    // firmware.cache keeps AFC's own word on the link, which the lane model
    // resolves.
    if (identity.spool_id) {
        if (identity.spool_id->has_value()) {
            const int firmware_id = **identity.spool_id;
            slot.spoolman_id = firmware_id;
            if (firmware_id > 0) {
                firmware.cache.spoolman_id = firmware_id;
            } else {
                firmware.cache.spoolman_id.reset();
            }
        } else {
            slot.spoolman_id = 0;
            firmware.cache.spoolman_id.reset();
        }
    }

    // An empty vendor is AFC stating the lane has none (clear_values(), an
    // unlink), which takes the brand off the lane.
    if (identity.brand) {
        slot.brand = *identity.brand;
        if (identity.brand->empty()) {
            firmware.cache.brand.reset();
        } else {
            firmware.cache.brand = *identity.brand;
        }
    }
}

void AmsBackendAfc::apply_lane_data(const std::vector<afc::LaneDataRecord>& records) {
    // Two key styles, one per firmware generation:
    //   pre-virtual-tools: keyed by LANE NAME
    //     { "lane1": {"color": "#FF0000", "material": "PLA", ...}, ... }
    //   virtual-tools firmware (#832): keyed by T(n) MAPPING, one record per
    //   mapped tool (a multi-mapped lane appears once per T(n)), with no lane
    //   identity inside the record:
    //     { "T0": {"color": "#FF0000", ...}, "T5": {...}, "T16": {...} }
    //   The T(n) style is resolved through the live tool mapping — the same one
    //   the status path builds from lane "map"/"current_map".
    //
    // A key that exactly names a known lane always takes the lane-name reading:
    // lane names are user-configurable in AFC, so "T0" is ambiguous in theory —
    // but only a lane literally named T0 can hit that, and the lane-name
    // interpretation is the one every older firmware uses.

    // Classify keys and resolve each slot's record up front.
    std::vector<const afc::LaneDataRecord*> slot_records(
        slots_.is_initialized() ? static_cast<size_t>(slots_.slot_count()) : 0, nullptr);
    std::vector<std::string> lane_keys; // lane-name keys, for bootstrap only
    bool has_unresolved_tool_key = false;

    for (const auto& record : records) {
        // Lane-name reading first (see comment above).
        if (slots_.is_initialized()) {
            const int slot = slots_.index_of(record.key);
            if (slot >= 0) {
                lane_keys.push_back(record.key);
                slot_records[slot] = &record;
                continue;
            }
        }

        if (record.tool < 0) {
            // Neither a known lane name nor a tool key. Old firmware with lanes
            // we have not discovered yet — hand it to bootstrap below.
            lane_keys.push_back(record.key);
            continue;
        }

        const int slot = slots_.is_initialized() ? slots_.slot_for_tool(record.tool) : -1;
        if (slot >= 0 && firmware_mapped_lanes_.count(slots_.name_of(slot)) > 0) {
            if (!slot_records[slot]) {
                slot_records[slot] = &record;
            }
        } else {
            // No lane claims this tool (yet), or the mapping is still the
            // identity placeholder initialize_slots() seeded. Until the first
            // status frame that maps lanes, the whole payload parks: the DB
            // query is one-shot, so the record must survive for
            // apply_lane_status() to replay. After that frame it is dropped
            // (lane_data_parking_closed_).
            has_unresolved_tool_key = true;
        }
    }

    if (has_unresolved_tool_key && !lane_data_parking_closed_) {
        pending_tool_lane_data_ = records;
    } else {
        if (has_unresolved_tool_key) {
            spdlog::debug("[AMS AFC] lane_data: tool keys no mapped lane claims are dropped; "
                          "lane status already names every lane's spool");
        }
        pending_tool_lane_data_.reset();
    }

    std::sort(lane_keys.begin(), lane_keys.end(), natural_less);

    // This payload is a supplement (colours, materials, spool ids), never the
    // authority on WHICH lanes exist. Klipper's object list is. AFC empties the
    // whole lane_data namespace at the start of every PREP (AFC.py
    // delete_lane_data) and writes each lane's key back only as that lane's own
    // prep finishes (AFC_BoxTurtle.py send_lane_data), which for a BoxTurtle
    // means driving each lane motor in turn. The namespace is therefore
    // partially populated for seconds on every boot, and query_lane_data() is
    // one-shot and never retried. Resizing the registry to match it would pin a
    // 4-lane BoxTurtle to however many lanes had been written so far:
    // initialize_slots() clears discovered_lane_names_, and the status handler
    // only iterates slots that exist.
    //
    // So: only ever bootstrap an empty registry, and prefer discovery when it
    // has something to offer. Once the registry exists, leave its shape alone.
    // Tool keys NEVER bootstrap: "T0" names a tool, and slots named after tools
    // would be invisible to the status path (which iterates lanes) forever.
    //
    // By value: initialize_slots() clears discovered_lane_names_ on its way
    // out, which would dangle a reference bound to it.
    if (!slots_.is_initialized()) {
        const std::vector<std::string> initial_lanes =
            !discovered_lane_names_.empty() ? discovered_lane_names_ : lane_keys;
        if (initial_lanes.empty()) {
            return; // Nothing names a lane yet; a later payload or discovery will.
        }
        initialize_slots(initial_lanes);
        // Bootstrap may have just created the slots lane_keys names; resolve
        // those records now so the loop below can apply them.
        slot_records.assign(static_cast<size_t>(slots_.slot_count()), nullptr);
        for (const auto& record : records) {
            const int slot = record.tool < 0 ? slots_.index_of(record.key) : -1;
            if (slot >= 0) {
                slot_records[slot] = &record;
            }
        }
    }

    // What the records say about the toolhead, for the ones that carry a lane's status.
    bool any_status_stated = false;
    bool any_tool_loaded = false;
    int tool_loaded_slot = -1;

    for (int i = 0; i < slots_.slot_count(); ++i) {
        const afc::LaneDataRecord* record = slot_records[i];
        if (record == nullptr) {
            continue;
        }
        auto* entry = slots_.get_mut(i);
        if (!entry) {
            continue;
        }
        auto& slot = entry->info;

        // The same per-lane account of firmware's own word the status path
        // keeps. Both describe one lane, so they accumulate into one record: a
        // field this snapshot does not carry stands on whatever the
        // subscription last said about it, and the other way round.
        auto& firmware = lane_firmware_readings_[slots_.name_of(i)];

        apply_lane_identity(slot, firmware, record->identity);

        // Absent status keys mean unchanged: AFC's real lane_data records carry
        // none, and a default would clobber the status AFC_stepper derived.
        if (record->status) {
            slot.status = *record->status;
            any_status_stated = true;
            if (slot.status == SlotStatus::LOADED) {
                any_tool_loaded = true;
                tool_loaded_slot = i;
            }
        }

        // File what this snapshot has added to firmware's account of the lane.
        // The values come from `firmware`, never from `slot`:
        // apply_resolved_lane() below rewrites that struct with the user's own
        // declarations, and those are not readings.
        //
        // No Sensed record and no Metered one. lane_data reads no sensor, and
        // the weight comment at the end of this loop is why no weight is read
        // from it on any AFC version.
        ams::ingest(lane_id(i), firmware.cache);

        // Re-supply the user's attached identity on top of firmware truth, the
        // same way the status path does, so which path ran last never decides
        // whether an override is visible. Must follow every firmware read
        // above so the override still wins.
        prepare_lane_repaint_locked(i, slot);
        apply_resolved_lane(slot, i);

        // NO WEIGHT IS READ FROM lane_data, on any AFC version. This is deliberate.
        //
        // AFC's lane_data record carries exactly one weight key, `weight`, and it is
        // never the best source:
        //
        //   v1.1.x     key absent entirely (added to send_lane_data in v1.2.0)
        //   v1.2.0     present but STALE — cmd_SET_WEIGHT updated the lane object
        //              without publishing, so the record only refreshed when an
        //              unrelated command (SET_COLOR/SET_MATERIAL/SET_MAP/set_spoolID)
        //              happened to push afterwards. clear_lane_data() also omitted
        //              weight, so a cleared lane kept the old value forever.
        //   post-#812  fixed upstream (AFCProject/AFC-Klipper-Add-On#805): SET_WEIGHT
        //              publishes, and clearing writes weight: 0.
        //
        // The AFC_stepper subscription has carried a live `weight` since v1.1.0, and
        // apply_lane_status() reads it — so lane_data is redundant on every release
        // and actively wrong on v1.2.0. The stale and fixed forms are byte-identical
        // on the wire, so no feature detection can tell them apart; it is a
        // freshness problem, not a shape one, and AFC_VERSION is a hand-bumped
        // literal that cannot support a floor (it sat at 1.1.37 through all of v1.2.0).
        //
        // Reading it here would also race: query_lane_data() and the subscription are
        // independent async replies with no ordering guarantee, so a slow DB response
        // can land after the first status snapshot and overwrite fresh with stale.
    }

    // Records that carry no status say nothing about the toolhead, and what the status
    // subscription found there stands. On a carriage apply_mount_state() alone decides.
    if (any_status_stated && num_extruders_ <= 1 && !carriage_can_be_empty_) {
        system_info_.filament_loaded = any_tool_loaded;
    }
    // Only set current_slot as fallback when no authoritative value exists.
    // In tool changers, multiple lanes are loaded simultaneously, so the
    // first tool_loaded lane is not necessarily the active one.
    if (any_tool_loaded && system_info_.current_slot < 0) {
        system_info_.current_slot = tool_loaded_slot;
    }
    apply_bypass_to_system_info();
}

void AmsBackendAfc::apply_bypass_to_system_info() {
    // An engaged bypass selects the external spool's path with no lane behind
    // it, whatever the lanes report. Whether filament has reached the toolhead
    // is the toolhead sensor's call where one is fitted: bypass_state is a mode
    // switch, not a sensor, and stays on after the spool is pulled out.
    if (bypass_active_) {
        system_info_.current_slot = -2; // -2 = bypass mode
        const AfcExtruderSensors* head = extruder_sensors_for_lane_unlocked("");
        system_info_.filament_loaded = toolhead_sensor_known_fitted() && head != nullptr
                                           ? (head->tool_start || head->tool_end)
                                           : true;
    }
}

bool AmsBackendAfc::toolhead_sensor_known_fitted() const {
    return std::any_of(extruder_sensor_fitted_.begin(), extruder_sensor_fitted_.end(),
                       [](const auto& entry) { return entry.second; });
}

void AmsBackendAfc::apply_mount_state(bool extruder_set_active_slot, bool afc_stated_unloaded) {
    // AFC's own carriage signal, preferred where it exists
    //
    // Gated on more than one extruder. A Box Turtle has a single extruder and no
    // carriage at all; if AFC publishes on_shuttle:false there, reading it would
    // clear current_slot forever on every single-extruder machine. "No carriage"
    // and "carriage empty" are not the same claim.
    //
    // num_extruders_ rather than extruder_sensors_.size(): it comes from
    // AFC.extruders, which arrives complete in a single field and is what the
    // AFC maintainers point to for "how many toolheads does this machine have".
    // The sensor map is filled in one AFC_extruder object at a time, so early in
    // a frame it can transiently hold 1 on a six-extruder machine.
    //
    // Not consulted mid-change: toolchanger.status is the only source that knows
    // a swap is under way, and on_shuttle is momentarily false for both the
    // outgoing and incoming tool.
    if (num_extruders_ > 1 && system_info_.mount_state != MountState::CHANGING) {
        int reporters = 0;
        const AfcExtruderSensors* mounted = nullptr;
        std::string mounted_name;
        for (const auto& entry : extruder_sensors_) {
            if (!entry.second.has_on_shuttle) {
                continue;
            }
            ++reporters;
            if (entry.second.on_shuttle && mounted == nullptr) {
                mounted = &entry.second;
                mounted_name = entry.first;
            }
        }

        if (reporters > 0) {
            if (mounted == nullptr) {
                system_info_.mount_state = MountState::NONE;
                system_info_.mounted_tool = -1;
                system_info_.current_tool = -1;
                system_info_.current_slot = -1;
                system_info_.filament_loaded = false;
                return;
            }

            system_info_.mount_state = MountState::MOUNTED;
            // mounted_tool is an int for consumers that predate extruder-name
            // identity. -1 is its "unknown" value, already used by the NONE
            // branch above; defaulting to 0 here would have every extruder in
            // turn claim to be T0 on a renamed config as it is parsed.
            system_info_.mounted_tool = tool_index_for_extruder_unlocked(mounted_name);

            // The mounted extruder names its own seated lane. Precise even where
            // several lanes feed one extruder, which a lane→tool map cannot be.
            const int slot =
                mounted->lane_loaded.empty() ? -1 : slots_.index_of(mounted->lane_loaded);

            // The active tool is the seated lane's AFC tool, read from this
            // frame's slot order, and with no seated tool the head's lowest one.
            // Nothing earlier in the frame may stand in for it:
            // toolchanger.tool_number counts heads, not lanes, and a tool derived
            // from current_load names a slot index the unit objects may since
            // have regrouped (#2158). A head no lane feeds stands for no tool.
            int tool = slot >= 0 ? slots_.tool_for_slot(slot) : -1;
            if (tool < 0) {
                tool = lowest_tool_on_extruder_unlocked(mounted_name);
            }
            system_info_.current_tool = tool;

            if (slot >= 0) {
                system_info_.current_slot = slot;
                const helix::printer::SlotEntry* entry = slots_.get(slot);
                if (entry != nullptr && entry->info.status != SlotStatus::UNKNOWN) {
                    system_info_.filament_loaded = (entry->info.status == SlotStatus::LOADED);
                }
                return;
            }

            // Mounted but holding nothing: a real state, not a reason to keep a
            // stale slot from whoever was mounted before.
            system_info_.current_slot = -1;
            system_info_.filament_loaded = false;
            return;
        }
    }

    // UNKNOWN means no carriage exists (every non-toolchanger machine) or no
    // signal has arrived yet. Either way there is nothing to assert, and the
    // negotiated value stands — this is what leaves single-extruder AFC, Box
    // Turtle and friends untouched.
    if (system_info_.mount_state == MountState::UNKNOWN) {
        return;
    }

    // Mid-change the sources legitimately disagree: Klipper has already advanced
    // tool_number while the tool is still in flight. Elect nothing rather than
    // flicker through a wrong slot.
    if (system_info_.mount_state == MountState::CHANGING) {
        return;
    }

    if (system_info_.mount_state == MountState::NONE) {
        // Parked toolheads may well hold filament — that is normal on a
        // toolchanger and does NOT make any of them current. Electing the first
        // such lane latches it, because the other writers are all guarded by
        // `current_slot < 0` (#1229).
        if (system_info_.current_slot != -1 || system_info_.filament_loaded) {
            spdlog::debug("[AMS AFC] Carriage empty — clearing elected slot {} (filament_loaded "
                          "was {})",
                          system_info_.current_slot, system_info_.filament_loaded);
        }
        // A lane mapped to a parked head (AFC.current_load can still name it)
        // does not mount that head either: with every head docked no tool is
        // current.
        system_info_.current_tool = -1;
        system_info_.current_slot = -1;
        system_info_.filament_loaded = false;
        return;
    }

    // MOUNTED: the tool on the carriage decides, every frame.
    //
    // One thing outranks the lane→tool map: an attribution made from the mounted
    // extruder's own `lane_loaded` this frame. Several lanes can feed one
    // extruder (extruder2 and extruder3 on #1229's machine take two and four),
    // so the map cannot say which of them is seated — but the extruder can, and
    // does. Overriding it with slot_for_tool() reintroduces exactly the
    // wrong-lane selection of #379.
    //
    // This is not a latch: extruder_set_active_slot is recomputed
    // per frame, so it cannot pin a stale value the way `current_slot < 0` would.
    if (extruder_set_active_slot) {
        return;
    }

    // AFC said, this frame, that nothing is at the toolhead. The carriage is still
    // the authority on WHICH tool is current — mounted_tool and current_tool stand
    // — but electing its lane here would manufacture filament the firmware just
    // told us is absent. Same outcome as the "mounted but holding nothing" arm
    // above, reached by a different route: a tool can be on the carriage with an
    // empty melt zone, and current_slot = -1 is how that state is expressed
    // (#1229). Frame-scoped, so the next frame elects normally.
    //
    // Deliberately BELOW the on_shuttle arm, which returns before reaching here.
    // That arm already prefers the mounted extruder's own lane_loaded over the
    // lane→tool map — several lanes can feed one extruder, so the extruder knows
    // which is seated and a map cannot; overriding it is the wrong-lane selection
    // of #379. This check applies the SAME precedence one branch lower, where
    // on_shuttle is absent and the map is otherwise the only voice.
    if (afc_stated_unloaded) {
        // ...unless the MOUNTED extruder names a lane of its own.
        //
        // These are not two signals. AFC.current_load is a property, not a stored
        // field: AFC.py's `current` returns AFC_functions.get_current_lane(), which
        // is `tools[get_current_extruder()].lane_loaded`. So the aggregate IS the
        // mounted toolhead's lane_loaded, resolved through Klipper's active
        // extruder. When the two disagree the specific one wins, because it is the
        // same fact at a finer resolution — and a disagreement means Klipper's
        // active extruder and the toolchanger's mounted tool have not converged yet.
        //
        // Asking instead whether ANY extruder holds filament answers a different
        // question, wrongly: parked toolheads routinely grip filament on a
        // toolchanger (the premise of #1229's own "parked toolheads may well hold
        // filament" note), so that is true on essentially every real multi-tool
        // machine. The suppression would never fire in production and only look
        // fixed in a fixture with no per-extruder data.
        // extruder_sensors_ is keyed by AFC SECTION name, so this needs the
        // resolver too; parsing the key directly matches nothing on a renamed
        // config and silently takes the "no evidence" branch below every frame.
        const AfcExtruderSensors* mounted_sensors = nullptr;
        for (const auto& entry : extruder_sensors_) {
            const int tool_num = tool_index_for_extruder_unlocked(entry.first);
            if (tool_num >= 0 && tool_num == system_info_.mounted_tool) {
                mounted_sensors = &entry.second;
                break;
            }
        }

        // No per-extruder evidence at all: nothing contradicts AFC, so believe it.
        if (mounted_sensors == nullptr || mounted_sensors->lane_loaded.empty()) {
            if (system_info_.current_slot != -1 || system_info_.filament_loaded) {
                spdlog::debug("[AMS AFC] AFC reports nothing at the toolhead — mounted T{} elects "
                              "no slot (was {})",
                              system_info_.mounted_tool, system_info_.current_slot);
            }
            system_info_.current_slot = -1;
            system_info_.filament_loaded = false;
            return;
        }
    }

    if (!slots_.is_initialized() || system_info_.mounted_tool < 0) {
        return;
    }
    const int slot = slots_.slot_for_tool(system_info_.mounted_tool);
    if (slot < 0 || slot >= slots_.slot_count()) {
        // Tool is mounted but maps to no lane we know about. Say "unknown"
        // rather than keeping a stale slot from a previous mount.
        system_info_.current_slot = -1;
        system_info_.filament_loaded = false;
        return;
    }
    if (system_info_.current_slot != slot) {
        spdlog::debug("[AMS AFC] Mounted T{} -> slot {} (was {})", system_info_.mounted_tool, slot,
                      system_info_.current_slot);
    }
    system_info_.current_slot = slot;

    // Only the mounted tool's own lane can put filament in the active path — but
    // say so only when the lane's status is actually known. Deriving "not loaded"
    // from UNKNOWN would be the same error as electing a slot from no
    // information, and would clobber a value the parsers legitimately established
    // on frames that carry no per-lane data.
    const helix::printer::SlotEntry* entry = slots_.get(slot);
    if (entry != nullptr && entry->info.status != SlotStatus::UNKNOWN) {
        system_info_.filament_loaded = (entry->info.status == SlotStatus::LOADED);
    }
}

AfcLaneSensors& AmsBackendAfc::lane_sensors_for(const std::string& lane_name) {
    return lane_sensors_[lane_name];
}

const AfcLaneSensors& AmsBackendAfc::lane_sensors_for(const std::string& lane_name) const {
    static const AfcLaneSensors kUnobserved;
    auto it = lane_sensors_.find(lane_name);
    return it != lane_sensors_.end() ? it->second : kUnobserved;
}

void AmsBackendAfc::initialize_slots(const std::vector<std::string>& lane_names) {
    int lane_count = static_cast<int>(lane_names.size());

    // Initialize registry (sets is_initialized = true, creates SlotEntry per lane)
    // AFC names its units in AFC.units; until that arrives the unit is AFC's own.
    slots_.initialize("AFC", lane_names);
    lane_sensors_.clear();
    // The next lane frame states the new lanes' sensors as they stand, not as rises.
    lanes_seen_ = false;

    AmsUnit unit;
    unit.unit_index = 0;
    unit.name = "AFC";
    unit.slot_count = lane_count;
    unit.first_slot_global_index = 0;
    unit.connected = true;
    unit.has_encoder = false;     // AFC typically uses optical sensors, not encoders
    unit.has_slot_sensors = true; // AFC has per-lane sensors
    unit.has_hub_sensor = true;   // AFC hubs have filament sensors

    for (int i = 0; i < lane_count; ++i) {
        SlotInfo slot;
        slot.slot_index = i;
        slot.global_index = i;
        slot.status = SlotStatus::UNKNOWN;
        slot.mapped_tool = i; // Default 1:1 mapping
        slot.color_rgb = kAmsDefaultSlotColor;
        unit.slots.push_back(slot);
    }

    system_info_.units.clear();
    system_info_.units.push_back(unit);
    system_info_.total_slots = lane_count;
    refresh_unit_toolhead_sensors_unlocked();

    // Initialize tool-to-lane mapping (1:1 default) in the registry.
    // The registry is the single source of truth for tool mappings — lane
    // "map" fields update it, and get_system_info() reads it via
    // build_system_info(). No cached copy needed in system_info_.
    std::vector<int> default_map(lane_count);
    for (int i = 0; i < lane_count; ++i)
        default_map[i] = i;
    slots_.set_tool_map(default_map);

    // No lane has asserted a mapping yet — the identity map above is a
    // placeholder. apply_lane_data()'s T(n) join must not trust it.
    firmware_mapped_lanes_.clear();
    lane_data_parking_closed_ = false;

    discovered_lane_names_.clear();
}

void AmsBackendAfc::reorder_slots_by_name_unlocked(
    const std::vector<std::pair<std::string, std::vector<std::string>>>& unit_lanes) {
    // Every slot index system_info_ holds names a lane, and the reorder moves
    // lanes to new indices. Each one is carried across by its lane's name; a
    // negative index (none, bypass) is not a lane and stays as it is.
    std::array<int*, 4> indices = {&system_info_.current_slot, &system_info_.next_slot,
                                   &system_info_.pending_target_slot,
                                   &system_info_.operation_working_slot};
    std::array<std::string, indices.size()> names;
    for (size_t i = 0; i < indices.size(); ++i) {
        if (*indices[i] >= 0) {
            names[i] = slots_.name_of(*indices[i]);
        }
    }

    slots_.reorganize(unit_lanes);

    for (size_t i = 0; i < indices.size(); ++i) {
        if (*indices[i] >= 0) {
            *indices[i] = names[i].empty() ? -1 : slots_.index_of(names[i]);
        }
    }
}

/**
 * @brief Reorganize flat slot list into multi-unit structure using unit_lane_map_.
 *
 * Called from apply_afc_state() after the "units" JSON array has been parsed.
 * Rebuilds system_info_.units from unit_lane_map_ (unit_name → [lane_names]),
 * preserving existing slot data (colors, materials, status) by matching lane names.
 *
 * @pre mutex_ must be held by caller (via handle_status → apply_afc_state)
 * @pre slots_ must be initialized (slots exist in system_info_.units[0])
 */
void AmsBackendAfc::reorganize_slots() {
    if (unit_lane_map_.size() <= 1) {
        if (!unit_lane_map_.empty() && !system_info_.units.empty()) {
            const auto& map_name = unit_lane_map_.begin()->first;
            system_info_.units[0].name = map_name;
            for (const auto& uinfo : unit_infos_) {
                std::string full_name = uinfo.type + " " + uinfo.name;
                if (full_name == map_name) {
                    system_info_.units[0].display_name = uinfo.name;
                    break;
                }
            }
        }
        refresh_unit_toolhead_sensors_unlocked();
        apply_unit_environment();
        return;
    }

    // Sort units by their lowest lane number so physical order is preserved
    // (e.g., unit with lane0-3 before unit with lane12-15, regardless of unit name)
    std::vector<std::pair<std::string, std::vector<std::string>>> sorted_units(
        unit_lane_map_.begin(), unit_lane_map_.end());
    for (auto& [name, lanes] : sorted_units) {
        std::sort(lanes.begin(), lanes.end(), natural_less);
    }
    std::sort(sorted_units.begin(), sorted_units.end(), [](const auto& a, const auto& b) {
        int min_a = a.second.empty() ? INT_MAX : trailing_number(a.second.front());
        int min_b = b.second.empty() ? INT_MAX : trailing_number(b.second.front());
        if (min_a != min_b)
            return min_a < min_b;
        return a.first < b.first;
    });
    reorder_slots_by_name_unlocked(sorted_units);

    // Rebuild system_info_.units for the unit-level metadata the registry doesn't
    // track. This DESTROYS every AmsUnit: anything not re-derived below is gone.
    // Sensors and topology are re-derived here from hub_sensors_ / unit_infos_;
    // buffer health is re-derived after the loop from buffer_health_. Nothing here
    // is "preserved" — a field whose only writer is a status-delta parser cannot
    // be, because Moonraker forwards only changed keys and that parser may not run
    // again for minutes.
    system_info_.units.clear();
    int global_slot_offset = 0;
    int unit_idx = 0;

    for (const auto& [unit_name, lanes] : sorted_units) {
        AmsUnit unit;
        unit.unit_index = unit_idx;
        unit.name = unit_name;

        // Set pretty display name: look up just the instance name from unit_infos_
        // (e.g., "Turtle_1" instead of full "Box_Turtle Turtle_1")
        for (const auto& uinfo : unit_infos_) {
            std::string full_name = uinfo.type + " " + uinfo.name;
            if (full_name == unit_name) {
                unit.display_name = uinfo.name;
                break;
            }
        }

        unit.slot_count = static_cast<int>(lanes.size());
        unit.first_slot_global_index = global_slot_offset;
        unit.connected = true;
        unit.has_slot_sensors = true;

        // Set hub sensor state — two strategies:
        // 1. Check unit_infos_ for hub lists (OpenAMS: hub names differ from unit names)
        // 2. Fallback: direct name match in hub_sensors_ (hub name == unit name)
        unit.has_hub_sensor = false;
        unit.hub_sensor_triggered = false;
        apply_unit_hub_sensor_locked(unit);

        // Populate slots from registry entries (preserves colors, materials, etc.)
        for (int i = 0; i < unit.slot_count; ++i) {
            int gi = global_slot_offset + i;
            const auto* entry = slots_.get(gi);
            if (entry) {
                SlotInfo slot = entry->info;
                slot.slot_index = i;
                slot.global_index = gi;
                unit.slots.push_back(slot);
            } else {
                SlotInfo slot;
                slot.slot_index = i;
                slot.global_index = gi;
                slot.status = SlotStatus::UNKNOWN;
                slot.mapped_tool = gi;
                slot.color_rgb = kAmsDefaultSlotColor;
                unit.slots.push_back(slot);
            }
        }

        system_info_.units.push_back(unit);
        global_slot_offset += unit.slot_count;
        ++unit_idx;
    }

    system_info_.total_slots = global_slot_offset;

    // The units above are freshly default-constructed, so buffer_health is nullopt
    // on every one of them. Re-derive it from what AFC last reported — the buffer
    // parser will not run again until a buffer field actually changes.
    apply_buffer_health_to_units();
    refresh_unit_toolhead_sensors_unlocked();
    apply_unit_environment();

    spdlog::info("[AMS AFC] Reorganized into {} units, {} total slots", system_info_.units.size(),
                 system_info_.total_slots);
}

// Filament Operations

// check_preconditions() provided by AmsSubscriptionBackend

// execute_gcode() provided by AmsSubscriptionBackend

AmsError AmsBackendAfc::execute_gcode_notify(const std::string& gcode,
                                             const std::string& success_msg,
                                             const std::string& error_prefix,
                                             helix::SharedCallback<void()> on_success) {
    if (!api_) {
        return AmsErrorHelper::not_connected("IMoonrakerAPI not available");
    }

    spdlog::info("[AMS AFC] Executing G-code: {}", gcode);

    // Both callbacks run on the WebSocket thread; the toasts queue themselves to main.
    api_->execute_gcode(
        gcode,
        [success_msg, on_success]() {
            if (!success_msg.empty()) {
                NOTIFY_SUCCESS("{}", success_msg);
            }
            if (on_success) {
                on_success();
            }
        },
        [gcode, error_prefix](const MoonrakerError& err) {
            if (err.type == MoonrakerErrorType::TIMEOUT) {
                spdlog::warn("[AMS AFC] G-code response timed out (may still be running): {}",
                             gcode);
                if (!error_prefix.empty()) {
                    // On the main thread: a language switch there frees what lv_tr() returns.
                    helix::ui::run_on_main("AmsBackendAfc::gcode_timeout", [error_prefix]() {
                        NOTIFY_WARNING(::fmt::runtime(lv_tr("{} — response timed out")),
                                       error_prefix);
                    });
                }
            } else if (!error_prefix.empty()) {
                NOTIFY_ERROR("{}: {}", error_prefix, err.message);
            } else {
                spdlog::error("[AMS AFC] G-code failed: {} - {}", gcode, err.message);
            }
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs);

    return AmsErrorHelper::success();
}

bool AmsBackendAfc::bypass_strand_at_toolhead_locked() const {
    // A toolchanger's parked heads hold their own filament, and which head a
    // bypass strand runs to is not published, so only a single head can confirm.
    const AfcExtruderSensors* head = extruder_sensors_for_lane_unlocked("");
    return bypass_active_ && num_extruders_ <= 1 && toolhead_sensor_known_fitted() &&
           head != nullptr && (head->tool_start || head->tool_end);
}

AmsError AmsBackendAfc::lane_load_refusal_locked() const {
    // AFC's CHANGE_TOOL refuses every lane load while bypass is on ("Filament
    // loaded in bypass, not doing tool load") and returns without a G-code
    // error, and a virtual bypass stays on after its spool is pulled out.
    if (!bypass_active_) {
        return AmsErrorHelper::success();
    }
    // A hardware bypass switch reads the bypass filament itself and cannot be
    // turned off from the screen, and a strand the toolhead sensor sees must
    // come out before any lane feeds: either way the spool has to be removed.
    if (system_info_.has_hardware_bypass_sensor || bypass_strand_at_toolhead_locked()) {
        return AmsError(AmsResult::WRONG_STATE, "Lane load refused: bypass filament present",
                        lv_tr("Bypass filament is loaded"),
                        lv_tr("Remove the bypass spool from the toolhead first"));
    }
    return AmsError(AmsResult::WRONG_STATE, "Lane load refused: bypass mode is on",
                    lv_tr("Bypass mode is on"), lv_tr("Turn off bypass mode to load from a lane"));
}

AmsError AmsBackendAfc::do_load_filament(int slot_index) {
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError gate_valid = validate_slot_index_locked(slot_index);
        if (!gate_valid) {
            return gate_valid;
        }
        if (AmsError refusal = lane_load_refusal_locked(); !refusal) {
            return refusal;
        }

        const auto* entry = slots_.get(slot_index);
        if (entry && entry->info.status == SlotStatus::EMPTY) {
            return AmsErrorHelper::slot_not_available(lane_noun(), slot_index);
        }

        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                system_info_.total_slots - 1);
        }
    }

    // CHANGE_TOOL LANE={name} on every topology. AFC resolves the lane's own
    // extruder and, on a toolchanger, swaps to that head before loading. A T
    // number cannot stand in for the lane: T numbers belong to lanes, SET_MAP
    // moves them, and several lanes can feed one head.
    std::string cmd = "CHANGE_TOOL LANE=" + lane_name;

    spdlog::info("[AMS AFC] Loading from lane {} (slot {})", lane_name, slot_index);
    // The load names its incoming lane until AFC's own next_lane takes over.
    return dispatch_operation(cmd, AmsAction::LOADING, slot_index);
}

AmsError AmsBackendAfc::do_unload_filament(int slot_index) {
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!system_info_.filament_loaded) {
            return AmsErrorHelper::not_loaded();
        }

        // Resolve the requested lane so AFC unloads THAT lane, picking up its
        // tool first if it isn't the one on the shuttle (#999). slot_index < 0
        // (the default) means "unload whatever is loaded" and leaves lane_name
        // empty. An index no slot has is refused before this hook runs.
        lane_name = slots_.name_of(slot_index);
    }

    // TOOL_UNLOAD [LANE=<lane>]: with LANE, AFC selects that lane's tool and
    // unloads it from the toolhead; without it, AFC unloads the active lane.
    // The lane parameter subsumes the toolchanger case, so there is no branch
    // to AFC_UNSELECT_TOOL (which parks the active tool while ignoring the
    // requested lane).
    std::string cmd = "TOOL_UNLOAD";
    if (!lane_name.empty()) {
        cmd += " LANE=" + lane_name;
    }

    spdlog::info("[AMS AFC] Unloading: {}", cmd);
    return dispatch_operation(std::move(cmd), AmsAction::UNLOADING);
}

AmsError AmsBackendAfc::do_select_slot(int slot_index) {
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError gate_valid = validate_slot_index_locked(slot_index);
        if (!gate_valid) {
            return gate_valid;
        }

        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                system_info_.total_slots - 1);
        }
    }

    // AFC does not have a "select without load" command — only CHANGE_TOOL loads filament
    spdlog::debug("[AMS AFC] Select-only requested for lane {} (slot {}), not supported", lane_name,
                  slot_index);
    return AmsErrorHelper::not_supported("AFC does not support select without load");
}

namespace {
/// The command that changes to @p tool_number. On a toolchanger it mounts the
/// head the tool's lane feeds and moves no filament; elsewhere AFC's own T<n>,
/// which resolves the lane from the current map and swaps filament into the
/// shared path. Empty on a toolchanger whose lane names no extruder yet.
std::string tool_change_gcode(bool toolchanger, const std::string& lane_extruder, int tool_number) {
    if (toolchanger) {
        // HEAD_LABEL_OK: AFC's tool change: a toolchanger mounts the lane's extruder, any other rig
        // runs the lane's own T<n>
        return lane_extruder.empty() ? std::string() : "AFC_SELECT_TOOL TOOL=" + lane_extruder;
    }
    return "T" + std::to_string(tool_number);
}
} // namespace

std::string AmsBackendAfc::head_select_gcode(int tool) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!tool_registered_locked(tool)) {
        return {};
    }
    std::string lane_extruder;
    const int lane = lane_carrying_tool_locked(tool);
    if (const auto* entry = lane >= 0 ? slots_.get(lane) : nullptr) {
        lane_extruder = entry->info.extruder_name;
    }
    return tool_change_gcode(has_toolchanger_unit_locked(), lane_extruder, tool);
}

AmsError AmsBackendAfc::do_change_tool(int tool_number) {
    bool toolchanger = false;
    bool warn_unmountable = false;
    std::string lane_extruder;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!tool_registered_locked(tool_number)) {
            return AmsErrorHelper::tool_out_of_range(tool_number);
        }
        const int lane = lane_carrying_tool_locked(tool_number);
        if (const auto* entry = lane >= 0 ? slots_.get(lane) : nullptr) {
            lane_extruder = entry->info.extruder_name;
        }
        toolchanger = has_toolchanger_unit_locked();
        // T{n} runs CHANGE_TOOL; a toolchanger's AFC_SELECT_TOOL moves no filament.
        if (!toolchanger) {
            if (AmsError refusal = lane_load_refusal_locked(); !refusal) {
                return refusal;
            }
        }
        if (toolchanger && !lane_extruder.empty() && !head_is_mountable_locked(lane_extruder)) {
            warn_unmountable = unmountable_head_warned_.insert(lane_extruder).second;
        }
    }

    // tool_number is a T number, never a head index. On a toolchanger a tool
    // change mounts the head that T number's lane feeds and moves no filament:
    // T{n} runs AFC's CHANGE_TOOL, which unloads the current lane and loads
    // the new one, so selecting a parked head would swap filament. Filament
    // moves only through load_filament() / unload_filament().
    if (toolchanger) {
        if (lane_extruder.empty()) {
            return AmsErrorHelper::invalid_parameter(
                "T" + std::to_string(tool_number) +
                " has no lane with a known extruder; cannot choose a toolhead");
        }
        // Sent anyway: configfile is the only evidence, and a wrong refusal
        // would block mounts on a working printer, where a wrong send only
        // waits out the toolchange budget.
        if (warn_unmountable) {
            spdlog::warn("[AMS AFC] T{} feeds {}, whose AFC_extruder sets no toolchanger_unit; "
                         "AFC will not mount it and HelixScreen will wait for the tool change",
                         tool_number, lane_extruder);
        }
    }
    std::string cmd = tool_change_gcode(toolchanger, lane_extruder, tool_number);

    spdlog::info("[AMS AFC] Tool change: {}", cmd);
    // SELECTING, not LOADING: every AFC toolchanger state (ToolSwap, ToolDock,
    // ToolPickup, Moving, Restoring) maps to SELECTING, so the optimistic value
    // matches what AFC is about to echo and the operation carries the 300s
    // toolchange budget rather than the 180s load one.
    return dispatch_operation(std::move(cmd), AmsAction::SELECTING);
}

// Recovery Operations

AmsError AmsBackendAfc::recover() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Only check running_, NOT is_busy() — recovery must work even when
        // the system is stuck in a busy/error state
        if (!running_) {
            return AmsErrorHelper::not_connected("AFC backend not started");
        }
    }

    spdlog::info("[AMS AFC] Initiating recovery");
    return execute_gcode_notify("AFC_RESET", lv_tr("AFC recovery complete"),
                                lv_tr("AFC recovery failed"));
}

AmsError AmsBackendAfc::reset() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }
    }

    spdlog::info("[AMS AFC] Resetting AFC system");
    return execute_gcode_notify("AFC_RESET", lv_tr("AFC reset complete"),
                                lv_tr("AFC reset failed"));
}

void AmsBackendAfc::clear_slot_override(int slot_index) {
    // The clear's commit has already emptied AFC's own fields one by one
    // (apply_user_edit): an empty SET_SPOOL_ID runs clear_values() only when
    // AFC has Spoolman and the lane does not remember its spool.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        helix::printer::SlotEntry* entry = slots_.get_mut(slot_index);
        clear_override_locked(slot_index, entry ? &entry->info : nullptr);
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

bool AmsBackendAfc::lane_hand_feedable(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string lane = slots_.name_of(slot_index);
    for (const AfcUnitInfo& unit : unit_infos_) {
        if (std::find(unit.lanes.begin(), unit.lanes.end(), lane) != unit.lanes.end()) {
            const AfcUnitTypeRow* row = afc_unit_type_row(unit.type);
            return row && row->hand_feedable;
        }
    }
    return false;
}

std::optional<float> AmsBackendAfc::lane_hub_distance_mm(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto sensors = lane_sensors_.find(slots_.name_of(slot_index));
    if (sensors == lane_sensors_.end() || !(sensors->second.dist_hub > 0.0f)) {
        return std::nullopt;
    }
    return sensors->second.dist_hub;
}

AmsError AmsBackendAfc::move_lane(int slot_index, float distance_mm,
                                  std::function<void(bool moved)> on_done) {
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
        }
    }
    // LANE_MOVE rejects a zero distance.
    if (!std::isfinite(distance_mm) || distance_mm == 0.0f) {
        return AmsErrorHelper::command_failed("LANE_MOVE", "zero or non-finite distance");
    }
    // DISTANCE is read with get_float (AFC.py cmd_LANE_MOVE). The reply comes once
    // the move has run, or with the refusal.
    helix::SharedCallback<void(bool)> done = std::move(on_done);
    return execute_gcode(
        fmt::format("LANE_MOVE LANE={} DISTANCE={:g}", lane_name, distance_mm),
        [done]() {
            if (done) {
                done(true);
            }
        },
        [done](const MoonrakerError& err) {
            if (done) {
                // A timeout or a lost socket says nothing about a move already started.
                done(err.command_may_still_run(true));
            }
        });
}

float AmsBackendAfc::jog_travel_limit_mm(int /*slot_index*/) const {
    return kHubClearMoveMm + kJogTravelMarginMm;
}

bool AmsBackendAfc::load_completed(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string lane = slots_.name_of(slot_index);
    if (lane.empty() || toolhead_lane_ != lane) {
        return false;
    }
    // AFC's error_state stays set through the whole pause, until AFC_RESUME clears
    // it (AFC_error.py), so it says nothing about the load. The action does: a load
    // AFC finishes sets current_state Idle, one it fails marks the lane Error.
    if (system_info_.action == AmsAction::LOADING || system_info_.action == AmsAction::ERROR) {
        return false;
    }
    const auto sensors = lane_sensors_.find(lane);
    return sensors == lane_sensors_.end() || sensors->second.status != "Error";
}

std::optional<bool> AmsBackendAfc::hub_holds_filament(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto route = lane_hub_routing_.find(slots_.name_of(slot_index));
    if (route == lane_hub_routing_.end() || is_direct_route(route->second)) {
        return std::nullopt;
    }
    const auto hub = hub_sensors_.find(route->second);
    if (hub == hub_sensors_.end()) {
        return std::nullopt;
    }
    return hub->second;
}

bool AmsBackendAfc::can_recover_lane_position(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    // cmd_AFC_LANE_RESET (AFC_functions.py) retracts filament from the bowden
    // back to the hub, so it needs the hub occupied — upstream rejects with
    // "Hub is already clear while trying to reset '<lane>'" otherwise.
    //
    // SAFETY, NOT POLITENESS: the toolhead check below is broader than the
    // upstream guard, and is not redundant with it on any version.
    //
    // Through v1.2.0 (a06f14d) upstream's toolhead guard was missing its
    // `return`: it logged "Toolhead is loaded with '<lane>'" and then performed
    // the reset moves anyway, retracting the lane while the extruder still
    // gripped the filament. Reported as AFCProject/AFC-Klipper-Add-On#803,
    // fixed by their PR #814 and shipping in 1.3.0. Installs predating that —
    // including the .112 BoxTurtle (seen 2026-07-29) — still fall through.
    //
    // Even against 1.3.0 this stays: upstream reads one signal (AFC.current),
    // while toolhead_is_free_unlocked() reads three, and two of them catch the
    // post-restart desync where AFC.current is null but the extruder still
    // grips filament. See that function for the breakdown.
    if (!toolhead_is_free_unlocked()) {
        return false;
    }

    const std::string lane_name = slots_.name_of(slot_index);
    if (lane_name.empty()) {
        return false;
    }

    auto route = lane_hub_routing_.find(lane_name);
    if (route == lane_hub_routing_.end() || route->second.empty() || route->second == "direct") {
        // No hub in this lane's path — nothing to retract to.
        return false;
    }

    // AFC_hub.state is the only signal that tracks hub occupancy. The per-lane
    // loaded_to_hub field is latched at prep and never updated: it reads true on
    // every lane at once, including while the hub is demonstrably clear.
    auto hub = hub_sensors_.find(route->second);
    const bool hub_occupied = hub != hub_sensors_.end() && hub->second;
    if (!hub_occupied) {
        return false;
    }

    // The lane's own load switch must be triggered (#1187).
    //
    // cmd_AFC_LANE_RESET does NOT check this up front. It opens with an
    // unconditional move_to_hub(cur_lane, DISTANCE, MoveDirection.NEG, ...) —
    // DISTANCE defaults to 50 — and only tests raw_load_state after that move
    // plus one further short move inside the retract loop. Dispatching it at a
    // lane whose filament already sits behind its load switch therefore drags
    // that lane a further ~50mm back toward its prep sensor and drive gears
    // before erroring out, which is real damage the in-loop guard runs too late
    // to prevent. That is precisely the state a lane is left in by a failed
    // reset, so without this gate the obvious follow-up — tapping Recover again
    // on the lane that just failed — compounds it.
    //
    // It also matches cmd_AFC_RESET's own picker, which builds its candidate
    // list from lanes with raw_load_state true. AFC publishes that as `load`.
    const helix::printer::SlotEntry* entry = slots_.get(slot_index);
    if (!entry || !lane_sensors_for(entry->backend_name).load) {
        return false;
    }

    // The hub sensor is shared by every lane on the unit, so it cannot say whose
    // filament is past it. Only offer the recovery on a lane AFC itself names.
    //
    // This deliberately offers NOTHING when AFC names no lane (#1182). Offering
    // every lane would assume a wrong guess costs one harmless refusal; the
    // blind opening retract documented above is why it does not. Nor does
    // refusing strand the user: the sidebar Reset dispatches AFC_RESET, which is
    // AFC's own lane picker (cmd_AFC_RESET), and its candidate list is a better
    // answer than anything we could guess from a shared sensor.
    //
    // That picker is still not self-consistent, though, and the #803 fix leaves
    // it so: cmd_AFC_RESET filters on raw_load_state while cmd_AFC_LANE_RESET
    // requires hub_obj.state, so a lane at prep with a clear hub gets offered and
    // then errors "Hub is already clear while trying to reset '<lane>'". That
    // error latches in printer.AFC.message and re-fires for the session.
    return lane_name == active_load_lane_ && recovery_attribution_valid_unlocked();
}

bool AmsBackendAfc::toolhead_is_free_unlocked() const {
    // Callers hold mutex_.
    //
    // Deliberately does NOT read system_info_.filament_loaded. AFC publishes no
    // "filament_loaded" key; apply_afc_state() derives it from current_load, and a
    // tool changer's carriage can set it too (apply_mount_state()). Three narrower
    // signals answer "is anything claiming or blocking the toolhead" directly.
    //
    // 1. The physical toolhead sensors, every head's: signals 2 and 3 are
    //    machine-wide too. Strongest evidence and independent of any AFC
    //    bookkeeping a restart or a desync could lose.
    if (toolhead_sensor_reads_locked()) {
        return false;
    }

    // 2. AFC.current, published as current_load. This is precisely what
    //    upstream's own toolhead guard reads — cmd_AFC_LANE_RESET does
    //    `if (tool_load := self.get_current_lane_obj()) is not None`, and
    //    get_current_lane_obj() resolves self.current. Matching it keeps us
    //    aligned with the check the firmware means to make — the one that only
    //    began to actually stop anything in 1.3.0
    //    (AFCProject/AFC-Klipper-Add-On#803, their PR #814). Signals 1 and 3 are
    //    what make this predicate broader than upstream's on every version.
    if (!toolhead_lane_.empty()) {
        return false;
    }

    // 3. Per-lane tool_loaded, surfaced as SlotStatus::LOADED. AFC persists it
    //    through save_vars, so it still reads true after a restart that leaves
    //    AFC.current null — covering the desync case signal 2 would miss.
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const helix::printer::SlotEntry* entry = slots_.get(i);
        if (entry && entry->info.status == SlotStatus::LOADED) {
            return false;
        }
    }

    return true;
}

std::optional<bool> AmsBackendAfc::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return toolhead_filament_unaccounted_locked();
}

bool AmsBackendAfc::toolhead_sensor_reads_locked() const {
    return std::any_of(extruder_sensors_.begin(), extruder_sensors_.end(), [](const auto& entry) {
        return entry.second.tool_start || entry.second.tool_end;
    });
}

bool AmsBackendAfc::toolhead_filament_unaccounted_locked() const {
    // Mirror of toolhead_is_free_unlocked()'s three signals, split by
    // question: that predicate asks "is anything claiming or blocking the
    // toolhead"; this asks "is filament PRESENT while nothing claims it".
    // (1) physical sensors say present...
    if (!toolhead_sensor_reads_locked()) {
        return false; // hardware without sensors reports both false — no false positive
    }
    // Bypass on: the filament at the head is the bypass spool's.
    if (bypass_active_) {
        return false;
    }
    // (2) AFC.current names the seated lane -> accounted
    if (!toolhead_lane_.empty()) {
        return false;
    }
    // (3) any per-extruder lane_loaded names a lane -> accounted
    for (const auto& [name, s] : extruder_sensors_) {
        if (!s.lane_loaded.empty()) {
            return false;
        }
    }
    // (4) any lane's persisted tool_loaded (SlotStatus::LOADED) -> accounted
    for (int i = 0; i < slots_.slot_count(); ++i) {
        if (const auto* entry = slots_.get(i); entry && entry->info.status == SlotStatus::LOADED) {
            return false;
        }
    }
    return true;
}

bool AmsBackendAfc::recovery_attribution_valid_unlocked() const {
    // Callers hold mutex_.
    //
    // Attribution means "AFC is telling us, right now, which lane needs help".
    // Two different things can leave a name behind that is not that.
    //
    // 1. A toolchange that FAILED. active_load_lane_ prefers AFC.current_lane
    //    (= AFC.current_loading), which upstream sets at the top of TOOL_LOAD
    //    (AFC.py v1.2.0:1523) and TOOL_UNLOAD (:1948) and clears in exactly two
    //    places — set_tool_loaded() and set_tool_unloaded() — both under
    //    `if normal_toolchange:` (AFC_lane.py:1526, :1545). That is the SUCCESS
    //    path only, so a failed toolchange pins the name until the next
    //    successful one, which a user with a jammed lane cannot perform.
    //
    //    Left standing, that latch outranks Eject in decide_unload_mode(), where
    //    can_recover && attributed wins. The failure that makes someone want to
    //    eject is then the exact thing that removes the Eject button, swapping it
    //    for a lane reset that retracts toward the hub and never returns the
    //    filament to the spool.
    //
    //    The IDLE discrimination that follows from this lives in
    //    lane_recovery_is_attributed(), NOT here — see the note below.
    //
    // 2. A lane rename or unit re-init can leave active_load_lane_ naming a lane
    //    that no longer exists — initialize_slots() never touches it. A stale name
    //    is not attribution, and both the recovery gate and the UI-facing flag must
    //    read it that way or they disagree about the same lane.
    return !active_load_lane_.empty() && slots_.index_of(active_load_lane_) >= 0;
}

bool AmsBackendAfc::lane_recovery_is_attributed() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // Narrower than can_recover_lane_position()'s use of the same name, because
    // the two ask different questions of it.
    //
    //   can_recover_lane_position() asks MAY WE OFFER Recover for this lane. It
    //   needs a name so a blind opening retract cannot land on the wrong lane
    //   (#1182) — a safety gate, and a latched name still identifies the right
    //   lane, so it must keep answering true here or a genuinely stranded lane
    //   loses its recovery entirely.
    //
    //   This function asks SHOULD Recover OUTRANK Eject in decide_unload_mode().
    //   That needs the diagnosis to be live, not residue. AFC.current_loading is
    //   cleared only on the success path of a toolchange (AFC_lane.py:1526,
    //   :1545), so a FAILED one pins the name until the next successful
    //   toolchange — which a user with a jammed lane cannot perform. Treating
    //   that as a confident diagnosis means the failure that makes someone want
    //   Eject is the very thing that removes the Eject button, swapping it for a
    //   lane reset that retracts toward the hub and never returns filament to
    //   the spool.
    //
    // AFC's action discriminates: a toolchange genuinely under way (or faulted
    // into ERROR) is non-IDLE and its name describes live work. Back at IDLE the
    // name is residue, so the lane drops to the unattributed arm of the ranking —
    // Recover stays available as a last resort, it does not displace Eject.
    if (system_info_.action == AmsAction::IDLE) {
        return false;
    }
    return recovery_attribution_valid_unlocked();
}

AmsError AmsBackendAfc::recover_lane_position(int slot_index) {
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }

        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
        }
    }

    // The success line precedes the script's reply on the same connection, so the
    // watch has seen it by the time the completion runs. The handler touches only
    // the shared flag, so it is safe on the WebSocket thread and after this
    // backend is gone.
    auto succeeded = std::make_shared<std::atomic<bool>>(false);
    std::string handler;
    if (client_) {
        static std::atomic<int> s_lane_reset_watch_seq{0};
        handler = "helix_afc_lane_reset_" + std::to_string(++s_lane_reset_watch_seq);
        client_->register_method_callback(
            "notify_gcode_response", handler, [succeeded, lane_name](const nlohmann::json& msg) {
                for_each_gcode_response_line(msg, [&](const std::string& line) {
                    if (is_lane_reset_success_line(line, lane_name)) {
                        succeeded->store(true);
                    }
                });
            });
    }
    auto unwatch = [client = client_, handler]() {
        if (client && !handler.empty()) {
            client->unregister_method_callback("notify_gcode_response", handler);
        }
    };

    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_reset_in_flight_ = lane_name;
        lane_reset_handler_ = handler;
    }
    spdlog::info("[AMS AFC] Resetting lane {}", lane_name);
    AmsError sent = execute_gcode(
        "AFC_LANE_RESET LANE=" + lane_name,
        [this, lane_name, succeeded, unwatch]() {
            unwatch();
            finish_lane_reset(lane_name, succeeded->load());
        },
        [this, lane_name, unwatch](const MoonrakerError&) {
            unwatch();
            finish_lane_reset(lane_name, false);
        },
        /*silent=*/true);
    return sent;
}

bool AmsBackendAfc::is_lane_reset_success_line(const std::string& line, const std::string& lane) {
    static constexpr std::string_view kSuffix = " reset to hub";
    const std::string_view text = strip_respond_info_prefix(line);
    return !lane.empty() && text.size() >= lane.size() + kSuffix.size() &&
           text.substr(0, lane.size()) == lane &&
           text.substr(lane.size(), kSuffix.size()) == kSuffix;
}

void AmsBackendAfc::on_stopping() {
    if (client_ && !lane_reset_handler_.empty()) {
        client_->unregister_method_callback("notify_gcode_response", lane_reset_handler_);
        lane_reset_handler_.clear();
    }
}

void AmsBackendAfc::acknowledge_lane_errors(const std::vector<std::string>& lanes) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& lane : lanes) {
            auto* entry = slots_.get_mut(slots_.index_of(lane));
            if (entry && entry->info.error.has_value()) {
                acknowledged_lane_errors_.insert(lane);
                entry->info.error.reset();
            }
        }
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::rearm_acknowledged_lanes_locked(const std::string& lane) {
    auto rearm = [this](const std::string& name) {
        if (auto* entry = slots_.get_mut(slots_.index_of(name))) {
            entry->info.error = lane_error_locked(name);
        }
    };
    if (acknowledged_lane_errors_.count(lane) != 0) {
        rearm(lane);
        acknowledged_lane_errors_.erase(lane);
        return;
    }
    if (lane.empty()) {
        for (const auto& name : acknowledged_lane_errors_) {
            rearm(name);
        }
        acknowledged_lane_errors_.clear();
    }
}

std::string AmsBackendAfc::lane_named_by_locked(const std::string& message) const {
    std::string first = message.substr(0, message.find_first_of(" ,:"));
    return slots_.index_of(first) >= 0 ? first : std::string();
}

SlotError AmsBackendAfc::lane_error_locked(const std::string& lane) const {
    SlotError err;
    err.message = last_seen_message_.empty() ? "Lane error" : last_seen_message_;
    err.severity = (last_message_type_ == "warning") ? SlotError::WARNING : SlotError::ERROR;
    std::vector<std::string> lanes;
    for (int i = 0; i < slots_.slot_count(); ++i)
        lanes.push_back(slots_.name_of(i));
    err.sensor =
        faultpath::lane_sensor_at(last_seen_message_, lane, lane == current_lane_name_, lanes);
    if (err.sensor == LaneSensor::PREP && !lane_has_prep_switch(unit_infos_, lane))
        err.sensor = LaneSensor::LOAD;
    return err;
}

void AmsBackendAfc::rederive_lane_sensors_locked() {
    for (int i = 0; i < slots_.slot_count(); ++i) {
        auto* entry = slots_.get_mut(i);
        if (!entry || !entry->info.error || entry->info.error->sensor != LaneSensor::NONE)
            continue;
        const SlotError now = lane_error_locked(slots_.name_of(i));
        if (now.sensor != LaneSensor::NONE)
            entry->info.error = now;
    }
}

void AmsBackendAfc::finish_lane_reset(const std::string& lane, bool reported_success) {
    int slot_index = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lane_reset_in_flight_ == lane) {
            lane_reset_in_flight_.clear();
            lane_reset_handler_.clear();
        }
        if (!reported_success || !error_state_ || active_load_lane_ != lane) {
            spdlog::debug("[AMS AFC] Lane reset of {} settled: success={} error_state={} "
                          "current_lane='{}'",
                          lane, reported_success, error_state_, active_load_lane_);
            return;
        }
        slot_index = slots_.index_of(lane);
    }
    spdlog::info("[AMS AFC] Lane {} reset to hub; clearing the fault AFC still reports", lane);
    clear_fault(slot_index);
}

bool AmsBackendAfc::has_clearable_fault(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!lane_reset_in_flight_.empty()) {
        return false;
    }
    const std::string lane = slots_.name_of(slot_index);
    if (lane.empty()) {
        return false;
    }
    if (error_state_ && lane == active_load_lane_) {
        return true;
    }
    const auto* entry = slots_.get(slot_index);
    return entry && entry->info.error.has_value();
}

AmsError AmsBackendAfc::eject_lane(int slot_index) {
    // No gate on cmd_LANE_UNLOAD's own if/elif chain. Those conditions differ
    // across AFC versions and there is no reliable version to read (the
    // afc-install database key reports 1.0.0 on installs that are not), so any
    // copy of them here is a guess that goes stale — see
    // prestonbrown/helixscreen#1258. Send the macro and let AFC decide.
    //
    // What that costs: AFC's own refusals reach the user only as far as AFC
    // reports them. On v1.2.0 "Lane is loaded in toolhead" is a bare
    // logger.info, console only and absent from AFC.message, so it is silent
    // here. AFC's DEV branch (AFC #830) sends it as logger.warning, which
    // reaches AFC.message, and apply_afc_state() toasts it. Matching the
    // console string for v1.2.0 would re-create exactly the coupling this shed.
    //
    // refuse_if_printing() below is deliberately NOT part of that removal. It is
    // one stable predicate, the first line of cmd_LANE_UNLOAD at every AFC
    // version checked, and it is the same rule the context menu already greys the
    // button on (cold_lane_ops_refused_during_print). Dropping it here while
    // keeping it there would leave the two layers disagreeing.
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }

        if (AmsError printing = refuse_if_printing(); !printing) {
            return printing;
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }

        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                system_info_.total_slots - 1);
        }
    }

    return enqueue_lane_unload(lane_name);
}

AmsError AmsBackendAfc::enqueue_lane_unload(const std::string& lane_name) {
    bool fire_now = false;
    {
        std::lock_guard<std::mutex> lock(eject_queue_mutex_);
        if (eject_in_flight_) {
            // Avoid enqueuing duplicate consecutive entries — UI repeat-tap.
            if (pending_eject_lanes_.empty() || pending_eject_lanes_.back() != lane_name) {
                pending_eject_lanes_.push_back(lane_name);
            }
            spdlog::info("[AMS AFC] Queued LANE_UNLOAD lane={} (queue depth: {})", lane_name,
                         pending_eject_lanes_.size());
        } else {
            eject_in_flight_ = true;
            fire_now = true;
        }
    }
    if (fire_now) {
        // The queue sets no action, and AFC reports Idle between its
        // LANE_UNLOADs: the queue is the operation cancel() and Abort reach.
        set_eject_queue_running(true);
        set_ejecting_lane(lane_name);
        dispatch_lane_unload(lane_name);
    }
    return AmsErrorHelper::success();
}

void AmsBackendAfc::dispatch_lane_unload(const std::string& lane_name) {
    if (!api_) {
        spdlog::error("[AMS AFC] Cannot fire LANE_UNLOAD: api_ is null");
        on_lane_unload_done();
        return;
    }
    spdlog::info("[AMS AFC] Ejecting lane {}", lane_name);
    auto tok = lifetime_.token();
    api_->execute_gcode(
        "LANE_UNLOAD LANE=" + lane_name,
        [this, tok, lane_name]() {
            // L081 Mechanism C: on_lane_unload_done touches members under lock + redispatches.
            tok.defer("AmsBackendAfc::dispatch_lane_unload_done", [this, lane_name]() {
                spdlog::debug("[AMS AFC] LANE_UNLOAD lane={} completed", lane_name);
                on_lane_unload_done();
            });
        },
        [this, tok, lane_name](const MoonrakerError& err) {
            // L081 Mechanism C: on_lane_unload_done touches members under lock + redispatches.
            tok.defer("AmsBackendAfc::dispatch_lane_unload_error", [this, lane_name,
                                                                    err_type = err.type,
                                                                    err_msg = err.message]() {
                if (err_type == MoonrakerErrorType::TIMEOUT) {
                    spdlog::warn("[AMS AFC] LANE_UNLOAD lane={} response timed out (may still be "
                                 "running): {}",
                                 lane_name, err_msg);
                } else {
                    spdlog::error("[AMS AFC] LANE_UNLOAD lane={} failed: {}", lane_name, err_msg);
                }
                on_lane_unload_done();
            });
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs, /*silent=*/false, /*on_queued=*/nullptr,
        // The error callback logs and pumps the eject queue; it shows the user
        // nothing, so GcodeErrorRouter keeps the report for a rejected
        // LANE_UNLOAD. See include/rpc_error_policy.h.
        /*caller_surfaces_errors=*/false);
}

void AmsBackendAfc::on_lane_unload_done() {
    std::string next_lane;
    bool queue_done = false;
    {
        std::lock_guard<std::mutex> lock(eject_queue_mutex_);
        if (pending_eject_lanes_.empty()) {
            eject_in_flight_ = false;
            queue_done = true;
        } else {
            next_lane = std::move(pending_eject_lanes_.front());
            pending_eject_lanes_.pop_front();
        }
    }
    if (queue_done) {
        set_ejecting_lane(std::string());
        set_eject_queue_running(false);
        return;
    }
    set_ejecting_lane(next_lane);
    dispatch_lane_unload(next_lane);
}

void AmsBackendAfc::set_ejecting_lane(const std::string& lane_name) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int slot = lane_name.empty() ? -1 : slots_.index_of(lane_name);
        if (system_info_.operation_working_slot == slot) {
            return;
        }
        system_info_.operation_working_slot = slot;
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::set_eject_queue_running(bool running) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.hidden_operation == running) {
            return;
        }
        system_info_.hidden_operation = running;
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::on_klipper_restarted() {
    bool target_dropped = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_dispatch_action_.reset();
        ++dispatch_generation_;
        runtime_settings_.clear();
        target_dropped = system_info_.pending_target_slot >= 0;
        system_info_.pending_target_slot = -1;
    }
    AmsSubscriptionBackend::on_klipper_restarted();
    if (target_dropped) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

AmsError AmsBackendAfc::do_cancel() {
    // Drop any queued LANE_UNLOAD requests — the user wants to abort, not chain
    // through a pile of pending ejects after RESET_FAILURE. We deliberately do
    // NOT clear `eject_in_flight_`: the in-flight LANE_UNLOAD's completion
    // callback will still fire and call on_lane_unload_done(), which sees the
    // empty queue and clears the flag itself. Clearing the flag here would
    // leave us out of sync with the (still pending) callback.
    {
        std::lock_guard<std::mutex> lock(eject_queue_mutex_);
        if (!pending_eject_lanes_.empty()) {
            spdlog::info("[AMS AFC] Cancel: discarding {} queued LANE_UNLOAD request(s)",
                         pending_eject_lanes_.size());
            pending_eject_lanes_.clear();
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("AFC backend not started");
        }

        if (system_info_.action == AmsAction::IDLE) {
            return AmsErrorHelper::success(); // Nothing to cancel
        }
    }

    // AFC uses RESET_FAILURE to cancel/recover from error state
    spdlog::info("[AMS AFC] Cancelling current operation");
    return execute_gcode_notify("RESET_FAILURE", lv_tr("AFC failure reset complete"),
                                lv_tr("AFC failure reset failed"));
}

// Configuration Operations

namespace {

/// Takes the material, color and remaining weight off @p lane's pending edit,
/// leaving the rest waiting for its echo. AFC's Spoolman fetch is their one
/// writer, and the spool's record need not hold what the edit states: the edit
/// may name the type more precisely, or carry a weight Spoolman never received.
void release_fetched_fields(helix::ams::LaneId lane) {
    const auto pending = helix::ams::lane_sources(lane).pending;
    if (!pending.has_value()) {
        return;
    }
    helix::ams::Observation fetched(helix::ams::ObservationSource::Firmware);
    fetched.material = pending->material;
    fetched.color_rgb = pending->color_rgb;
    fetched.remaining_weight_g = pending->remaining_weight_g;
    if (fetched.material || fetched.color_rgb || fetched.remaining_weight_g) {
        helix::ams::echo_pending(lane, fetched);
    }
}

/// True when an edit that keeps its spool names a different record of it: a
/// filament the save repointed it to, or a vendor or name Spoolman now states.
/// Only a fetch carries those to AFC, with the temperatures and density the
/// editor never sends a linked lane. The material is left out: SET_MATERIAL
/// stores the slicer's spelling of it, which need not be Spoolman's.
bool spool_record_moved(const SlotInfo& before, const SlotInfo& after) {
    return after.spoolman_filament_id != before.spoolman_filament_id ||
           after.brand != before.brand || after.spool_name != before.spool_name;
}

/// The weight SET_WEIGHT stores for @p grams: whole grams, a half to even.
float set_weight_grams(float grams) {
    return std::nearbyint(grams);
}

/// SET_WEIGHT for a lane, in whole grams. The edit path and a weight persist
/// both send it, so they share one spelling.
std::string set_weight_command(const std::string& lane_name, float remaining_weight_g) {
    return fmt::format("SET_WEIGHT LANE={} WEIGHT={:.0f}", lane_name,
                       set_weight_grams(remaining_weight_g));
}

/// The OrcaSlicer filament preset id AFC's lane carries for @p info: the linked
/// spool's own id, else the catalog product's. A family's Generic preset is a
/// material claim the lane's own type already makes, so it is empty here.
std::string afc_filament_id(const SlotInfo& info) {
    const auto orca = helix::ams::orca_filament_id_for(
        helix::ams::user_override_from_slot_info(info, info.material, nullptr));
    return orca.generic ? std::string() : orca.id;
}

/// AFC_SET_SPOOL_TEMP for an edit that changed a stated temperature, or for any
/// edit when @p resend (AFC has just wiped the lane's), naming only the
/// temperatures the edit states, or zeroing both when it states none and the
/// lane had some; nullopt when there is nothing to send.
std::optional<std::string> spool_temp_command(const std::string& lane_name, const SlotInfo& before,
                                              const SlotInfo& after, bool resend) {
    const int extruder = after.nozzle_print_temp();
    const int bed = std::max(after.bed_temp, 0);
    const bool changed = resend || extruder != before.nozzle_print_temp() || bed != before.bed_temp;
    if (!changed) {
        return std::nullopt;
    }
    std::string gcode = "AFC_SET_SPOOL_TEMP LANE=" + lane_name;
    // An edit that states none takes the lane's away: AFC reads 0 as unset.
    if (extruder <= 0 && bed <= 0) {
        if (before.nozzle_print_temp() <= 0 && before.bed_temp <= 0) {
            return std::nullopt;
        }
        return gcode + " EXTRUDER_TEMP=0 BED_TEMP=0";
    }
    if (extruder > 0) {
        gcode += " EXTRUDER_TEMP=" + std::to_string(extruder);
    }
    if (bed > 0) {
        gcode += " BED_TEMP=" + std::to_string(bed);
    }
    return gcode;
}

} // namespace

std::string AmsBackendAfc::link_spool_refusal_locked() const {
    return afc_spoolman_configured_ == false
               ? lv_tr("AFC has no Spoolman. Set it up in Moonraker, then restart Klipper")
               : "";
}

std::string AmsBackendAfc::link_spool_refusal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return link_spool_refusal_locked();
}

void AmsBackendAfc::take_back_edit(int slot_index, uint64_t edit,
                                   const std::optional<ams::FilamentSlotOverride>& record_before,
                                   const std::string& reason) {
    const ams::LaneId lane = lane_id(slot_index);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Another command of the edit was refused first, or a newer edit stands in its place.
        if (lane_edits_[slot_index] != edit) {
            return;
        }
        ++lane_edits_[slot_index];
        if (record_before) {
            overrides_[slot_index] = *record_before;
            if (override_store_) {
                ams::save_override_async(override_store_.get(), slot_index, *record_before,
                                         backend_log_tag(), "Override", lane);
            }
        } else {
            overrides_.erase(slot_index);
            if (override_store_) {
                ams::clear_override_async(override_store_.get(), slot_index, backend_log_tag(),
                                          "Override", lane);
            }
        }
    }
    ams::withdraw_pending(lane, reason);
    repaint_slot_from_lane(slot_index);
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

AmsError AmsBackendAfc::apply_user_edit(int slot_index, const SlotInfo& info) {
    // Set when the material could not be expressed as a G-code parameter. Reported
    // after every other write has gone out, so a name AFC cannot store costs the user
    // only the material rather than the whole save — but is never silent.
    std::string rejected_material;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                system_info_.total_slots - 1);
        }

        // Capture old spoolman_id before updating for clear detection
        const SlotInfo before = entry->info;
        const int old_spoolman_id = entry->info.spoolman_id;
        const int old_mapped_tool = entry->info.mapped_tool;
        // Without Spoolman, AFC drops SET_SPOOL_ID and answers OK, so the link
        // would only time out. Refused before anything is written.
        if (const std::string refusal = link_spool_refusal_locked();
            !refusal.empty() && info.spoolman_id > 0 && info.spoolman_id != old_spoolman_id) {
            return AmsError(AmsResult::COMMAND_FAILED,
                            "AFC has no Spoolman configured; SET_SPOOL_ID would be ignored",
                            refusal, "");
        }
        if (slots_.write_edit(slot_index, info)) {
            spdlog::info("[AMS AFC] Updated slot {} info: {} {}", slot_index, info.material,
                         info.color_name);
        }

        // A Spoolman-linked lane takes its temperatures, vendor and filament name
        // from Spoolman when AFC links it (AFC_spool.py set_spoolID), and that
        // fetch lands after anything sent here, so only an unlinked lane sends them.
        const std::string& edited_lane = slots_.name_of(slot_index);
        const bool unlinked = info.spoolman_id <= 0;
        // An unlink is an empty SET_SPOOL_ID, and AFC's clear_values() then wipes
        // the lane's temperatures, vendor and filament name (unless the lane
        // remembers its spool), so whatever the edit keeps of them goes out again.
        const bool unlinking = unlinked && before.spoolman_id > 0;
        const auto temp_command = unlinked && has_spool_temp_command_
                                      ? spool_temp_command(edited_lane, before, info, unlinking)
                                      : std::nullopt;
        // SET_FILAMENT_INFO stores both; a value it cannot carry keeps both in
        // HelixScreen's own record instead.
        const bool info_sendable =
            unlinked && has_filament_info_command_ &&
            (info.brand.empty() || IMoonrakerAPI::is_safe_text_param(info.brand)) &&
            (info.firmware_filament_name().empty() ||
             IMoonrakerAPI::is_safe_text_param(info.firmware_filament_name()));
        // A vendor or name still in HelixScreen's record has never reached AFC, so
        // it goes out once, edited or not, before the record lets go of it.
        const auto prior_record = overrides_.find(slot_index);
        const bool record_holds_info =
            prior_record != overrides_.end() &&
            (!prior_record->second.brand.empty() || !prior_record->second.spool_name.empty());
        // What a refused write puts back.
        const std::optional<ams::FilamentSlotOverride> record_before =
            prior_record != overrides_.end() ? std::make_optional(prior_record->second)
                                             : std::nullopt;
        const uint64_t edit = ++lane_edits_[slot_index];
        const bool info_changed =
            info.brand != before.brand ||
            info.firmware_filament_name() != before.firmware_filament_name() || record_holds_info ||
            unlinking;

        // Record the user's identity in the override store as well. AFC cannot
        // hold total_weight / color name / filament+vendor ids at all, nor a
        // vendor or filament name without SET_FILAMENT_INFO, and the fields it
        // DOES hold get cleared by its own clear_values() on eject.
        if (info_sendable) {
            SlotInfo recorded = info;
            recorded.brand.clear();
            recorded.spool_name.clear();
            persist_user_record_locked(slot_index, recorded, info.material);
        } else {
            persist_user_record_locked(slot_index, info);
        }

        // Persistence is never version-gated. These SET_* commands have existed
        // since well before any version we would recognize, and the version string
        // is not a usable signal (AFC stopped writing it — see
        // apply_afc_version_response). Skipping gcode on an unrecognized version
        // silently bypasses AFC for spool assignment (#644).
        std::string lane_name = slots_.name_of(slot_index);
        if (!lane_name.empty()) {
            // SET_SPOOL_ID makes AFC fetch the spool from Spoolman and take its
            // material, color and remaining weight (AFC_spool.py set_spoolID),
            // on some AFC versions after anything sent here. It goes out when
            // the edit binds a spool or the spool's record moved, and AFC is
            // then those fields' one writer, so this edit sends none of them.
            const bool fetch_spool = info.spoolman_id > 0 && (info.spoolman_id != old_spoolman_id ||
                                                              spool_record_moved(before, info));
            // AFC copies the lane's material into lane_data, where the slicer
            // matches it verbatim. A linked lane's material is the Spoolman
            // filament's, which records the type the slicer knows ("ABS" for
            // "ABS+") and keeps the variant in its name, so SET_MATERIAL says
            // the same. An unlinked lane has no other store, so it keeps the
            // precise type. A name that cannot be sent is refused whole.
            const std::string afc_material =
                info.spoolman_id > 0 && IMoonrakerAPI::is_safe_material_param(info.material)
                    ? filament::slicer_material(info.material)
                    : info.material;
            // A command Klipper refused never reached AFC, so its echo is not
            // coming: the edit is taken back whole, HelixScreen's own record
            // included, and the lane shows what AFC holds. A TIMEOUT may
            // still land, so it waits for the echo or the pending timeout. Deferred off the
            // callback's thread: apply_user_edit holds mutex_ across the
            // dispatches.
            const auto tok = lifetime_.token();
            const auto send = [&](const std::string& command) {
                execute_gcode(
                    command, nullptr,
                    [tok, this, slot_index, edit, record_before,
                     command](const MoonrakerError& err) {
                        if (err.type == MoonrakerErrorType::TIMEOUT) {
                            return;
                        }
                        spdlog::warn("[AMS AFC] lane {} edit refused at {}: {}", slot_index + 1,
                                     command, err.message);
                        tok.defer("AmsBackendAfc::apply_user_edit.refused",
                                  [this, slot_index, edit, record_before, message = err.message]() {
                                      take_back_edit(slot_index, edit, record_before, message);
                                  });
                    });
            };

            // Spoolman ID FIRST — both branches of AFC's set_spoolID() rewrite the
            // lane's material/color/weight/temps, so this must precede our own
            // writes or it clobbers them:
            //   valid id  -> AFC fetches the spool from Spoolman and overwrites
            //               material, color, weight, temps, density, diameter
            //   empty id  -> AFC runs clear_values() and wipes all of the above
            // Emitting it last makes a single save set the data and then destroy it,
            // which is why an edit needs two passes to stick.

            if (fetch_spool) {
                send(fmt::format("SET_SPOOL_ID LANE={} SPOOL_ID={}", lane_name, info.spoolman_id));
            } else if (info.spoolman_id == 0 && old_spoolman_id > 0) {
                // The empty id is AFC's unlink. A lane with remember_spool
                // keeps its id through it (prestonbrown/helixscreen#1717), and
                // then shows what AFC holds once the pending unlink times out.
                send(fmt::format("SET_SPOOL_ID LANE={} SPOOL_ID=", lane_name));
            }

            // A field AFC already holds as the edit states it, that the lane
            // shows the same way (no write of ours still on its way), and that no
            // empty SET_SPOOL_ID is about to wipe, is not sent again.
            const auto held = ams::lane_sources(lane_id(slot_index)).firmware;
            const bool keeps_fields = !(info.spoolman_id == 0 && old_spoolman_id > 0);
            const bool color_held = keeps_fields && held && held->color_rgb &&
                                    *held->color_rgb == (info.color_rgb & 0xFFFFFF) &&
                                    (before.color_rgb & 0xFFFFFF) == (info.color_rgb & 0xFFFFFF);
            const bool material_held = keeps_fields && held && held->material &&
                                       *held->material == afc_material &&
                                       before.material == info.material;
            // A field the edit empties is emptied on AFC, as clear_values()
            // leaves it: an empty COLOR stores a bare '#', and a zero weight
            // beside no material reads as unknown.
            const bool emptied = !fetch_spool && info.material.empty();

            // A deliberate pure black (#000000) dispatches to AFC; the
            // "no color reading" sentinel does not.
            if (!fetch_spool && ams::is_declarable_color(info.color_rgb) && !color_held) {
                char color_hex[8];
                snprintf(color_hex, sizeof(color_hex), "%06X", info.color_rgb & 0xFFFFFF);
                send(fmt::format("SET_COLOR LANE={} COLOR={}", lane_name, color_hex));
            } else if (!fetch_spool && !ams::is_declarable_color(info.color_rgb) &&
                       ams::is_declarable_color(before.color_rgb)) {
                send(fmt::format("SET_COLOR LANE={} COLOR=", lane_name));
            }

            // Material (validate to prevent command injection). The material
            // charset is deliberately wider than an identifier's: `PLA+`,
            // `PA6-CF` and `Silk PLA` are all in our own filament database, and
            // gating this on is_safe_gcode_param() drops every one of them.
            if (fetch_spool) {
                // The lane shows what AFC takes from Spoolman.
                release_fetched_fields(lane_id(slot_index));
            } else if (emptied && !before.material.empty()) {
                send(fmt::format("SET_MATERIAL LANE={} MATERIAL=", lane_name));
            } else if (!material_held && !afc_material.empty() &&
                       IMoonrakerAPI::is_safe_material_param(afc_material)) {
                send(fmt::format("SET_MATERIAL LANE={} MATERIAL={}", lane_name,
                                 IMoonrakerAPI::gcode_param_value(afc_material)));
            } else if (!material_held && !info.material.empty()) {
                spdlog::warn("[AMS AFC] Skipping SET_MATERIAL - unsafe characters in: {}",
                             info.material);
                rejected_material = info.material;
            }

            // AFC meters the weight down while it prints, so only a weight the edit
            // moved goes out, or one the empty SET_SPOOL_ID just wiped.
            const bool weight_held =
                keeps_fields && before.remaining_weight_g == info.remaining_weight_g;
            if (!fetch_spool && !weight_held && info.remaining_weight_g > 0) {
                send(set_weight_command(lane_name, info.remaining_weight_g));
                // A weight AFC metered down holds a fraction the write drops.
                restate_pending_as_stored(slot_index, std::nullopt, std::string(),
                                          set_weight_grams(info.remaining_weight_g));
            } else if (emptied && info.remaining_weight_g <= 0 && before.remaining_weight_g > 0) {
                send(set_weight_command(lane_name, 0.0f));
            }

            if (temp_command) {
                send(*temp_command);
            }
            // An empty value clears that field on AFC.
            if (info_sendable && info_changed) {
                const auto quoted = [](const std::string& v) {
                    return v.empty() ? std::string() : IMoonrakerAPI::quoted_gcode_param_value(v);
                };
                send(fmt::format("SET_FILAMENT_INFO LANE={} VENDOR={} NAME={}", lane_name,
                                 quoted(info.brand), quoted(info.firmware_filament_name())));
            }

            // The Orca filament id, where AFC has a lane field for it. Only an
            // id the edit changed goes out, or one AFC just wiped (a spool fetch
            // rewrites the lane, an unlink runs clear_values()). An empty id
            // clears the field.
            if (has_filament_id_command_) {
                const std::string filament_id = afc_filament_id(info);
                const bool wiped = fetch_spool || unlinking;
                if (filament_id != afc_filament_id(before) || (wiped && !filament_id.empty())) {
                    if (filament_id.empty() || IMoonrakerAPI::is_safe_gcode_param(filament_id)) {
                        send(fmt::format("SET_FILAMENT_ID LANE={} FILAMENT_ID={}", lane_name,
                                         filament_id));
                    } else {
                        spdlog::warn("[AMS AFC] Skipping SET_FILAMENT_ID - unsafe id: {}",
                                     filament_id);
                    }
                }
            }

            // Tool mapping (lane → tool number) via SET_MAP.
            // Mirrors set_tool_mapping() but is reachable from the slot edit modal,
            // which routes all changes through apply_user_edit().
            if (info.mapped_tool != old_mapped_tool && info.mapped_tool >= 0 &&
                !firmware_maps_tools_per_print_.load(std::memory_order_relaxed) &&
                !afc_multiple_tool_mapping_) {
                execute_gcode(fmt::format("SET_MAP LANE={} MAP=T{}", lane_name, info.mapped_tool));
            }
        }
    }

    // Emit OUTSIDE the lock to avoid deadlock with callbacks
    emit_event(kEventSlotChanged, std::to_string(slot_index));

    if (!rejected_material.empty()) {
        // Every other write above has already gone out, the spool id included.
        return AmsErrorHelper::material_not_sendable(rejected_material, /*rest_saved=*/true);
    }

    return AmsErrorHelper::success();
}

std::optional<helix::ams::TagReading>
AmsBackendAfc::lane_rfid_tag_locked(const std::string& lane_name) const {
    if (const auto cfs = cfs_lane_tags_.find(lane_name); cfs != cfs_lane_tags_.end()) {
        return cfs->second;
    }
    int slot = -1;
    const AfcAceUnit* ace = ace_slot_of_locked(lane_name, slot);
    if (!ace || slot < 0 || static_cast<size_t>(slot) >= ace->slot_tags.size()) {
        return std::nullopt;
    }
    return ace->slot_tags[static_cast<size_t>(slot)];
}

const AmsBackendAfc::AfcAceUnit* AmsBackendAfc::ace_slot_of_locked(const std::string& lane_name,
                                                                   int& slot) const {
    slot = -1;
    for (const auto& unit : unit_infos_) {
        const auto lane = std::find(unit.lanes.begin(), unit.lanes.end(), lane_name);
        if (lane == unit.lanes.end()) {
            continue;
        }
        const auto ace = ace_units_.find(unit.type + " " + unit.name);
        if (ace == ace_units_.end()) {
            return nullptr;
        }
        const auto position = lane_unit_positions_.find(lane_name);
        slot = position != lane_unit_positions_.end() ? position->second - 1
                                                      : static_cast<int>(lane - unit.lanes.begin());
        return &ace->second;
    }
    return nullptr;
}

bool AmsBackendAfc::refresh_lane_motion_locked() {
    bool changed = false;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        auto* entry = slots_.get_mut(i);
        if (!entry) {
            continue;
        }
        const auto sensors = lane_sensors_.find(entry->backend_name);
        const bool known = sensors != lane_sensors_.end();
        int slot = -1;
        const AfcAceUnit* ace = ace_slot_of_locked(entry->backend_name, slot);
        // A lane motor stages a spool just inserted.
        const auto staging_ends = prep_staging_ends_locked(entry->backend_name);
        const bool staging = staging_ends && std::chrono::steady_clock::now() < *staging_ends;
        // AFC leaves a lane Ejecting when its eject stops short (a standalone extruder's, or one
        // that raised); only a busy AFC is winding it back.
        std::string status = known ? sensors->second.status : std::string();
        if (status == "Ejecting" && !ams_action_is_busy(system_info_.action))
            status.clear();
        const LaneMotion motion = lane_motion_for(
            afc::lane_drive(status, staging, ace ? ace->action : std::nullopt, slot),
            known && (sensors->second.prep || sensors->second.load));
        if (entry->info.motion != motion) {
            entry->info.motion = motion;
            changed = true;
        }
    }
    return changed;
}

std::string AmsBackendAfc::tag_lane_name(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.name_of(slot_index);
}

std::optional<helix::ams::TagReading> AmsBackendAfc::tag_reading(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const SlotInfo* slot = slot_info_locked(slot_index);
    if (!slot) {
        return std::nullopt;
    }
    // Only what the spool's tag states. A TD-1 measurement is the slot's scan
    // (SlotInfo::scanned_color_rgb), which the editor offers on its own row.
    helix::ams::TagReading reading =
        lane_rfid_tag_locked(slots_.name_of(slot_index)).value_or(helix::ams::TagReading{});
    if (reading.empty()) {
        return std::nullopt;
    }
    return reading;
}

#if HELIX_HAS_AMS_DEVICE_EXTRAS
const char* AmsBackendAfc::next_spool_refusal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.spoolman_url.empty()) {
        return TR_NOOP("AFC has no Spoolman. Set it up in Moonraker, then restart Klipper");
    }
    return nullptr;
}

AmsError AmsBackendAfc::assign_next_spool(int spool_id) {
    if (spool_id < 0) {
        return AmsErrorHelper::not_supported("Spool id " + std::to_string(spool_id));
    }
    if (spool_id == 0) {
        return execute_gcode("SET_NEXT_SPOOL_ID");
    }
    if (const char* refusal = next_spool_refusal()) {
        return AmsErrorHelper::not_supported(refusal);
    }
    return execute_gcode(fmt::format("SET_NEXT_SPOOL_ID SPOOL_ID={}", spool_id));
}
#endif // HELIX_HAS_AMS_DEVICE_EXTRAS

void AmsBackendAfc::persist_slot_weight(int slot_index, float remaining_weight_g,
                                        float total_weight_g) {
    std::string lane_name;
    AmsSubscriptionBackend::persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_name = slots_.name_of(slot_index);
    }
    // AFC keeps a lane's weight itself, and SET_WEIGHT is the one SET_* command
    // a meter has anything to say to.
    if (!lane_name.empty() && remaining_weight_g > 0) {
        execute_gcode(set_weight_command(lane_name, remaining_weight_g));
    }
}

AmsError AmsBackendAfc::can_set_tool_mapping(int tool_number, int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return can_set_tool_mapping_locked(tool_number, slot_index);
}

bool AmsBackendAfc::tool_registered_locked(int tool_number) const {
    if (tool_number < 0) {
        return false;
    }
    if (afc_tool_cmds_.empty()) {
        // AFC registers a T<n> for every tool in every lane's map, and the
        // default map gives the lanes T0 up to one less than the lane count.
        return tool_number < slots_.slot_count() || lane_carrying_tool_locked(tool_number) >= 0;
    }
    // HEAD_LABEL_OK: matches a lane's own T<n> macro against AFC's registered commands
    const std::string cmd = "T" + std::to_string(tool_number);
    return std::any_of(afc_tool_cmds_.begin(), afc_tool_cmds_.end(), [&cmd](const std::string& c) {
        return c.size() == cmd.size() &&
               std::equal(c.begin(), c.end(), cmd.begin(), [](char a, char b) {
                   return std::toupper(static_cast<unsigned char>(a)) == b;
               });
    });
}

int AmsBackendAfc::lane_carrying_tool_locked(int tool_number) const {
    for (int i = 0; tool_number >= 0 && i < slots_.slot_count(); ++i) {
        const auto* entry = slots_.get(i);
        if (entry && entry->info.mapped_tool == tool_number) {
            return i;
        }
    }
    for (const auto& [lane_name, tools] : lane_map_tools_) {
        if (std::find(tools.begin(), tools.end(), tool_number) != tools.end()) {
            return slots_.index_of(lane_name);
        }
    }
    return -1;
}

AmsError AmsBackendAfc::can_set_tool_mapping_locked(int tool_number, int slot_index) const {
    if (firmware_maps_tools_per_print_.load(std::memory_order_relaxed)) {
        return AmsErrorHelper::not_supported("The firmware maps tools per print");
    }
    // AFC_REMOVE_MAPPING would move a tool cleanly but deletes its T macro from
    // Klipper, so the tool is never moved on the user's behalf.
    if (afc_multiple_tool_mapping_) {
        return AmsError(AmsResult::NOT_SUPPORTED,
                        "AFC multiple tool mapping is on: SET_MAP adds the tool to the lane "
                        "without moving the lane's own",
                        lv_tr("Multiple tool mapping is on in AFC, so tools are assigned there"),
                        lv_tr("Use AFC's mapping commands to add or move a tool"), slot_index);
    }
    if (!tool_registered_locked(tool_number)) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    return validate_slot_index_locked(slot_index);
}

AmsError AmsBackendAfc::set_tool_mapping_impl(int tool_number, int slot_index) {
    std::string lane_name; // Declare outside lock for use after release
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (auto err = can_set_tool_mapping_locked(tool_number, slot_index); !err.success()) {
            return err;
        }

        // AFC's SET_MAP swaps the two lanes' maps: the lane giving up the tool
        // takes the target lane's. Modeled here so a loop moving tools one at a
        // time finds the displaced tool still on a lane.
        const int giving_lane = lane_carrying_tool_locked(tool_number);
        const int displaced_tool = slots_.tool_for_slot(slot_index);
        slots_.set_tool_mapping(slot_index, tool_number);
        if (giving_lane >= 0 && giving_lane != slot_index && displaced_tool >= 0 &&
            displaced_tool != tool_number) {
            slots_.set_tool_mapping(giving_lane, displaced_tool);
        }

        lane_name = slots_.name_of(slot_index);
    }

    // AFC may use a G-code command to set tool mapping
    // This varies by AFC version/configuration
    if (!lane_name.empty()) {
        std::string cmd = fmt::format("SET_MAP LANE={} MAP=T{}", lane_name, tool_number);
        spdlog::info("[AMS AFC] Mapping T{} to lane {} (slot {})", tool_number, lane_name,
                     slot_index);
        return execute_gcode(cmd);
    }

    return AmsErrorHelper::success();
}

#if HELIX_HAS_TOOL_MAP_EDITOR
AmsError AmsBackendAfc::apply_tool_mapping_batch(const std::vector<int>& target) {
    int lanes = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lanes = slots_.slot_count();
    }
    for (int lane = 0; lane < lanes; ++lane) {
        const auto wanted = std::find(target.begin(), target.end(), lane);
        if (wanted == target.end()) {
            continue;
        }
        const int tool = static_cast<int>(wanted - target.begin());
        int holder = -1;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            holder = slots_.tool_for_slot(lane);
        }
        if (holder == tool) {
            continue;
        }
        AmsError result = set_tool_mapping_impl(tool, lane);
        if (!result.success()) {
            return result;
        }
    }
    return AmsErrorHelper::success();
}
#endif // HELIX_HAS_TOOL_MAP_EDITOR

// Bypass Mode Operations

AmsError AmsBackendAfc::enable_bypass() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }

        if (!helix::bypass_available_for(system_info_)) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This AFC system does not support bypass mode"), "");
        }

        // Explicit precondition, not a redundant guard. AmsSubscriptionBackend::
        // execute_gcode() is fire-and-forget — it returns success before Klipper
        // answers and passes silent=true — so a bypass request with filament at
        // the toolhead would report success and change nothing. Refusing here is
        // what makes allows_implicit_chaining() == false safe: the sidebar does
        // not unload on AFC's behalf, so AFC has to give the answer (#1229).
        if (system_info_.filament_loaded) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is loaded at the toolhead. Unload it before enabling "
                                  "bypass."),
                            "");
        }
    }

    // AFC enables bypass via filament sensor control.
    // Sensor name depends on hardware vs virtual bypass:
    //   Hardware: "filament_switch_sensor bypass"
    //   Virtual:  "filament_switch_sensor virtual_bypass"
    const char* sensor = system_info_.has_hardware_bypass_sensor ? "bypass" : "virtual_bypass";
    spdlog::info("[AMS AFC] Enabling bypass mode (sensor={})", sensor);
    return execute_gcode(fmt::format("SET_FILAMENT_SENSOR SENSOR={} ENABLE=1", sensor));
}

AmsError AmsBackendAfc::disable_bypass() {
    const char* sensor = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("AFC backend not started");
        }

        if (!bypass_active_) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not active",
                            lv_tr("Bypass mode is not currently active"), "");
        }

        // With bypass off AFC would feed a lane into the strand still in the
        // toolhead, so the strand comes out first, as enable_bypass() asks.
        if (bypass_strand_at_toolhead_locked()) {
            return AmsError(AmsResult::WRONG_STATE, "Unload bypass filament first",
                            lv_tr("Bypass filament is at the toolhead. Unload it before turning "
                                  "off bypass."),
                            "");
        }

        sensor = system_info_.has_hardware_bypass_sensor ? "bypass" : "virtual_bypass";
    }

    spdlog::info("[AMS AFC] Disabling bypass mode (sensor={})", sensor);
    return execute_gcode(fmt::format("SET_FILAMENT_SENSOR SENSOR={} ENABLE=0", sensor));
}

bool AmsBackendAfc::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bypass_active_;
}

AmsError AmsBackendAfc::can_load_lane(int /*slot_index*/) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A strand the toolhead sensor confirms is plan_load()'s BypassLoaded
    // refusal, which reads the same filament_loaded.
    if (bypass_strand_at_toolhead_locked()) {
        return AmsErrorHelper::success();
    }
    return lane_load_refusal_locked();
}

// Endless Spool Operations

helix::printer::EndlessSpoolCapabilities AmsBackendAfc::get_endless_spool_capabilities() const {
    // AFC has no global on/off switch: a lane either names a runout lane or it
    // does not, so the feature is On whenever it is present. Editing is per-slot
    // via SET_RUNOUT, one lane at a time, with no side effects on other lanes.
    // provider stays empty: AFC implements this itself, there is no optional
    // package to name.
    return {.availability = helix::printer::EndlessSpoolAvailability::Available,
            .enabled = helix::printer::EndlessSpoolEnabled::On,
            .editability = helix::printer::EndlessSpoolEditability::PerSlot};
}

// Tool Mapping Operations

std::vector<int> AmsBackendAfc::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tool_mapping_unlocked();
}

int AmsBackendAfc::lowest_tool_on_extruder_unlocked(const std::string& ext_name) const {
    const std::string klipper_name = klipper_extruder_name_unlocked(ext_name);
    const std::vector<int> mapping = tool_mapping_unlocked();
    for (size_t tool = 0; tool < mapping.size(); ++tool) {
        const helix::printer::SlotEntry* entry = slots_.get(mapping[tool]);
        if (entry != nullptr && !entry->info.extruder_name.empty() &&
            entry->info.extruder_name == klipper_name) {
            return static_cast<int>(tool);
        }
    }
    return -1;
}

std::vector<int> AmsBackendAfc::tool_mapping_unlocked() const {
    std::vector<int> mapping = slots_.build_system_info().tool_to_slot_map;
    // The extras of a multi-tool lane run that lane too.
    for (const auto& [lane_name, tools] : lane_map_tools_) {
        const int slot = slots_.index_of(lane_name);
        if (slot < 0) {
            continue;
        }
        for (const int tool : tools) {
            if (tool < 0) {
                continue;
            }
            if (static_cast<size_t>(tool) >= mapping.size()) {
                mapping.resize(static_cast<size_t>(tool) + 1, -1);
            }
            if (mapping[static_cast<size_t>(tool)] < 0) {
                mapping[static_cast<size_t>(tool)] = slot;
            }
        }
    }
    return mapping;
}

uint64_t AmsBackendAfc::firmware_tool_mapping_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.firmware_mapping_generation();
}

helix::printer::EndlessSpoolConfig AmsBackendAfc::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return helix::printer::endless_spool_config_from_edges(slots_.backup_edges());
}

AmsError AmsBackendAfc::apply_endless_spool_backup(int slot_index, int backup_slot) {
    std::string lane_name;
    std::string backup_lane_name;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Ranges are the base's job; this only resolves names. A registry that
        // has not caught up with the slot count the base validated against still
        // yields an empty name, which the injection screen below rejects.
        lane_name = slots_.name_of(slot_index);
        if (backup_slot >= 0) {
            backup_lane_name = slots_.name_of(backup_slot);
        }
    }

    // Validate lane names to prevent command injection. Empty counts as unsafe:
    // `SET_RUNOUT LANE=` is a malformed command, not a no-op.
    if (lane_name.empty() || !IMoonrakerAPI::is_safe_gcode_param(lane_name)) {
        spdlog::warn("[AMS AFC] Unsafe lane name characters in endless spool config");
        return AmsError(AmsResult::MAPPING_ERROR, "Invalid lane name",
                        lv_tr("Lane name contains invalid characters"),
                        lv_tr("Check AFC configuration"));
    }
    if (backup_slot >= 0 &&
        (backup_lane_name.empty() || !IMoonrakerAPI::is_safe_gcode_param(backup_lane_name))) {
        spdlog::warn("[AMS AFC] Unsafe backup lane name characters");
        return AmsError(AmsResult::MAPPING_ERROR, "Invalid backup lane name",
                        lv_tr("Backup lane name contains invalid characters"),
                        lv_tr("Check AFC configuration"));
    }

    // Build and send G-code command
    // AFC uses: SET_RUNOUT LANE=<name> RUNOUT=<name|NONE>
    std::string gcode;
    if (backup_slot >= 0) {
        gcode = fmt::format("SET_RUNOUT LANE={} RUNOUT={}", lane_name, backup_lane_name);
        spdlog::info("[AMS AFC] Setting endless spool backup: {} -> {}", lane_name,
                     backup_lane_name);
    } else {
        gcode = fmt::format("SET_RUNOUT LANE={} RUNOUT=NONE", lane_name);
        spdlog::info("[AMS AFC] Disabling endless spool backup for {}", lane_name);
    }

    AmsError result = execute_gcode(gcode);
    if (!result.success()) {
        // Leave the registry alone: the printer did not take the change, and a
        // desynced mirror would render an arrow the hardware will not honour.
        return result;
    }
    // Optimistic mirror so the arrows and the dropdown update before the next
    // AFC status frame lands; that frame is authoritative and will overwrite it.
    std::lock_guard<std::mutex> lock(mutex_);
    slots_.set_backup(slot_index, backup_slot);
    return result;
}

AmsError AmsBackendAfc::reset_tool_mappings() {
    spdlog::info("[AMS AFC] Resetting tool mappings");

    // RUNOUT=no keeps the endless-spool lanes out of the reset on both macro
    // generations. The name flipped in #832 and the old one is DEREGISTERED
    // there, so guessing wrong is an "unknown command" error, not a no-op —
    // hence the presence-detected latch rather than a version floor.
    const char* macro = afc_reset_mapping_renamed_ ? "AFC_RESET_MAPPING" : "RESET_AFC_MAPPING";
    AmsError result = execute_gcode(fmt::format("{} RUNOUT=no", macro));

    // Tool mapping will be refreshed from next status update
    return result;
}

// reset_endless_spool() is not overridden: AFC has no command that resets only
// the runout lanes, and the "loop the setter with -1" fallback is
// AmsBackend::reset_endless_spool() for every editable backend.

// AFC Config File Management

void AmsBackendAfc::load_afc_configs() {
    if (configs_loading_.load() || configs_loaded_.load()) {
        return;
    }

    if (!api_) {
        spdlog::warn("[AMS AFC] Cannot load configs: IMoonrakerAPI is null");
        return;
    }

    configs_loading_ = true;

    // Create managers if not yet created (share lifetime token for callback safety)
    if (!afc_config_) {
        afc_config_ = std::make_unique<AfcConfigManager>(api_, lifetime_.token(), "AFC/AFC.cfg");
    }

    // Track completion of AFC.cfg and the unit files
    auto loads_remaining = std::make_shared<std::atomic<int>>(2);

    // Callbacks from download_file run on the libhv background thread.
    // configs_loaded_ is std::atomic<bool> — the store (release) after both loads complete
    // synchronizes-with the load (acquire) in get_device_actions() on the main thread,
    // ensuring all parser writes are visible before the main thread reads them.
    auto token = lifetime_.token();
    auto check_done = [this, token, loads_remaining]() {
        // L081 Mechanism C: download_file callbacks run on libhv bg thread.
        // Decrement the atomic on bg (it's a shared_ptr, safe), but marshal
        // the member writes + update_tip_method_from_config() + event emit to main.
        if (loads_remaining->fetch_sub(1) != 1) {
            return;
        }
        token.defer("AmsBackendAfc::load_afc_configs_done", [this]() {
            // Every load complete — release barrier ensures parser state is visible
            configs_loading_.store(false, std::memory_order_relaxed);
            configs_loaded_.store(true, std::memory_order_release);
            spdlog::info("[AMS AFC] Config files loaded");

            // Detect tip method from AFC config.
            // MARKER(AFCProject/AFC-Klipper-Add-On#863): parse configs until
            // upstream exposes tool_cut/form_tip in get_status(), then read
            // the status field instead.
            update_tip_method_from_config();

            emit_event(EVENT_STATE_CHANGED);
        });
    };

    afc_config_->load("AFC/AFC.cfg", [check_done](bool ok, const std::string& err) {
        if (!ok) {
            spdlog::warn("[AMS AFC] Failed to load AFC.cfg: {}", err);
        }
        check_done();
    });

    load_afc_unit_configs(check_done);
}

void AmsBackendAfc::update_tip_method_from_config() {
    std::lock_guard<std::mutex> lock(mutex_);
    tip_config_ = std::nullopt;
    service_step_config_ = std::nullopt;
    if (afc_config_ && afc_config_->is_loaded()) {
        const auto& parser = afc_config_->parser();
        ServiceStepConfig service;
        service.poop = parser.get_bool("AFC", "poop", false);
        service.wipe = parser.get_bool("AFC", "wipe", false);
        service.kick = parser.get_bool("AFC", "kick", false);
        service_step_config_ = service;
        TipConfig cfg;
        // Toolhead cutting (pin-based cutter at the nozzle) from the [AFC] section.
        cfg.tool_cut = parser.get_bool("AFC", "tool_cut", false);
        // Hub cutting from [AFC_hub *] sections in AFC.cfg or a unit file; the hub's own
        // status names it too once it arrives (apply_hub()).
        cfg.hub_cut = any_config_hub_cuts();
        cfg.form_tip = parser.get_bool("AFC", "form_tip", false);
        tip_config_ = cfg;
    }
    refresh_tip_method_locked();
}

AmsBackendAfc::TipConfig AmsBackendAfc::unload_tip_steps_locked() const {
    // What Klipper runs wins over the AFC.cfg copy, and a runtime switch over both.
    TipConfig tip = tip_config_.value_or(TipConfig{});
    if (afc_tool_cut_setting_)
        tip.tool_cut = *afc_tool_cut_setting_;
    if (form_tip_runtime_)
        tip.form_tip = *form_tip_runtime_;
    else if (afc_form_tip_setting_)
        tip.form_tip = *afc_form_tip_setting_;
    return tip;
}

void AmsBackendAfc::refresh_tip_method_locked() {
    const bool status_hub_cut =
        std::any_of(hub_cut_.begin(), hub_cut_.end(), [](const auto& kv) { return kv.second; });
    TipMethod method = TipMethod::NONE;
    if (status_hub_cut || (tip_config_ && (tip_config_->tool_cut || tip_config_->hub_cut))) {
        method = TipMethod::CUT;
    } else if (tip_config_ && tip_config_->form_tip) {
        method = TipMethod::TIP_FORM;
    }
    // Neither AFC.cfg nor a hub says: nothing is known, so no tip step is shown.
    if (system_info_.tip_method != method) {
        spdlog::info("[AMS AFC] Tip method: {} (AFC.cfg {}, a hub cutting: {})",
                     tip_method_to_string(method), tip_config_ ? "read" : "not loaded",
                     status_hub_cut);
    }
    system_info_.tip_method = method;
}

// Device Actions (AFC-specific calibration and speed settings)

std::vector<helix::printer::DeviceSection> AmsBackendAfc::get_device_sections() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return helix::printer::afc_default_sections();
}

namespace {

/// A bowden length outside 100mm to the larger of 2000mm and 1.5x the current length.
AmsError check_bowden_length(float length, std::optional<float> known) {
    if (!known) {
        return AmsError(AmsResult::WRONG_STATE, "Bowden length not reported yet",
                        lv_tr("Not available now"), lv_tr(kBowdenUnknownReason));
    }
    const float current = *known;
    const float max_len = std::max(2000.0f, current * 1.5f);
    if (length >= 100.0f && length <= max_len) {
        return AmsErrorHelper::success();
    }
    return AmsError(AmsResult::WRONG_STATE,
                    fmt::format("Bowden length must be 100-{:.0f}mm", max_len),
                    lv_tr("Invalid value"),
                    fmt::format(lv_tr("Enter a length between 100 and {:.0f}mm"), max_len));
}

void erase_action_ids(std::vector<helix::printer::DeviceAction>& actions,
                      std::initializer_list<std::string_view> ids) {
    actions.erase(std::remove_if(actions.begin(), actions.end(),
                                 [ids](const helix::printer::DeviceAction& a) {
                                     return std::find(ids.begin(), ids.end(), a.id) != ids.end();
                                 }),
                  actions.end());
}

/// Where a config-backed action reads its value: the [AFC_hub] section of the hub the bowden
/// slider sets, in whichever AFC file holds it, or a named section of AFC.cfg.
enum class ConfigSource : uint8_t { Hub, Afc };

struct ConfigBackedAction {
    const char* id;
    ConfigSource source;
    const char* section; ///< Afc only
    const char* key;
    bool is_bool;
    float fallback;
    const char* what; ///< Names the value in a wrong-type error
};

// clang-format off
constexpr ConfigBackedAction kConfigBackedActions[] = {
    {"hub_cut_enabled",         ConfigSource::Hub,   nullptr,    "cut",                              true,  0.0f,   "hub cut"},
    {"hub_cut_dist",            ConfigSource::Hub,   nullptr,    "cut_dist",                         false, 0.0f,   "cut distance"},
    {"hub_bowden_length",       ConfigSource::Hub,   nullptr,    "afc_bowden_length",                false, 450.0f, "bowden length"},
    {"assisted_retract",        ConfigSource::Hub,   nullptr,    "assisted_retract",                 true,  0.0f,   "assisted retract"},
    {"purge_enabled",           ConfigSource::Afc,   "AFC",      "poop",                             true,  0.0f,   "purge state"},
    {"purge_length",            ConfigSource::Afc,   "AFC_poop", "purge_length",                     false, 70.0f,  "purge length"},
    {"brush_enabled",           ConfigSource::Afc,   "AFC",      "wipe",                             true,  0.0f,   "brush state"},
};
// clang-format on

const ConfigBackedAction* find_config_backed_action(std::string_view id) {
    for (const auto& row : kConfigBackedActions) {
        if (id == row.id) {
            return &row;
        }
    }
    return nullptr;
}

} // namespace

std::vector<afc::LongMoveSpeed> AmsBackendAfc::lane_long_move_speeds_locked() const {
    std::vector<afc::LongMoveSpeed> speeds;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const auto it = long_move_speeds_.find(helix::text_io::to_lower(slots_.name_of(i)));
        if (it == long_move_speeds_.end()) {
            return {};
        }
        speeds.push_back(it->second);
    }
    return speeds;
}

std::vector<helix::printer::DeviceAction> AmsBackendAfc::get_device_actions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using helix::printer::ActionType;
    using helix::printer::DeviceAction;

    auto actions = helix::printer::afc_default_actions();

    if (has_toolhead_calibration_) {
        helix::printer::afc_add_toolhead_calibration_action(actions);
    }

    // SET_BOWDEN_LENGTH is HUB-keyed, and a hub-less topology (PARALLEL /
    // direct_load lanes) has nothing the slider could address — the control
    // cannot succeed there. The execute path keeps its not_supported as
    // defense.
    if (hub_names_.empty()) {
        erase_action_ids(actions, {"bowden_length"});
    }

    // AFC takes the forward speed in mm/s, so a multiplier means something only against the
    // speeds the config gives the lanes, and only where each lane's result stays in AFC's range.
    const auto speeds = lane_long_move_speeds_locked();
    if (speeds.empty() && configfile_answered_) {
        erase_action_ids(actions, {"speed_fwd", "speed_rev"});
    }

    // Overlay dynamic values onto default actions
    for (auto& a : actions) {
        if (a.id == "speed_fwd" || a.id == "speed_rev") {
            if (speeds.empty()) {
                a.enabled = false;
                a.disable_reason = TR_NOOP("Loading configuration...");
            } else if (a.id == "speed_fwd") {
                const auto [slowest, fastest] =
                    std::minmax_element(speeds.begin(), speeds.end(), [](auto& l, auto& r) {
                        return l.forward_mm_s < r.forward_mm_s;
                    });
                a.min_value = std::max(a.min_value, afc::kLongMoveMinMmS / slowest->forward_mm_s);
                a.max_value = std::min(a.max_value, afc::kLongMoveMaxMmS / fastest->forward_mm_s);
            } else {
                a.current_value = std::any(speeds.front().reverse_factor);
            }
        }
        if (a.id == "bowden_length") {
            if (const auto bowden = hub_bowden_length_unlocked(bowden_hub_unlocked(-1))) {
                a.current_value = *bowden;
                a.max_value = std::max(2000.0f, *bowden * 1.5f);
            }
        }
        if (a.id == "unload_at_end") {
            a.current_value = SettingsManager::instance().get_unload_after_print();
        }
        if (a.id == "led_toggle") {
            a.label = afc_led_state_ ? TR_NOOP("Turn Off LEDs") : TR_NOOP("Turn On LEDs");
            a.icon = afc_led_state_ ? "light_off" : "lightbulb_on";
        }
    }

    // A distance AFC has not reported stays disabled: the number shown in its place would be
    // saved to AFC's config on the first touch.
    const auto show_distance = [](DeviceAction& a, const std::optional<float>& mm) {
        if (mm) {
            a.current_value = std::any(*mm);
        } else {
            a.enabled = false;
            a.disable_reason = TR_NOOP("Loading configuration...");
        }
    };
    const auto distances_of = [this](const std::string& extruder) {
        const auto it = extruder_sensors_.find(extruder);
        return it == extruder_sensors_.end() ? AfcExtruderSensors{} : it->second;
    };

    // Toolhead distances from the first extruder (single-extruder default)
    const AfcExtruderSensors first_head =
        extruders_.empty() ? AfcExtruderSensors{} : distances_of(extruders_[0].name);
    for (auto& a : actions) {
        if (a.id == "tool_stn") {
            show_distance(a, first_head.tool_stn);
        } else if (a.id == "tool_stn_unload") {
            show_distance(a, first_head.tool_stn_unload);
        } else if (a.id == "tool_sensor_after_extruder") {
            show_distance(a, first_head.tool_sensor_after_extruder);
        }
    }

    // Multi-extruder: replace single bowden with per-extruder sliders
    if (num_extruders_ > 1 && !extruders_.empty()) {
        erase_action_ids(actions, {"bowden_length"});
        for (int i = 0; i < static_cast<int>(extruders_.size()); ++i) {
            const auto bowden = hub_bowden_length_unlocked(bowden_hub_unlocked(i));
            DeviceAction a = DeviceAction::slider("bowden_T" + std::to_string(i), "Bowden Length",
                                                  "setup", bowden.value_or(100.0f), 100.0f,
                                                  std::max(2000.0f, bowden.value_or(0.0f) * 1.5f),
                                                  "mm", "ruler", "Bowden tube length to this tool");
            a.tool_index = i;
            a.extruder = klipper_extruder_name_unlocked(extruders_[static_cast<size_t>(i)].name);
            actions.push_back(std::move(a));
        }
    }

    // Multi-extruder: replace single toolhead actions with per-extruder
    if (num_extruders_ > 1 && !extruders_.empty()) {
        erase_action_ids(actions, {"tool_stn", "tool_stn_unload", "tool_sensor_after_extruder"});

        for (int i = 0; i < static_cast<int>(extruders_.size()); ++i) {
            const auto& ext = extruders_[i];
            const AfcExtruderSensors head = distances_of(ext.name);
            const std::string suffix = "_T" + std::to_string(i);
            for (const auto& [action, mm] :
                 std::initializer_list<std::pair<DeviceAction, std::optional<float>>>{
                     {DeviceAction::slider("tool_stn" + suffix, "Sensor to Nozzle", "toolhead",
                                           0.0f, 0.0f, 200.0f, "mm", "ruler",
                                           "Distance from toolhead sensor to nozzle tip"),
                      head.tool_stn},
                     {DeviceAction::slider("tool_stn_unload" + suffix, "Unload Distance",
                                           "toolhead", 0.0f, 0.0f, 200.0f, "mm", "ruler",
                                           "Retraction distance to clear extruder gears"),
                      head.tool_stn_unload},
                     {DeviceAction::slider("tool_sensor_after_extruder" + suffix,
                                           "Post-Sensor Clear", "toolhead", 0.0f, 0.0f, 100.0f,
                                           "mm", "ruler",
                                           "Extra distance to move once sensors clear"),
                      head.tool_sensor_after_extruder}}) {
                DeviceAction a = action;
                show_distance(a, mm);
                a.tool_index = i;
                a.extruder = klipper_extruder_name_unlocked(ext.name);
                actions.push_back(std::move(a));
            }
        }
    }

    // Multi-extruder: replace single led_extruder with per-extruder LED toggles
    if (num_extruders_ > 1 && !extruders_.empty()) {
        erase_action_ids(actions, {"led_extruder"});
        for (int i = 0; i < static_cast<int>(extruders_.size()); ++i) {
            auto it = toolhead_led_state_.find(i);
            bool led_on = (it != toolhead_led_state_.end()) && it->second;
            const char* label =
                led_on ? TR_NOOP("Turn Off Toolhead LED") : TR_NOOP("Turn On Toolhead LED");
            DeviceAction a = DeviceAction::button(fmt::format("led_extruder_T{}", i), label,
                                                  "setup", led_on ? "light_off" : "lightbulb_on",
                                                  "Toggle this tool's toolhead LED");
            a.tool_index = i;
            a.extruder = klipper_extruder_name_unlocked(extruders_[static_cast<size_t>(i)].name);
            actions.push_back(std::move(a));
        }
    }

    // Per-lane dist_hub actions in the hub section
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const auto* entry = slots_.get(i);
        if (!entry)
            continue;
        std::string lane_name = slots_.name_of(i);
        std::string id = "dist_hub_" + lane_name;
        std::string label = "Hub Distance (" + lane_name + ")";
        float current = lane_sensors_for(lane_name).dist_hub;

        DeviceAction a = DeviceAction::slider(id, label, "hub", std::any(current), 0.0f,
                                              std::max(500.0f, current * 1.5f), "mm", "ruler",
                                              "Distance from lane extruder to hub");
        a.slot_index = i;
        actions.push_back(std::move(a));
    }

    // Overlay dynamic values from config onto default actions

    // Acquire barrier pairs with release in load_afc_configs() to ensure
    // parser state written on bg thread is visible here on the main thread.
    bool loaded = configs_loaded_.load(std::memory_order_acquire);
    bool cfg_ready = loaded && afc_config_ && afc_config_->is_loaded();
    using LoadState = AfcConfigManager::LoadState;
    const auto state_of = [loaded](const std::unique_ptr<AfcConfigManager>& m) {
        return loaded && m ? m->load_state() : LoadState::Pending;
    };
    const LoadState cfg_state = state_of(afc_config_);

    // The hub the bowden slider sets, in whichever file holds its section (AFC.cfg, or the
    // unit's own AFC_<unit>.cfg as AFC's installer writes it).
    const std::string hub_name = bowden_hub_unlocked(-1);
    const bool hub_found = loaded && hub_config_unlocked(hub_name).config != nullptr;
    const bool hub_failed = loaded && hub_config_fetch_failed(hub_found);
    const bool hub_ready = hub_found && !hub_failed;

    for (auto& a : actions) {
        const auto* row = find_config_backed_action(a.id);
        if (row == nullptr) {
            continue;
        }
        // A section AFC.cfg lacks has nothing to edit: upstream's AFC.cfg has no [AFC_poop].
        const bool ready = row->source == ConfigSource::Hub
                               ? hub_ready
                               : cfg_ready && afc_config_->parser().has_section(row->section);
        a.enabled = ready;
        if (!ready) {
            const bool failed =
                row->source == ConfigSource::Hub ? hub_failed : cfg_state == LoadState::Failed;
            a.disable_reason = failed ? TR_NOOP("Could not read the AFC config")
                                      : TR_NOOP("Loading configuration...");
            continue;
        }
        // A hub's key reads from the file whose value Klipper uses.
        const bool on_hub = row->source == ConfigSource::Hub;
        const HubConfig hub = on_hub ? hub_config_unlocked(hub_name, row->key) : HubConfig{};
        const auto& parser = on_hub ? hub.config->parser() : afc_config_->parser();
        const std::string section = on_hub ? hub.section : row->section;
        if (row->is_bool) {
            a.current_value = std::any(parser.get_bool(section, row->key, row->fallback != 0.0f));
        } else {
            a.current_value = std::any(parser.get_float(section, row->key, row->fallback));
        }
    }

    // A setting whose file the printer does not have, or whose section no loaded file holds,
    // has nothing to edit (COSMOS keeps AFC's config read-only elsewhere, with no AFC/
    // directory), so it goes. A fetch that failed keeps it, disabled, saying so.
    actions.erase(std::remove_if(actions.begin(), actions.end(),
                                 [&](const DeviceAction& a) {
                                     const auto* row = find_config_backed_action(a.id);
                                     if (!row || a.enabled) {
                                         return false;
                                     }
                                     if (row->source == ConfigSource::Hub) {
                                         return loaded && !hub_failed;
                                     }
                                     return cfg_state == LoadState::Missing || cfg_ready;
                                 }),
                  actions.end());

    // Until its hub states its bowden length a slider has none to edit, and a default shown
    // in its place would be sent on the first touch.
    for (auto& a : actions) {
        const bool single = a.id == "bowden_length";
        if (!single && a.id.rfind("bowden_T", 0) != 0) {
            continue;
        }
        const int tool =
            single ? -1 : helix::text_io::parse_leading<int>(a.id.substr(8)).value_or(-1);
        if (!hub_bowden_length_unlocked(bowden_hub_unlocked(tool))) {
            a.enabled = false;
            a.disable_reason = kBowdenUnknownReason;
        }
    }

    for (auto& a : actions) {
        const auto it = runtime_settings_.find(a.id);
        if (it != runtime_settings_.end() && it->second.has_value()) {
            a.current_value = it->second;
        }
    }

    // A slider cannot show a value outside its range, and the first touch would send one
    // inside it: a CANVAS's hub sits at the toolhead, 8 mm from the gears, under a bowden
    // slider that starts at 100 mm. Such a row stays, disabled, saying why.
    for (auto& a : actions) {
        const auto* v = std::any_cast<float>(&a.current_value);
        if (a.type == ActionType::SLIDER && a.enabled && v &&
            (*v < a.min_value || *v > a.max_value)) {
            a.enabled = false;
            a.disable_reason = fmt::format(
                fmt::runtime(lv_tr("Set to {} in the config, outside this control's range")),
                fmt::format("{:g} {}", *v, a.unit));
        }
    }

    if (every_unit_type(unit_infos_, &AfcUnitTypeRow::no_lane_motor_timer)) {
        erase_action_ids(actions, {"reset_motor"});
    }

    // AFC answers a calibration request on these units with a prompt saying they have none.
    if (every_unit_type(unit_infos_, &AfcUnitTypeRow::refuses_calibration)) {
        for (auto& a : actions) {
            if (a.id == "calibration_wizard") {
                a.enabled = false;
                a.disable_reason = TR_NOOP("This unit has no calibration");
            }
        }
    }

    return actions;
}

AmsError AmsBackendAfc::send_runtime_setting(const std::string& action_id, const std::any& value,
                                             const std::vector<std::string>& commands) {
    std::any previous;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        previous = std::exchange(runtime_settings_[action_id], value);
    }
    const auto put_back = [this, action_id, value, previous]() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = runtime_settings_.find(action_id);
            // A later change to the same setting stands.
            if (it == runtime_settings_.end() ||
                !helix::printer::device_action_values_equal(it->second, value)) {
                return;
            }
            it->second = previous;
        }
        emit_event(EVENT_STATE_CHANGED);
    };
    for (const std::string& command : commands) {
        AmsError err = execute_gcode(
            command, nullptr,
            [put_back](const MoonrakerError& refusal) {
                // A command still waiting its turn answers with a timeout.
                if (refusal.type != MoonrakerErrorType::TIMEOUT) {
                    put_back();
                }
            },
            /*silent=*/true);
        if (!err) {
            put_back();
            return err;
        }
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendAfc::write_config_setting(const std::string& action_id, const std::any& value) {
    const auto* found_row = find_config_backed_action(action_id);
    if (found_row == nullptr) {
        return AmsErrorHelper::not_supported("Unknown action: " + action_id);
    }
    const ConfigBackedAction& row = *found_row;
    // AFC reads these at startup. Only the hub's bowden length has a command that applies
    // it now (SET_BOWDEN_LENGTH, muxed on the hub's name); the others wait for a restart.
    const bool live =
        row.source == ConfigSource::Hub && std::string_view(row.key) == "afc_bowden_length";
    AfcConfigManager* config = nullptr;
    std::string section;
    std::string hub_name;
    std::optional<float> live_length;
    switch (row.source) {
    case ConfigSource::Hub: {
        std::lock_guard<std::mutex> lock(mutex_);
        // The hub the bowden slider sets, in the file whose value Klipper uses.
        if (configs_loaded_.load(std::memory_order_acquire)) {
            HubConfig found = hub_config_unlocked(bowden_hub_unlocked(-1), row.key);
            config = found.config;
            section = std::move(found.section);
        }
        if (!config) {
            return AmsError(AmsResult::WRONG_STATE, "No hub section found in AFC config",
                            lv_tr("No hub configured"), lv_tr("Check AFC configuration"));
        }
        if (hub_config_fetch_failed(true)) {
            return AmsError(AmsResult::WRONG_STATE, "An AFC unit file did not load",
                            lv_tr("Could not read the AFC config"), "");
        }
        hub_name = hub_name_of_section(section);
        live_length = hub_bowden_length_unlocked(hub_name);
        break;
    }
    case ConfigSource::Afc:
        config = afc_config_.get();
        section = row.section;
        break;
    }
    if (!config || !config->is_loaded()) {
        return AmsError(AmsResult::WRONG_STATE, "AFC config not loaded",
                        lv_tr("Configuration not available"), lv_tr("Wait for config to load"));
    }

    const auto& parser = config->parser();
    const auto keys = parser.get_keys(section);
    const bool has_key = std::find(keys.begin(), keys.end(), row.key) != keys.end();
    std::string text;
    bool unchanged = false;
    if (row.is_bool) {
        const auto [val, value_err] = printer::device_action_value<bool>(value, row.what);
        if (!value_err) {
            return value_err;
        }
        text = val ? "True" : "False";
        unchanged = has_key && parser.get_bool(section, row.key, !val) == val;
    } else {
        const auto [val, value_err] = printer::device_action_value<float>(value, row.what);
        if (!value_err) {
            return value_err;
        }
        text = fmt::format("{:g}", val);
        unchanged = has_key && parser.get_float(section, row.key, val + 1.0f) == val;
        if (live) {
            // Unknown until the hub reports it: then the slider's own 100-2000 mm.
            if (AmsError range_err = check_bowden_length(val, live_length.value_or(0.0f));
                !range_err) {
                return range_err;
            }
        }
        // The running length is the hub's own, which a SET_BOWDEN_LENGTH since startup moves
        // away from the file's.
        if (live && live_length) {
            if (*live_length != val) {
                if (AmsError err = execute_gcode(
                        fmt::format("SET_BOWDEN_LENGTH HUB={} LENGTH={}", hub_name, text));
                    !err) {
                    return err;
                }
            }
        }
    }
    if (unchanged) {
        return AmsErrorHelper::success();
    }

    const std::string file = config->loaded_filename();
    config->write_key(section, row.key, text,
                      [file, key = std::string(row.key)](bool ok, const std::string& err) {
                          if (!ok) {
                              NOTIFY_ERROR("{}: {}", lv_tr("Failed to save configuration"), err);
                              spdlog::error("[AMS AFC] Writing {} to {} failed: {}", key, file,
                                            err);
                          }
                      });
    // The control's own confirmation carries the note, so one toast says both. A bowden length
    // with no running length to set applies after a restart too.
    return live && live_length ? AmsErrorHelper::success()
                               : AmsError(AmsResult::SUCCESS, "", "",
                                          lv_tr("Applies after the next Klipper restart"));
}

AmsError AmsBackendAfc::do_execute_device_action(const std::string& action_id,
                                                 const std::any& value) {
    spdlog::info("[AMS AFC] Executing device action: {}", action_id);

    if (action_id == "unload_at_end") {
        // AFC unloads from the user's own end macros; the setting records which
        // they do, so the pre-print check expects an empty toolhead.
        const auto [unload, value_err] =
            printer::device_action_value<bool>(value, "unload at end setting");
        if (!value_err) {
            return value_err;
        }
        SettingsManager::instance().set_unload_after_print(unload);
        return AmsErrorHelper::success();
    }
    if (action_id == "calibration_wizard") {
        return execute_gcode("AFC_CALIBRATION");
    } else if (action_id == "toolhead_calibration") {
        return execute_gcode("AFC_TOOLHEAD_CALIBRATION");
    } else if (action_id == "bowden_length") {
        const auto [length, value_err] =
            printer::device_action_value<float>(value, "bowden length");
        if (!value_err) {
            return value_err;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        // AFC uses SET_BOWDEN_LENGTH HUB={hub_name} LENGTH={mm}, to the hub the slider shows.
        const std::string hub_name = bowden_hub_unlocked(-1);
        if (AmsError range_err = check_bowden_length(length, hub_bowden_length_unlocked(hub_name));
            !range_err) {
            return range_err;
        }
        if (!hub_name.empty()) {
            return execute_gcode("SET_BOWDEN_LENGTH HUB=" + hub_name +
                                 fmt::format(" LENGTH={:g}", length));
        }
        return AmsErrorHelper::not_supported("No AFC hubs configured");
    } else if (action_id.rfind("bowden_T", 0) == 0) {
        // Per-extruder bowden length (toolchanger): bowden_T0, bowden_T1, etc.
        const auto [length, value_err] =
            printer::device_action_value<float>(value, "bowden length");
        if (!value_err) {
            return value_err;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        // Extract tool index from action_id (e.g., "bowden_T0" -> 0)
        const int tool_idx = helix::text_io::parse_leading<int>(action_id.substr(8)).value_or(-1);
        if (tool_idx >= 0 && tool_idx < static_cast<int>(extruders_.size())) {
            // The hub of this extruder's unit, whose length the slider showed.
            const std::string hub_name = bowden_hub_unlocked(tool_idx);
            if (hub_name.empty()) {
                return AmsErrorHelper::not_supported("No AFC hub found for extruder");
            }
            if (AmsError range_err =
                    check_bowden_length(length, hub_bowden_length_unlocked(hub_name));
                !range_err) {
                return range_err;
            }
            return execute_gcode("SET_BOWDEN_LENGTH HUB=" + hub_name +
                                 fmt::format(" LENGTH={:g}", length));
        }
        return AmsErrorHelper::not_supported("Invalid extruder index: " + std::to_string(tool_idx));
    } else if (action_id == "speed_fwd" || action_id == "speed_rev") {
        const auto [multiplier, value_err] =
            printer::device_action_value<float>(value, "speed multiplier");
        if (!value_err) {
            return value_err;
        }
        const bool forward = action_id == "speed_fwd";
        if (forward && (multiplier < 0.5f || multiplier > 2.0f)) {
            return AmsError(AmsResult::WRONG_STATE, "Speed multiplier must be 0.5-2.0x",
                            lv_tr("Invalid value"),
                            lv_tr("Enter a multiplier between 0.5 and 2.0"));
        }
        if (!forward &&
            (multiplier < afc::kReverseFactorMin || multiplier > afc::kReverseFactorMax)) {
            return AmsError(AmsResult::WRONG_STATE, "Reverse multiplier must be 0.5-1.2x",
                            lv_tr("Invalid value"), "");
        }
        // SET_LONG_MOVE_SPEED is per lane: FWD_SPEED in mm/s, RWD_FACTOR a multiplier.
        std::vector<std::string> commands;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto speeds = lane_long_move_speeds_locked();
            for (size_t i = 0; i < speeds.size(); ++i) {
                const std::string value_text =
                    forward ? fmt::format("FWD_SPEED={:.1f}",
                                          std::clamp(speeds[i].forward_mm_s * multiplier,
                                                     afc::kLongMoveMinMmS, afc::kLongMoveMaxMmS))
                            : fmt::format("RWD_FACTOR={:.2f}", multiplier);
                commands.push_back(fmt::format("SET_LONG_MOVE_SPEED LANE={} {}",
                                               slots_.name_of(static_cast<int>(i)), value_text));
            }
        }
        if (commands.empty()) {
            return AmsErrorHelper::not_supported("No AFC lane speeds known");
        }
        return send_runtime_setting(action_id, std::any(multiplier), commands);
    } else if (action_id == "test_lanes") {
        return execute_gcode("AFC_TEST_LANES");
    } else if (action_id == "change_blade") {
        return execute_gcode("AFC_CHANGE_BLADE");
    } else if (action_id == "park") {
        return execute_gcode("AFC_PARK");
    } else if (action_id == "brush") {
        return execute_gcode("AFC_BRUSH");
    } else if (action_id == "reset_motor") {
        // AFC_RESET_MOTOR_TIME is per-lane; reset all lanes
        if (slots_.slot_count() == 0) {
            return AmsErrorHelper::not_supported("No AFC lanes configured");
        }
        for (int i = 0; i < slots_.slot_count(); ++i) {
            AmsError err = execute_gcode("AFC_RESET_MOTOR_TIME LANE=" + slots_.name_of(i));
            if (!err)
                return err;
        }
        return AmsErrorHelper::success();
    } else if (action_id == "led_toggle") {
        std::lock_guard<std::mutex> lock(mutex_);
        return execute_gcode(afc_led_state_ ? "TURN_OFF_AFC_LED" : "TURN_ON_AFC_LED");
    } else if (action_id == "quiet_mode") {
        std::lock_guard<std::mutex> lock(mutex_);
        // ENABLE must be explicit. AFC's cmd_AFC_QUIET_MODE defaults the
        // parameter to the CURRENT value — `gcmd.get_int("ENABLE",
        // self._get_quiet_mode(), ...)` (AFC.py v1.2.0:934-953, identical at
        // v1.1.0:736-756) — so a bare `AFC_QUIET_MODE` sets quiet mode to what
        // it already was and the button does nothing.
        //
        // The `show_macros` wrapper does not supply one either: _create_options
        // emits `{%set dummy=params.ENABLE|default('0')|int%}` followed by
        // `_AFC_QUIET_MODE {rawparams}` (AFC_functions.py:637-644), and the
        // `dummy` assignment is discarded — only rawparams reaches the real
        // command, and rawparams is empty for a bare call.
        //
        // Same shape as led_toggle above: we hold the state, so we send the
        // value we want rather than asking for a toggle AFC has no verb for.
        return execute_gcode(afc_quiet_mode_ ? "AFC_QUIET_MODE ENABLE=0"
                                             : "AFC_QUIET_MODE ENABLE=1");
    } else if (action_id == "led_extruder") {
        // Single-extruder toolhead LED toggle. A multi-extruder topology is
        // served per-extruder instead: get_device_actions() replaces this
        // action with led_extruder_T<n> when it can see the extruders.
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string name = extruders_.empty() ? "extruder" : extruders_[0].name;
        bool currently_on = toolhead_led_state_[0];
        int turn_on = currently_on ? 0 : 1;
        auto err = execute_gcode(
            fmt::format("AFC_SET_EXTRUDER_LED EXTRUDER={} TURN_ON={}", name, turn_on));
        if (err) {
            toolhead_led_state_[0] = !currently_on;
        }
        return err;
    } else if (action_id.rfind("led_extruder_T", 0) == 0) {
        // Per-extruder toolhead LED toggle: led_extruder_T0, led_extruder_T1, etc.
        const int tool_idx = helix::text_io::parse_leading<int>(action_id.substr(14)).value_or(-1);
        if (tool_idx < 0) {
            return AmsErrorHelper::not_supported("Invalid LED action: " + action_id);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (tool_idx >= static_cast<int>(extruders_.size())) {
            return AmsErrorHelper::not_supported("Invalid extruder index: " +
                                                 std::to_string(tool_idx));
        }
        bool currently_on = toolhead_led_state_[tool_idx];
        int turn_on = currently_on ? 0 : 1;
        auto err = execute_gcode(fmt::format("AFC_SET_EXTRUDER_LED EXTRUDER={} TURN_ON={}",
                                             extruders_[tool_idx].name, turn_on));
        if (err) {
            toolhead_led_state_[tool_idx] = !currently_on;
        }
        return err;
    }

    // Per-lane dist_hub actions
    if (action_id.rfind("dist_hub_", 0) == 0) {
        std::string lane_name = action_id.substr(9);
        const auto [val, value_err] = printer::device_action_value<float>(value, "distance");
        if (!value_err) {
            return value_err;
        }
        AmsError err =
            execute_gcode(fmt::format("SET_HUB_DIST LANE={} LENGTH={:g}", lane_name, val));
        if (!err)
            return err;
        AmsError save_err = execute_gcode("SAVE_HUB_DIST LANE=" + lane_name);
        if (!save_err) {
            spdlog::warn("[AMS AFC] SAVE_HUB_DIST failed (runtime value was set)");
        }
        return AmsErrorHelper::success();
    }

    // Toolhead distance actions (single + multi-extruder)
    // Longest-prefix-first: tool_stn is a prefix of tool_stn_unload
    auto parse_toolhead_action = [](const std::string& id) -> std::pair<std::string, int> {
        static const std::vector<std::string> fields = {"tool_sensor_after_extruder",
                                                        "tool_stn_unload", "tool_stn"};
        for (const auto& field : fields) {
            if (id == field) {
                return {field, 0};
            }
            if (id.rfind(field + "_T", 0) == 0) {
                const auto idx = helix::text_io::parse_leading<int>(id.substr(field.size() + 2));
                if (idx) {
                    return {field, *idx};
                }
            }
        }
        return {"", -1};
    };

    auto [th_field, th_tool] = parse_toolhead_action(action_id);
    if (!th_field.empty()) {
        const auto [val, value_err] = printer::device_action_value<float>(value, "distance");
        if (!value_err) {
            return value_err;
        }

        // UPDATE_TOOLHEAD_SENSORS / SAVE_EXTRUDER_VALUES are mux commands
        // keyed on the AFC_extruder SECTION name (AFC_extruder.py:364-369,
        // muxed on self.name = the section suffix), not on the Klipper
        // extruder name. Rebuilding "extruder<N>" here addresses a mux key
        // that does not exist on a renamed config, so both commands fail.
        // Same key the sibling AFC_SET_EXTRUDER_LED action already uses.
        std::string ext_name;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // The head whose distance the slider showed, by its place in AFC's list.
            if (th_tool < 0 || th_tool >= static_cast<int>(extruders_.size())) {
                return AmsErrorHelper::not_supported("Invalid extruder index: " +
                                                     std::to_string(th_tool));
            }
            ext_name = extruders_[static_cast<size_t>(th_tool)].name;
        }

        std::string param;
        if (th_field == "tool_stn")
            param = "TOOL_STN";
        else if (th_field == "tool_stn_unload")
            param = "TOOL_STN_UNLOAD";
        else if (th_field == "tool_sensor_after_extruder")
            param = "TOOL_AFTER_EXTRUDER";

        std::string cmd =
            fmt::format("UPDATE_TOOLHEAD_SENSORS EXTRUDER={} {}={:g}", ext_name, param, val);
        AmsError err = execute_gcode(cmd);
        if (!err)
            return err;

        AmsError save_err = execute_gcode("SAVE_EXTRUDER_VALUES EXTRUDER=" + ext_name);
        if (!save_err) {
            spdlog::warn("[AMS AFC] SAVE_EXTRUDER_VALUES failed (runtime value was set)");
        }
        return AmsErrorHelper::success();
    }

    // Purge/wipe toggles — immediate via AFC_TOGGLE_MACRO G-code
    if (action_id == "purge_enabled") {
        const auto [val, value_err] = printer::device_action_value<bool>(value, "purge state");
        if (!value_err) {
            return value_err;
        }
        return send_runtime_setting(action_id, std::any(val),
                                    {fmt::format("AFC_TOGGLE_MACRO POOP={}", val ? 1 : 0)});
    }
    if (action_id == "brush_enabled") {
        const auto [val, value_err] = printer::device_action_value<bool>(value, "brush state");
        if (!value_err) {
            return value_err;
        }
        return send_runtime_setting(action_id, std::any(val),
                                    {fmt::format("AFC_TOGGLE_MACRO WIPE={}", val ? 1 : 0)});
    }

    // The other config-backed settings are written at once to the file that holds them.
    if (find_config_backed_action(action_id) != nullptr) {
        return write_config_setting(action_id, value);
    }

    return AmsErrorHelper::not_supported("Unknown action: " + action_id);
}

} // namespace helix
