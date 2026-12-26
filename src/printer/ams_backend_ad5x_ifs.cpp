// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"

#include "ams_backend_ad5x_ifs_internal.h"
#include "core/text_io.h"
#include "firmware_lane_writer.h"
#include "hardware_object_table.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "print_lifecycle_state.h"
#include "print_start_params.h"
#include "printer_discovery.h"
#include "zmod_color_status.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix {

using json = nlohmann::json;

using ams_backend_ad5x_ifs_detail::ifs_units;
using ams_backend_ad5x_ifs_detail::kZmodChangeMacro;

namespace ams_backend_ad5x_ifs_detail {

[[nodiscard]] std::vector<std::pair<std::string, std::vector<std::string>>> ifs_units(int ports) {
    constexpr int kPortsPerUnit = ad5x::kDefaultPorts;
    std::vector<std::pair<std::string, std::vector<std::string>>> units;
    const int unit_count = (ports + kPortsPerUnit - 1) / kPortsPerUnit;
    for (int u = 0; u < unit_count; ++u) {
        std::vector<std::string> names;
        for (int p = u * kPortsPerUnit + 1; p <= std::min(ports, (u + 1) * kPortsPerUnit); ++p) {
            names.push_back(std::to_string(p));
        }
        units.emplace_back(unit_count == 1 ? std::string{"IFS"} : fmt::format("IFS {}", u + 1),
                           std::move(names));
    }
    return units;
}

} // namespace ams_backend_ad5x_ifs_detail

AmsBackendAd5xIfs::AmsBackendAd5xIfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    tool_map_.fill(kUnmappedPort);
    port_presence_.fill(false);

    slots_.initialize_units(ifs_units(kDefaultPorts));

    system_info_.type = AmsType::AD5X_IFS;
    system_info_.type_name = "AD5X IFS";
    system_info_.total_slots = kDefaultPorts;
    // Bypass is offered once the firmware shows a mode to switch for it (get_system_info()). The
    // Forge-X module has none, so there it stays behind "Enable Bypass Controls".
    system_info_.supports_bypass = false;
    // Whether it is on; whether there is any comes from get_endless_spool_capabilities().
    system_info_.endless_spool_enabled = false;
    system_info_.supports_purge = false;
}

AmsBackendAd5xIfs::~AmsBackendAd5xIfs() = default;

bool AmsBackendAd5xIfs::owns_filament_sensor(const std::string& bare_name,
                                             const helix::PrinterDiscovery& discovery) {
    (void)discovery; // IFS sensor names are fixed patterns; no discovery needed.
    if (bare_name == "ifs_motion_sensor" || bare_name == "head_switch_sensor") {
        return true;
    }
    // Z-Mod publishes them under sections of its own (zmod_ifs_switch_sensor,
    // zmod_ifs_motion_sensor), whose names keep that prefix here.
    if (helix::hw::classify_object(bare_name).kind ==
        helix::hw::ObjectKind::BackendFilamentSensor) {
        return true;
    }
    // The plugins' per-port sensors, and an older Z-Mod's.
    if (bare_name.rfind("_ifs_port_sensor_", 0) == 0 ||
        bare_name.rfind("_ifs_motion_sensor_", 0) == 0) {
        return true;
    }
    // The standalone module's toolhead sensor carries this plain stock name. Safe to claim: only a
    // printer already detected as an AD5X IFS gets here.
    if (bare_name == "toolhead") {
        return true;
    }
    return false;
}

std::vector<std::string>
AmsBackendAd5xIfs::required_status_objects(const helix::PrinterDiscovery& hw) {
    std::vector<std::string> objects{"save_variables"};

    const auto& available = hw.printer_objects();
    for (const char* name : {"ifs", "ifs_materials", "zmod_ifs", "zmod_color", kZmodChangeMacro}) {
        if (std::find(available.begin(), available.end(), name) != available.end()) {
            objects.emplace_back(name);
        }
    }
    for (auto& name : helix::lane_writer::required_status_objects(hw)) {
        objects.emplace_back(std::move(name));
    }
    return objects;
}

