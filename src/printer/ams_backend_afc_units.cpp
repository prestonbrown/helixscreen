// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What the printer has: units, slots and heads, AFC commands and version, and the config file.

#include "ace_slot_parse.h"
#include "ams_backend_afc_internal.h"
#include "config.h"
#include "core/text_io.h"
#include "gcode_help.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lane_translation.h"
#include "notice.h"
#include "toolchanger_addon.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstring>
#include <utility>
#include <vector>

namespace helix {

using namespace ams_backend_afc_detail;

void AmsBackendAfc::apply_unit_hub_sensor_locked(AmsUnit& unit) const {
    // An OpenAMS hub is not named after its unit. Units are matched by name: ours are sorted, AFC's
    // are not. Every hub is a lone unit's.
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

bool AmsBackendAfc::has_toolchanger_unit_locked() const {
    return std::any_of(unit_infos_.begin(), unit_infos_.end(),
                       [](const AfcUnitInfo& u) { return u.type == "Toolchanger"; });
}

void AmsBackendAfc::refresh_carriage_can_be_empty_locked() {
    carriage_can_be_empty_ =
        has_toolchanger_unit_locked() || system_info_.mount_state != MountState::UNKNOWN;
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
        const auto bambu = bambu_units_.find(unit.name);
        if (bambu != bambu_units_.end()) {
            const AfcBambuUnit& known = bambu->second;
            const bool bmcu = afc::is_bmcu_firmware(known.fw_version, known.fw_model);
            unit.model = bmcu ? "bmcu" : known.model;
            // A BMCU has no sensor: the humidity it sends is a constant.
            unit.environment = bmcu ? std::nullopt : known.environment;
            has_unit_environment_ = has_unit_environment_ || unit.environment.has_value();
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
        // Named after the [AFC_OAMS] controller the unit's `oams` option names, else after the
        // unit. A lone sensor belongs to a lone unit.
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
        // Only on a change, so that a buffer on the wrong unit can be found in a log.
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
    // Units AFC listed as objects carry their lanes in the list itself.
    if (unit_infos_.empty() && !no_units_listed_) {
        return;
    }
    // The first time only once every unit has its lanes: that list fixes the slot order.
    int units_with_lanes = 0;
    for (const auto& ui : unit_infos_) {
        if (!ui.lanes.empty()) {
            units_with_lanes++;
        }
    }
    if (lane_order_ || units_with_lanes == static_cast<int>(unit_infos_.size())) {
        spdlog::debug("[AMS AFC] {}/{} units have lane data, triggering reorganize",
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

    if (!unit_lane_map_.empty() || lane_order_) {
        if (!slots_.is_initialized() && !discovered_lane_names_.empty()) {
            initialize_slots(discovered_lane_names_);
        }
        if (slots_.is_initialized()) {
            reorganize_slots();

            // By name: ours are sorted, AFC's are not.
            for (const auto& ui : unit_infos_) {
                std::string display_name = ui.type + " " + ui.name;
                for (auto& sys_unit : system_info_.units) {
                    if (sys_unit.name == display_name) {
                        sys_unit.topology = ui.topology;
                        sys_unit.lane_is_hub_routed = ui.lane_is_hub_routed;
                        // An ACE's LANE_UNLOAD stops short of its spring-loaded feeder,
                        // which keeps the strand until its lever is pressed.
                        sys_unit.unload_leaves_strand_gripped = is_ace_unit_type(ui.type);
                        // A HUB unit is labeled by its extruder. A name that gives no number leaves
                        // it unlabeled.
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
    // Informational: AFC no longer writes this namespace (its #451), so the value is absent or
    // frozen.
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
    // No "fields", so the whole object comes back, v1.2.0's keys included.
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

    // A backend with no printer writes no config and shows no notice.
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

    // Advice, shown once ever, so it holds with and without Spoolman: names may come from Spoolman
    // on an older AFC, several colors on a lane only from v1.2.0.
    publish_history_entry(
        NoticeSeverity::INFO, lv_tr("AFC Update Available"),
        lv_tr("Upgrade to AFC 1.2.0 or newer for multi-color spools. It also adds filament "
              "names, which otherwise need Spoolman."),
        "afc_message");
}

void AmsBackendAfc::detect_afc_version() {
    if (!client_) {
        spdlog::warn("[AMS AFC] Cannot detect version: client is null");
        return;
    }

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

void AmsBackendAfc::schedule_roster_refresh_locked(const char* reason) {
    if (!client_) {
        return;
    }
    if (roster_refresh_pending_) {
        roster_refresh_again_ = true;
        return;
    }
    roster_refresh_pending_ = true;
    spdlog::info("[AMS AFC] Unit roster changed at runtime ({}), re-querying AFC objects", reason);
    // Deferred: the caller holds mutex_ mid-frame, and the query names the units
    // and slots that frame is still building.
    lifetime_.token().defer("AmsBackendAfc::roster_refresh", [this]() { query_initial_state(); });
}

void AmsBackendAfc::finish_roster_refresh() {
    bool again = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        again = roster_refresh_again_;
        roster_refresh_again_ = false;
        roster_refresh_pending_ = again;
    }
    if (again) {
        query_initial_state();
    }
}

void AmsBackendAfc::query_initial_state() {
    if (!client_) {
        spdlog::warn("[AMS AFC] Cannot query initial state: client is null");
        return;
    }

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
                finish_roster_refresh();
            });
        },
        [this, token](const MoonrakerError& err) {
            spdlog::warn("[AMS AFC] Failed to query initial state: {}", err.message);
            token.defer("AmsBackendAfc::query_initial_state_error",
                        [this]() { finish_roster_refresh(); });
        });
}

// Lane Data Queries

void AmsBackendAfc::query_lane_data() {
    if (!client_) {
        spdlog::warn("[AMS AFC] Cannot query lane data: client is null");
        return;
    }

    // The whole namespace, one key per lane. Moonraker answers namespace "AFC", key "lane_data"
    // with a 404.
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

    // Klipper lowercases section headers and options in configfile.settings.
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

        // This answer can come just after the units were first mapped, so their labels are worked
        // out again.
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

    // Moonraker cannot select below "settings", so this is the whole config, once.
    const nlohmann::json params = helix::json_util::configfile_params({"settings"});

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token, on_done](const nlohmann::json& response) {
            // Reduced here, on the WebSocket thread, so the deferred body carries no DOM.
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
    // What AFC itself indexes on. It may name nothing numbered, and then the section name is the
    // better guess.
    const auto it = extruder_klipper_names_.find(helix::text_io::to_lower(section_name));
    if (it != extruder_klipper_names_.end() && helix::tool_number_for_extruder(it->second)) {
        return it->second;
    }
    // The name in AFC's docs, and all there is on v1.1.0.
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
    // AFC_Toolchanger.py's numbering: "extruder" is 0, "extruder<N>" is N.
    if (const auto n = helix::tool_number_for_extruder(klipper_extruder_name_unlocked(ext_name))) {
        return *n;
    }

    // Until configfile answers the name has merely not arrived: AFC refuses to start a section that
    // needs extruder_name and has none.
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

bool AmsBackendAfc::toolhead_sensor_known_fitted() const {
    return std::any_of(extruder_sensor_fitted_.begin(), extruder_sensor_fitted_.end(),
                       [](const auto& entry) { return entry.second; });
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
    lane_order_.reset();
    numbered_lanes_.clear();
    name_record_lanes_locked();
    refresh_unit_toolhead_sensors_unlocked();

    // One tool per lane until the lanes' `map` says otherwise.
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

void AmsBackendAfc::reorder_slots_by_name_unlocked(const UnitLanes& unit_lanes) {
    // The reorder moves lanes, so each stored index follows its lane's name. A negative one (none,
    // bypass) stays.
    std::array<int*, 3> indices = {&system_info_.current_slot, &system_info_.next_slot,
                                   &system_info_.operation_working_slot};
    std::array<std::string, indices.size()> names;
    for (size_t i = 0; i < indices.size(); ++i) {
        if (*indices[i] >= 0) {
            names[i] = slots_.name_of(*indices[i]);
        }
    }
    std::vector<std::pair<std::string, std::string>> backups;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        if (const int backup = slots_.backup_for_slot(i); backup >= 0) {
            backups.emplace_back(slots_.name_of(i), slots_.name_of(backup));
        }
    }

    slots_.reorganize(unit_lanes);

    for (const auto& [lane, backup] : backups) {
        slots_.set_backup(slots_.index_of(lane), slots_.index_of(backup));
    }

    for (size_t i = 0; i < indices.size(); ++i) {
        if (*indices[i] >= 0) {
            *indices[i] = names[i].empty() ? -1 : slots_.index_of(names[i]);
        }
    }
}

bool AmsBackendAfc::extend_lane_order(UnitLanes& order, const UnitLanes& present) {
    const auto unit_named = [](UnitLanes& units, const std::string& name) {
        return std::find_if(units.begin(), units.end(),
                            [&](const auto& unit) { return unit.first == name; });
    };
    const auto lists = [](const std::vector<std::string>& lanes, const std::string& lane) {
        return std::find(lanes.begin(), lanes.end(), lane) != lanes.end();
    };
    for (const auto& [name, lanes] : present) {
        auto known = unit_named(order, name);
        if (known == order.end()) {
            // The same lanes under another unit name.
            known = std::find_if(order.begin(), order.end(), [&, &lanes = lanes](const auto& unit) {
                return std::is_permutation(unit.second.begin(), unit.second.end(), lanes.begin(),
                                           lanes.end());
            });
            if (known != order.end()) {
                known->first = name;
            }
        }
        std::vector<std::string> added;
        for (const std::string& lane : lanes) {
            if (known != order.end() && lists(known->second, lane)) {
                continue;
            }
            if (std::any_of(order.begin(), order.end(),
                            [&](const auto& unit) { return lists(unit.second, lane); })) {
                return false;
            }
            added.push_back(lane);
        }
        if (known == order.end()) {
            order.emplace_back(name, std::move(added));
        } else if (!added.empty()) {
            if (std::next(known) != order.end()) {
                return false;
            }
            known->second.insert(known->second.end(), added.begin(), added.end());
        }
    }
    return true;
}

void AmsBackendAfc::on_klipper_restarted() {
    AmsEngineBackend::on_klipper_restarted();
    std::lock_guard<std::mutex> lock(mutex_);
    lane_order_.reset();
    // The lists from before the restart would count as complete on the first frame after it.
    for (AfcUnitInfo& unit : unit_infos_) {
        unit.lanes.clear();
    }
    // numbered_lanes_ stays: records saved by slot number are still placed by the first numbering.
}

void AmsBackendAfc::clear_departed_unit_locked(const std::string& unit_name,
                                               const std::vector<std::string>& lanes) {
    spdlog::info("[AMS AFC] Unit '{}' left; its {} lanes keep their slots", unit_name,
                 lanes.size());
    ace_units_.erase(unit_name);
    bambu_units_.erase(unit_name);
    for (const std::string& lane : lanes) {
        lane_sensors_.erase(lane);
        lane_map_tools_.erase(lane);
        lane_current_tool_.erase(lane);
        firmware_mapped_lanes_.erase(lane);
        cfs_lane_tags_.erase(lane);
        const int slot = slots_.index_of(lane);
        slots_.clear_tool_mapping(slot);
        slots_.set_backup(slot, -1);
        if (auto* entry = slots_.get_mut(slot)) {
            entry->info.status = SlotStatus::EMPTY;
            entry->info.error.reset();
            entry->info.lane_tools.clear();
        }
    }
}

bool AmsBackendAfc::lane_released_locked(const std::string& lane_name) const {
    return lane_order_ && (!unit_infos_.empty() || no_units_listed_) &&
           !lane_in_applied_unit(lane_name);
}

void AmsBackendAfc::name_record_lanes_locked() {
    if (override_store_) {
        configure_lane_record_store_locked(*override_store_);
    }
}

void AmsBackendAfc::configure_lane_record_store_locked(
    helix::ams::FilamentSlotOverrideStore& store) {
    ams::NamedLanes lanes;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        lanes.by_slot.push_back(slots_.name_of(i));
    }
    // An AFC that never completes its unit list keeps the slots as discovered.
    lanes.by_number = lane_order_ ? numbered_lanes_ : lanes.by_slot;
    store.name_lanes(std::move(lanes));
}

void AmsBackendAfc::on_lane_records_read_locked() {
    // Provisional numbers may put a record on another lane.
    if (lane_order_ && override_store_) {
        override_store_->migrate_numbered_records();
    }
}

int AmsBackendAfc::bypass_lane_index_locked() const {
    return slots_.is_initialized() ? ams::kNamedBypassIndex : -1;
}

void AmsBackendAfc::refile_slot_locked(int slot_index) {
    const ams::LaneId lane = lane_id(slot_index);
    ams::reset_lane_to_machine_readings(lane);
    ams::drop_lane_source(lane, ams::ObservationSource::Firmware);
    ams::drop_lane_source(lane, ams::ObservationSource::Sensed);
    overrides_.erase(slot_index);
    auto* entry = slots_.get_mut(slot_index);
    if (!entry) {
        return;
    }
    if (const auto stated = lane_firmware_readings_.find(entry->backend_name);
        stated != lane_firmware_readings_.end()) {
        ams::ingest(lane, stated->second.cache);
        ams::ingest(lane, stated->second.metered);
    }
    if (const auto present = slot_status_reports_filament(entry->info.status)) {
        ams::Observation sensed(ams::ObservationSource::Sensed);
        sensed.present = *present;
        ams::ingest(lane, sensed);
    }
    paint_lane_locked(slot_index, entry->info);
}

/**
 * @brief Rebuilds system_info_.units from unit_lane_map_ (unit_name -> [lane_names]).
 *
 * Slot data (colors, materials, status) follows its lane by name.
 *
 * @pre mutex_ must be held by caller (via handle_status → apply_afc_state)
 */
void AmsBackendAfc::reorganize_slots() {
    // By lowest lane number, so the physical order is kept (e.g., the unit with lane0-3 before the
    // one with lane12-15, regardless of unit name).
    UnitLanes present(unit_lane_map_.begin(), unit_lane_map_.end());
    for (auto& [name, lanes] : present) {
        std::sort(lanes.begin(), lanes.end(), natural_less);
    }
    std::sort(present.begin(), present.end(), [](const auto& a, const auto& b) {
        int min_a = a.second.empty() ? INT_MAX : trailing_number(a.second.front());
        int min_b = b.second.empty() ? INT_MAX : trailing_number(b.second.front());
        if (min_a != min_b)
            return min_a < min_b;
        return a.first < b.first;
    });

    std::vector<std::string> names_before;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        names_before.push_back(slots_.name_of(i));
    }
    // One unit keeps the registry as it stands, unless the registry holds a lane
    // that unit does not list: a pooled spare bay (BridgeBox) is an AFC_lane from
    // startup but belongs to no unit until a unit plugged in later claims it.
    const bool one_unit_has_all =
        present.size() == 1 && (!lane_order_ || lane_order_->size() == 1) &&
        std::all_of(names_before.begin(), names_before.end(), [&](const std::string& lane) {
            const auto& lanes = present.front().second;
            return std::find(lanes.begin(), lanes.end(), lane) != lanes.end();
        });
    if ((present.empty() && !lane_order_) ||
        (one_unit_has_all && !(system_info_.units.empty() || system_info_.units[0].absent))) {
        if (one_unit_has_all) {
            const std::string& unit_name = present.front().first;
            lane_order_ = UnitLanes{{unit_name, names_before}};
            if (numbered_lanes_.empty()) {
                numbered_lanes_ = names_before;
                name_record_lanes_locked();
            }
            system_info_.units[0].name = unit_name;
            for (const auto& uinfo : unit_infos_) {
                if (uinfo.type + " " + uinfo.name == unit_name) {
                    system_info_.units[0].display_name = uinfo.name;
                    break;
                }
            }
        }
        refresh_unit_toolhead_sensors_unlocked();
        apply_unit_environment();
        return;
    }

    if (!lane_order_) {
        lane_order_ = present;
    } else if (UnitLanes order = *lane_order_; extend_lane_order(order, present)) {
        lane_order_ = std::move(order);
    } else {
        spdlog::warn("[AMS AFC] A lane moved to another unit; numbering the slots anew");
        lane_order_ = present;
        numbered_lanes_.clear();
    }
    reorder_slots_by_name_unlocked(*lane_order_);
    if (numbered_lanes_.empty()) {
        for (int i = 0; i < slots_.slot_count(); ++i) {
            numbered_lanes_.push_back(slots_.name_of(i));
        }
    }

    // Every unit is built anew. What is not derived again below is gone, because the parser that
    // wrote it may not run again for minutes. A unit that left keeps what described it.
    const std::vector<AmsUnit> units_before = std::move(system_info_.units);
    system_info_.units.clear();
    int global_slot_offset = 0;

    for (const auto& [unit_name, lanes] : *lane_order_) {
        const auto before = std::find_if(
            units_before.begin(), units_before.end(),
            [&, &unit_name = unit_name](const auto& u) { return u.name == unit_name; });
        const bool was_absent = before != units_before.end() && before->absent;
        const bool absent = unit_lane_map_.count(unit_name) == 0;
        if (absent && !was_absent) {
            clear_departed_unit_locked(unit_name, lanes);
        }

        AmsUnit unit;
        if (absent && before != units_before.end()) {
            unit = *before;
            unit.slots.clear();
            unit.environment.reset();
            unit.buffer_health.reset();
        }
        unit.absent = absent;
        unit.unit_index = static_cast<int>(system_info_.units.size());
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

        // By the unit's hub list (an OpenAMS hub has a name of its own), else a hub named like the
        // unit.
        unit.has_hub_sensor = false;
        unit.hub_sensor_triggered = false;
        if (!absent) {
            apply_unit_hub_sensor_locked(unit);
        }

        // Populate slots from registry entries (preserves colors, materials, etc.)
        for (int i = 0; i < unit.slot_count; ++i) {
            int gi = global_slot_offset + i;
            auto* entry = slots_.get_mut(gi);
            if (!entry) {
                continue;
            }
            // Back again, the lane has yet to say what it holds: empty would make its spool look
            // just inserted.
            if (was_absent && !absent && entry->info.status == SlotStatus::EMPTY) {
                entry->info.status = SlotStatus::UNKNOWN;
            }
            unit.slots.push_back(entry->info);
        }

        system_info_.units.push_back(std::move(unit));
        global_slot_offset += static_cast<int>(lanes.size());
    }

    system_info_.total_slots = global_slot_offset;

    name_record_lanes_locked();

    // Only the provisional numbers move, and a slot that is new.
    bool refiled = false;
    const int slots = std::max(static_cast<int>(names_before.size()), slots_.slot_count());
    for (int i = 0; i < slots; ++i) {
        const std::string before =
            i < static_cast<int>(names_before.size()) ? names_before[i] : std::string();
        if (before != slots_.name_of(i)) {
            refile_slot_locked(i);
            refiled = true;
        }
    }
    if (refiled && override_store_) {
        lifetime_.token().defer("AmsBackendAfc::reread_records_of_moved_lanes",
                                [this]() { reread_lane_records(); });
    }

    // The buffer parser runs again only when a buffer changes.
    apply_buffer_health_to_units();
    refresh_unit_toolhead_sensors_unlocked();
    apply_unit_environment();

    spdlog::info("[AMS AFC] Reorganized into {} units, {} total slots", system_info_.units.size(),
                 system_info_.total_slots);
}

} // namespace helix