void AmsBackendAd5xIfs::set_discovery(const helix::PrinterDiscovery& discovery) {
    bin_purge_macros_ = bin_purge_macros(discovery);
    print_start_takes_tool_slots_ = helix::print_start::takes_tool_slots(discovery);
    keeps_afc_lane_map_ = discovery.has_zmod_afc();
    has_zmod_settings_macro_ = discovery.has_macro(zmod_direct_feed::kSaveMacro);
    has_ifs_vars_macro_ = discovery.has_macro("_IFS_VARS");
    lane_writer_awaited_ = helix::lane_writer::firmware_may_write_lane_records(discovery);
    lane_writer_objects_ = helix::lane_writer::required_status_objects(discovery);
    spdlog::debug("{} Purge bin route: _G28={} _GOTO_TRASH={} PURGE_FILAMENT={}", backend_log_tag(),
                  bin_purge_macros_.home_if_needed, bin_purge_macros_.goto_bin,
                  bin_purge_macros_.stock_purge);
}

std::string AmsBackendAd5xIfs::purge_preamble_gcode(bool job_holds_machine) const {
    return bin_purge_preamble(bin_purge_macros_, job_holds_machine);
}

void AmsBackendAd5xIfs::on_started() {
    vendor_push_.reset();
    if (api_) {
        // Until the firmware says whether it writes lane_data, nothing of ours may reach it.
        if (!lane_writer_awaited_) {
            open_ifs_lane_records(false);
        }

        // The firmware forgets the seated lane in a power cycle (#1065). The port count arrives
        // later, so remembered_unload_lane_locked() checks the lane against it.
        std::optional<int> seated =
            override_store_
                ? override_store_->load_seated_slot_blocking()
                : helix::ams::FilamentSlotOverrideStore(api_, "ifs").load_seated_slot_blocking();
        if (seated.has_value() && (*seated < 0 || *seated >= kMaxPorts)) {
            seated.reset();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            persisted_seated_slot_ = seated;
        }
        if (seated.has_value()) {
            spdlog::info("{} Restored remembered seated lane: slot {}", backend_log_tag(), *seated);
        }
    }

    detect_local_adventurer_json_path();

    if (!client_)
        return;

    auto token = lifetime_.token();
    json query_objects = json_util::null_object(
        {"save_variables",
         // save_variables rows outlive the plugin, so its macro is asked for too.
         "gcode_macro _ifs_vars", "filament_switch_sensor _ifs_port_sensor_1",
         "filament_switch_sensor _ifs_port_sensor_2", "filament_switch_sensor _ifs_port_sensor_3",
         "filament_switch_sensor _ifs_port_sensor_4", "filament_switch_sensor head_switch_sensor",
         "filament_motion_sensor ifs_motion_sensor", "zmod_ifs_switch_sensor head_switch_sensor",
         "zmod_ifs_motion_sensor ifs_motion_sensor",
         // Either firmware's objects: Moonraker drops the ones a printer does not have.
         "zmod_ifs", "zmod_color", "ifs", "ifs_materials", kZmodChangeMacro,
         // The module's toolhead sensor.
         "filament_switch_sensor toolhead", "webhooks"});
    // The nozzle temperature is what tells heating from the phases after it.
    query_objects["extruder"] = json_util::string_array({"target", "temperature"});
    if (lane_writer_awaited_) {
        ++lane_writer_session_;
        register_lane_writer_ready_listener();
        query_lane_writer(1);
    }
    client_->send_jsonrpc(
        "printer.objects.query", json_util::objects_params(std::move(query_objects)),
        [this, token](const json& response) {
            // Background thread: no member is touched here.
            bool macro_exists = false;
            bool klippy_ready = false;
            bool have_status = false;
            json status_copy;
            if (const json* status_obj = json_util::find_path(response, "result", "status")) {
                const auto& status = *status_obj;
                // Klipper answers `{}` for an object that does not exist, so only a macro with
                // variables counts as there.
                const json* ifs_vars = json_util::find_object(status, "gcode_macro _ifs_vars");
                macro_exists = ifs_vars && !ifs_vars->empty();
                if (const json* webhooks = json_util::find_member(status, "webhooks")) {
                    if (const auto state = json_util::read_field<std::string>(*webhooks, "state")) {
                        klippy_ready = *state == "ready";
                    }
                }
                status_copy = status;
                have_status = true;
            }

            token.defer("Ad5xIfsBackend::on_started_apply",
                        [this, macro_exists, klippy_ready, have_status,
                         status_copy = std::move(status_copy)]() mutable {
                            if (have_status) {
                                // Before handle_status(), which reads it.
                                {
                                    std::lock_guard<std::mutex> lock(mutex_);
                                    if (macro_exists) {
                                        ifs_macro_confirmed_missing_ = false;
                                    }
                                }

                                handle_status(status_copy);
                            }
                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                spdlog::debug("{} Initial query: has_ifs_vars={}, macro_exists={}, "
                                              "klippy_ready={}, has_per_port_sensors={}, "
                                              "head_filament={}, "
                                              "port_presence=[{},{},{},{}], "
                                              "colors=[{},{},{},{}]",
                                              backend_log_tag(), has_ifs_vars_, macro_exists,
                                              klippy_ready, has_per_port_sensors_, head_filament_,
                                              port_presence_[0], port_presence_[1],
                                              port_presence_[2], port_presence_[3], colors_[0],
                                              colors_[1], colors_[2], colors_[3]);
                            }

                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                if (!macro_exists && has_ifs_vars_) {
                                    spdlog::warn("{} save_variables contain {}_ data but _IFS_VARS "
                                                 "macro not found — clearing has_ifs_vars_ "
                                                 "(tool-mapping from save_variables disabled)",
                                                 backend_log_tag(), var_prefix_);
                                    demote_ifs_vars_locked();
                                }
                            }

                            // Color and type come from the file and GET_ZCOLOR with a plugin too:
                            // Z-Mod does not read the plugin's own copies.
                            spdlog::info("{} Reading Adventurer5M.json + GET_ZCOLOR SILENT=1 for "
                                         "color truth",
                                         backend_log_tag());
                            read_adventurer_json();
                            fetch_user_cfg_materials();
                            fetch_filament_json();
                            register_zcolor_listener();
                            helix::subscribe_vendor_state(
                                *client_, "ifs_vendor_state", kVendorPushVendor, lifetime_.token(),
                                [this](const json& payload) { on_vendor_state(payload); });
                            // Z-Mod answers GET_ZCOLOR only once Klipper is ready.
                            register_klippy_ready_listener();
                            if (klippy_ready) {
                                schedule_zcolor_query("startup");
                            } else {
                                spdlog::info("{} Deferring GET_ZCOLOR SILENT=1 until klippy ready",
                                             backend_log_tag());
                            }
                        });
        });
}

void AmsBackendAd5xIfs::on_stopping() {
    unregister_moonraker_listeners();
    vendor_push_.reset();
    // Nothing left over from this session may act on the next. stop() holds mutex_ here.
    ++lane_writer_session_;
    lane_writer_waits_for_klippy_ = false;
    firmware_writes_lane_records_.reset();
    firmware_identities_.clear();
    own_lane_extras_.reset();
    private_store_empty_.reset();
    lane_extras_carried_ = false;
}

void AmsBackendAd5xIfs::request_resync() {
    refresh_lane_records();
    // The module pushes its state, the file's changes included.
    if (ifs_module_live_.load()) {
        spdlog::info("{} request_resync(): standalone module live — subscription is the truth, "
                     "nothing to re-read",
                     backend_log_tag());
        return;
    }
    spdlog::info("{} request_resync(): re-reading Adventurer5M.json + GET_ZCOLOR",
                 backend_log_tag());
    read_adventurer_json();
    schedule_zcolor_query("manual_resync");
}

AmsSystemInfo AmsBackendAd5xIfs::system_info_locked() const {
    auto info = slots_.build_system_info(system_info_);
    // Without a head switch there is no toolhead sensor to show.
    for (auto& unit : info.units) {
        unit.has_toolhead_sensor = head_switch_seen_;
        unit.connected = ifs_answering();
    }

    // Also shown wherever the firmware reports bypass on, so one switched on elsewhere can be
    // switched off.
    if (firmware_switches_bypass_locked() || bypass_pending_.value_or(firmware_bypass_locked())) {
        info.supports_bypass = true;
    }

    info.tool_to_slot_map.clear();
    for (int t = 0; t < kToolMapSize; ++t) {
        int port = tool_map_[static_cast<size_t>(t)];
        if (valid_port(port)) {
            info.tool_to_slot_map.push_back(port - 1);
        } else {
            info.tool_to_slot_map.push_back(-1);
        }
    }

    return info;
}

bool AmsBackendAd5xIfs::zmod_direct_feed_applies_locked() const {
    return has_zmod_settings_macro_ && !has_ifs_vars_macro_ && !has_ifs_vars_ &&
           !ifs_module_live_.load();
}

bool AmsBackendAd5xIfs::firmware_switches_bypass_locked() const {
    // Not before the settings were read: the user's own values must be saved first.
    return (zmod_direct_feed_applies_locked() && zmod_feed_.has_value()) || has_ifs_vars_;
}

bool AmsBackendAd5xIfs::firmware_bypass_locked() const {
    if (zmod_direct_feed_applies_locked()) {
        return zmod_feed_ && zmod_direct_feed::feeds_direct(*zmod_feed_);
    }
    return external_mode_;
}

void AmsBackendAd5xIfs::settle_bypass_pending_locked() {
    if (!bypass_pending_) {
        return;
    }
    // A frame from before the firmware ran the command says nothing about it.
    if (firmware_bypass_locked() == *bypass_pending_ || bypass_write_answered_) {
        bypass_pending_.reset();
    }
}

bool AmsBackendAd5xIfs::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A command not echoed yet counts: the external spool's Load acts on what was asked for.
    if (bypass_pending_) {
        return *bypass_pending_;
    }
    return firmware_bypass_locked();
}

bool AmsBackendAd5xIfs::can_unload_from_toolhead(int slot_index) const {
    // The active lane, or any lane while the head holds filament and the firmware has dropped its
    // pointer after a runout or a print's end (#995). head_filament_ is right here, motion sensor
    // included: this only offers Unload, unload_route_locked() decides heated or cold. A negative
    // slot is out of range, not "whatever is active".
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (slot_index >= 0 && (system_info_.current_slot == slot_index ||
                                (head_filament_ && system_info_.current_slot < 0))) {
            return true;
        }
    }
    return AmsBackend::can_unload_from_toolhead(slot_index);
}

PathSegment AmsBackendAd5xIfs::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (head_reads_loaded_locked()) {
        return PathSegment::NOZZLE;
    }
    if (ifs_answering() && active_tool_ >= 0 && active_tool_ < kToolMapSize) {
        int port = tool_map_[static_cast<size_t>(active_tool_)];
        if (valid_port(port) && port_presence_[static_cast<size_t>(port - 1)]) {
            return PathSegment::LANE;
        }
    }
    return PathSegment::NONE;
}

PathSegment AmsBackendAd5xIfs::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!valid_slot(slot_index)) {
        return PathSegment::NONE;
    }

    auto idx = static_cast<size_t>(slot_index);
    bool is_active = (system_info_.current_slot == slot_index);
    // With the IFS offline only the head switch, on the printer's own board, still speaks.
    if (!ifs_answering()) {
        return is_active && head_reads_loaded_locked() ? PathSegment::NOZZLE : PathSegment::NONE;
    }
    if (!port_presence_[idx]) {
        return PathSegment::NONE;
    }

    if (is_active && head_filament_) {
        return PathSegment::NOZZLE;
    }

    if (is_active) {
        return PathSegment::LANE;
    }
    return PathSegment::HUB;
}

PathSegment AmsBackendAd5xIfs::infer_error_segment() const {
    return PathSegment::NONE;
}

AmsBackendAd5xIfs::IfsPlugin AmsBackendAd5xIfs::get_plugin() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!has_ifs_vars_) {
        return IfsPlugin::None;
    }
    return var_prefix_ == "bambufy" ? IfsPlugin::Bambufy : IfsPlugin::LessWaste;
}

std::optional<bool> AmsBackendAd5xIfs::plugin_backup_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ifs_backup_variable_;
}

bool AmsBackendAd5xIfs::runout_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return runout_active_;
}

int AmsBackendAd5xIfs::backup_state_locked() const {
    if (!has_ifs_vars_) {
        return kBackupOn;
    }
    if (!ifs_backup_variable_.has_value()) {
        return kBackupUnknown;
    }
    return *ifs_backup_variable_ ? kBackupOn : kBackupOff;
}

std::optional<std::vector<std::string>> AmsBackendAd5xIfs::get_supported_materials() const {
    std::vector<std::string> result(kStockWhitelist.begin(), kStockWhitelist.end());

    // Z-Mod takes these like the stock ones (#904).
    auto lower = [](const std::string& s) {
        std::string out = s;
        out = helix::text_io::to_lower(out);
        return out;
    };
    auto already_present = [&](const std::string& name) {
        std::string n_lc = lower(name);
        for (const auto& existing : result) {
            if (lower(existing) == n_lc) {
                return true;
            }
        }
        return false;
    };
    {
        // Not mutex_, which a caller through normalize_material() already holds.
        std::lock_guard<std::mutex> lock(custom_types_mutex_);
        for (const auto& name : custom_material_types_) {
            if (!already_present(name)) {
                result.push_back(name);
            }
        }
    }
    return result;
}

std::vector<std::pair<std::string, std::string>> AmsBackendAd5xIfs::get_material_aliases() const {
    // Without these the database's group would turn them into PLA.
    return {
        {"Silk", "SILK"},
        {"Silk PLA", "SILK"},
        {"PLA Silk", "SILK"},
    };
}

} // namespace helix

#endif // HELIX_HAS_IFS
