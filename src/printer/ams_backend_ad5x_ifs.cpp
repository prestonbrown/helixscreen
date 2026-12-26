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
    : AmsSubscriptionBackend(api, client) {
    tool_map_.fill(kUnmappedPort);
    port_presence_.fill(false);

    slots_.initialize_units(ifs_units(kDefaultPorts));

    system_info_.type = AmsType::AD5X_IFS;
    system_info_.type_name = "AD5X IFS";
    system_info_.total_slots = kDefaultPorts;
    // Bypass is a spool fed straight into the toolhead, past the IFS. It is
    // offered once the firmware shows a mode to switch for it (stock Z-Mod's
    // direct feed, the plugins' `external`; get_system_info()). The Forge-X
    // module has none, so there it stays behind "Enable Bypass Controls".
    system_info_.supports_bypass = false;
    // The ENABLE bit only; AVAILABILITY comes from
    // get_endless_spool_capabilities(), which reads the _IFS_VARS latch. False
    // until a plugin's variable_backup is actually seen.
    system_info_.endless_spool_enabled = false;
    system_info_.supports_purge = false;
}

AmsBackendAd5xIfs::~AmsBackendAd5xIfs() = default;

bool AmsBackendAd5xIfs::owns_filament_sensor(const std::string& bare_name,
                                             const helix::PrinterDiscovery& discovery) {
    (void)discovery; // IFS sensor names are fixed patterns; no discovery needed.
    // Native ZMOD post-hub motion sensor + toolhead switch.
    if (bare_name == "ifs_motion_sensor" || bare_name == "head_switch_sensor") {
        return true;
    }
    // Native Z-Mod publishes these same sensors under custom module namespaces
    // (zmod_ifs_switch_sensor / zmod_ifs_motion_sensor) instead of the stock
    // filament_switch_sensor / filament_motion_sensor sections. The hardware-side
    // strip only removes the stock prefixes, so the bare_name still carries the
    // zmod namespace; the object table knows those names, so the head/motion
    // sensors aren't surfaced as generic runout sensors.
    if (helix::hw::classify_object(bare_name).kind ==
        helix::hw::ObjectKind::BackendFilamentSensor) {
        return true;
    }
    // lessWaste per-port HUB sensors (_ifs_port_sensor_{1..4}) and older ZMOD
    // per-port motion sensors (_ifs_motion_sensor_N).
    if (bare_name.rfind("_ifs_port_sensor_", 0) == 0 ||
        bare_name.rfind("_ifs_motion_sensor_", 0) == 0) {
        return true;
    }
    // Standalone IFS module: its toolhead sensor registers as a STOCK
    // filament_switch_sensor named "toolhead" (its frames are the
    // head-presence authority on that firmware), so nothing about the name
    // itself marks it. Claimed by exact shape only - and this predicate only
    // ever runs for a printer already detected as AD5X IFS
    // (AmsBackend::sensor_belongs_to_backend routes on mmu_type), so a
    // differently-firmwared printer's sensor that happens to be named
    // "toolhead" never reaches this branch. Per-channel presence is read from
    // the module's structured `ifs` status object, not from individual
    // sensors, so no "lane<N>" name is claimed here.
    if (bare_name == "toolhead") {
        return true;
    }
    return false;
}

std::vector<std::string>
AmsBackendAd5xIfs::required_status_objects(const helix::PrinterDiscovery& hw) {
    // Colors, types and the tool mapping. Present on every AD5X.
    std::vector<std::string> objects{"save_variables"};

    // "ifs" is the standalone [ifs] module — board state, presence, activity,
    // and the live tool_map the remap gate reads. `ifs_materials` is its slot
    // registry view onto Adventurer5M.json. zmod_ifs / zmod_color are ZMOD's
    // own IFS objects, published as real Klipper objects from ghzserg/z_ad5x#12
    // onward; on module firmware that pair is simply absent, and vice versa.
    // Klipper's objects/list only carries objects that implement get_status(),
    // so listing them IS the capability check.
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
        // Where the firmware may write lane_data itself, the store opens once
        // a status frame says whether it does (apply_lane_writer_status()):
        // until then nothing of ours may reach lane_data.
        if (!lane_writer_awaited_) {
            open_ifs_lane_records(false);
        }

        // Restore the last-known seated lane (#1065 power-cycle floor). The
        // firmware forgets the seated channel across a reboot, so this is the only
        // way to relabel Unload/Eject correctly when IFS_STATUS returns Chan=0 with
        // a lane still physically at the head. A value past any port the
        // firmware could drive is discarded; the port count itself arrives by
        // subscription after this, so remembered_unload_lane_locked() checks
        // the lane against it at use.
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

    // Resolve the on-disk Adventurer5M.json path so write_adventurer_json()
    // can bypass the broken Moonraker upload path. Done after override-store
    // setup so failure here doesn't block override loading. Safe no-op when
    // we're remote, the file isn't present, or it isn't writable.
    detect_local_adventurer_json_path();

    if (!client_)
        return;

    auto token = lifetime_.token();
    json query_objects = json_util::null_object(
        {"save_variables",
         // Verify _IFS_VARS macro actually exists (not just save_variables data)
         "gcode_macro _ifs_vars",
         // lessWaste plugin: per-port filament switch sensors
         "filament_switch_sensor _ifs_port_sensor_1", "filament_switch_sensor _ifs_port_sensor_2",
         "filament_switch_sensor _ifs_port_sensor_3", "filament_switch_sensor _ifs_port_sensor_4",
         // Shared: head switch sensor (both lessWaste and native ZMOD)
         "filament_switch_sensor head_switch_sensor",
         // Native ZMOD IFS: single motion sensor (replaces per-port sensors)
         "filament_motion_sensor ifs_motion_sensor",
         // Native Z-Mod custom-module namespaces — the live AD5X pushes
         // its head switch + motion sensor under zmod_ifs_* sections
         // (no stock filament_*_sensor section exists), so query both.
         "zmod_ifs_switch_sensor head_switch_sensor", "zmod_ifs_motion_sensor ifs_motion_sensor",
         // Native ZMOD's own IFS objects, on firmware that publishes
         // them (ghzserg/z_ad5x#12). Moonraker drops objects this
         // printer does not have, which is how every other
         // mutually-exclusive pair in this list already works.
         "zmod_ifs", "zmod_color",
         // Standalone IFS module's objects - same drop-if-absent
         // rule, so one query serves either firmware. `ifs` doubles
         // as the remap capability gate: its tool_map key arms
         // set_tool_mapping(), and a frame without it leaves the
         // gate closed, same as a printer without the module.
         "ifs", "ifs_materials", kZmodChangeMacro,
         // The module's toolhead sensor registers under this stock
         // name ([ifs_toolhead_sensor toolhead]); its frames are the
         // head-presence authority on that firmware.
         "filament_switch_sensor toolhead",
         // Klippy state — GET_ZCOLOR SILENT=1 only works once zmod is
         // initialised, so we gate the initial query on webhooks.state == "ready".
         "webhooks"});
    // Extruder temp/target: primary signal for the load/unload phase tracker
    // (HEATING completion). Without this the IFS unload silently heats for
    // ~2.5 min with no feedback.
    query_objects["extruder"] = json_util::string_array({"target", "temperature"});
    if (lane_writer_awaited_) {
        ++lane_writer_session_;
        register_lane_writer_ready_listener();
        query_lane_writer(1);
    }
    client_->send_jsonrpc(
        "printer.objects.query", json_util::objects_params(std::move(query_objects)),
        [this, token](const json& response) {
            // BG THREAD: extract local copies of what we need; no `this` access.
            // save_variables may contain lessWaste/bambufy data from a partially
            // installed plugin, but the macro itself might not be loaded in
            // Klipper — we still flag macro_exists so the main-thread apply can
            // update the latch correctly.
            bool macro_exists = false;
            bool klippy_ready = false;
            bool have_status = false;
            json status_copy;
            if (const json* status_obj = json_util::find_path(response, "result", "status")) {
                const auto& status = *status_obj;
                // Klipper/Kalico's webhooks _do_query() (klippy/webhooks.py)
                // returns `{}` for objects that don't exist — the key is
                // still present in the response. So `status.contains(...)` is
                // always true after a successful query, even on stock zmod
                // without lessWaste/bambufy. Distinguish a real macro by the
                // presence of its variables: lessWaste/bambufy's _IFS_VARS
                // macro declares variable_colors / variable_tools / etc., so
                // a real macro's get_status() returns a non-empty dict.
                //
                // Only the existence bool is extracted here; the dict itself
                // survives into status_copy below and handle_status()
                // reads its `variable_*` payload (apply_ifs_vars_macro_locked).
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

            // MAIN THREAD: apply latch, run handle_status, log, and
            // launch the follow-up chain (each call accesses api_/client_).
            token.defer("Ad5xIfsBackend::on_started_apply",
                        [this, macro_exists, klippy_ready, have_status,
                         status_copy = std::move(status_copy)]() mutable {
                            if (have_status) {
                                // Update latch BEFORE handle_status so
                                // apply_save_variables_locked sees the correct state.
                                // ifs_macro_confirmed_missing_ starts true
                                // (pessimistic) and is only cleared here when
                                // the macro exists.
                                {
                                    std::lock_guard<std::mutex> lock(mutex_);
                                    if (macro_exists) {
                                        ifs_macro_confirmed_missing_ = false;
                                    }
                                    // !macro_exists: latch stays true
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

                            // Safety net: if apply_save_variables_locked somehow set
                            // has_ifs_vars_ despite the latch (shouldn't
                            // happen), force it back off for missing macros.
                            // has_ifs_vars_ only gates tool-mapping /
                            // current_tool / external reads from
                            // save_variables — color/type writes use
                            // CHANGE_ZCOLOR for every user regardless.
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

                            // Adventurer5M.json + GET_ZCOLOR SILENT=1 are
                            // zmod's authoritative color/type sources for ALL
                            // AD5X IFS users. lessWaste/bambufy _IFS_VARS
                            // save_variables (less_waste_colors /
                            // bambufy_colors) live in a private namespace zmod
                            // does not read, so we never trust them for
                            // color/type — only for tool-mapping and friends.
                            // Register the listeners + fire the initial query
                            // unconditionally.
                            spdlog::info("{} Reading Adventurer5M.json + GET_ZCOLOR SILENT=1 for "
                                         "color truth",
                                         backend_log_tag());
                            read_adventurer_json();
                            // One-shot fetch of zmod's user-defined material
                            // types from /mod_data/user.cfg. Independent of
                            // the json/gcode pipelines — best-effort, 404 on
                            // non-zmod printers is silent.
                            fetch_user_cfg_materials();
                            // One-shot fetch of zmod's per-filament-type
                            // unload table (/mod_data/filament.json) so
                            // eject_lane() retracts the full tube length at the
                            // configured speed. Best-effort; 404 on non-zmod
                            // printers is silent and falls back to 1000/1200.
                            fetch_filament_json();
                            register_zcolor_listener();
                            helix::subscribe_vendor_state(
                                *client_, "ifs_vendor_state", kVendorPushVendor, lifetime_.token(),
                                [this](const json& payload) { on_vendor_state(payload); });
                            // notify_klippy_ready catches startup and
                            // FIRMWARE_RESTART; it's the point at which zmod
                            // is initialised and GET_ZCOLOR returns populated
                            // results.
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
    // Who writes lane_data is asked again at the next start; nothing a query,
    // retry or read of this session left behind may act on the next one.
    // stop() holds mutex_ here.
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
    // Standalone module: state arrives by subscription (the module re-reads
    // Adventurer5M.json on mtime change and publishes the diff through
    // ifs_materials), so a manual resync has nothing to fetch — the standing
    // subscription is the refresh.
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

AmsSystemInfo AmsBackendAd5xIfs::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // Check for stuck operations on every UI poll, not just status updates.
    // This catches cases where the printer goes silent (network drop, Klipper crash).
    const_cast<AmsBackendAd5xIfs*>(this)->check_action_timeout();

    auto info = slots_.build_system_info(system_info_);
    // Motion-only firmware publishes no head switch: no toolhead sensor to show.
    for (auto& unit : info.units) {
        unit.has_toolhead_sensor = head_switch_seen_;
        unit.connected = ifs_answering();
    }

    // Offered where the firmware has a bypass mode to switch, and wherever it
    // reports bypass on, so a user who switched it on outside HelixScreen can
    // see it and switch it off.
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
    // Direct feed is offered once a save_variables frame has been read: enable_bypass()
    // refuses before it, as it must not save defaults over the user's own values.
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
    // A frame from before the firmware ran the write says nothing about it.
    if (firmware_bypass_locked() == *bypass_pending_ || bypass_write_answered_) {
        bypass_pending_.reset();
    }
}

bool AmsBackendAd5xIfs::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // The write is asked for but not yet echoed: a caller acting on the
    // toggle (the external spool's Load) reads the state it asked for.
    if (bypass_pending_) {
        return *bypass_pending_;
    }
    return firmware_bypass_locked();
}

bool AmsBackendAd5xIfs::can_unload_from_toolhead(int slot_index) const {
    // The slot the firmware reports as active is always unloadable: a runout
    // clears the head sensor and drops the display status below LOADED, but the
    // filament is still seated in the IFS and must be retractable to recover.
    // Read current_slot (and head_filament_) under the lock, then defer to the
    // base LOADED check without holding mutex_ (get_slot_info re-acquires the
    // non-recursive lock).
    //
    // Two locked conditions open the gate:
    //   1. The firmware reports this slot as the active/current slot.
    //   2. The toolhead sensor reports filament present (head_filament_) AND the
    //      firmware has no active-slot pointer (current_slot < 0). The stock-ZMOD
    //      firmware can drop its pointer to -1 (emitting "Extruder: None" after a
    //      runout or print-end) while filament is still seated in the toolhead.
    //      Condition 1 then never matches, so without this the physically-present
    //      filament would be unremovable. Since the true origin lane is unknown,
    //      every valid slot is reported unloadable; unload_filament() then sends
    //      the current-channel toolhead unload (IFS_REMOVE_CURRENT_PRUTOK), which
    //      the firmware resolves from FFMInfo.channel regardless of slot index.
    //      Gating on current_slot < 0 leaves the normal known-active-slot case
    //      untouched: when the firmware knows the active slot, only that slot is
    //      unloadable (condition 1).
    //
    // The slot_index >= 0 guard is load-bearing: when no filament is loaded
    // current_slot is -1, so a caller passing -1 would otherwise match it and
    // wrongly report the (nonexistent) active slot as unloadable. Note the
    // opposite negative-index convention here vs. unload_filament(), where
    // slot_index < 0 deliberately means "unload whatever is active." This is a
    // per-slot capability query, so a negative index is simply out of range.
    //
    // Deliberately still the conflated head_filament_, NOT the switch pair the
    // unload router uses. This gate only decides whether the Unload affordance
    // is OFFERED; slot_unloads_to_toolhead() / do_unload_filament() then decide
    // heated-vs-cold, so a false "loaded" here cannot grind anything - it just
    // reaches a router that routes it correctly. The error that would hurt is a
    // false "empty", which hides the #995 recovery affordance while filament is
    // physically seated, and head_filament_ is the more permissive of the two
    // readings in exactly the case #995 is about (firmware dropped its pointer).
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
    // With the IFS offline no lane reading is confirmed. Only the head switch,
    // on the printer's own board, still speaks for the seated lane.
    if (!ifs_answering()) {
        return is_active && head_reads_loaded_locked() ? PathSegment::NOZZLE : PathSegment::NONE;
    }
    if (!port_presence_[idx]) {
        return PathSegment::NONE;
    }

    if (is_active && head_filament_) {
        return PathSegment::NOZZLE;
    }

    // Active slot in transit — filament is in the lane between gate and head
    if (is_active) {
        return PathSegment::LANE;
    }
    return PathSegment::HUB;
}

PathSegment AmsBackendAd5xIfs::infer_error_segment() const {
    // IFS doesn't report fine-grained error segments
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
    // Stock zMod's ANALOG_PRUTOK is always-on — there is no toggle, so this is
    // a definite ON, not Unknown. The runout log already includes `plugin=none`
    // for context, so `backup=1` on that line reads correctly.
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

    // Append user-defined types from bambufy_custom_types (save_variables) and
    // [zmod_ifs] filament_<NAME> (mod_data/user.cfg). zmod's COLOR macro
    // accepts these alongside the stock list, so they round-trip cleanly
    // through CHANGE_ZCOLOR / Adventurer5M.json without firmware rejection.
    // Including them here makes them appear in the edit modal dropdown AND
    // makes normalize_material()'s case-insensitive exact-match return them
    // unchanged on save (#904).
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
        // Use custom_types_mutex_ — NOT mutex_ — so callers that already hold
        // mutex_ (e.g., normalize_material() invoked inside write_port_locked)
        // don't deadlock.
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
    // Names that mean "silk PLA" in the 3D printing world but map to AD5X's
    // distinct SILK slot type. Without these, the compat_group fallback
    // routes them to "PLA" (because silk PLA IS chemically PLA) and users
    // lose the silk distinction on slot edits / Orca imports.
    return {
        {"Silk", "SILK"},
        {"Silk PLA", "SILK"},
        {"PLA Silk", "SILK"},
    };
}

} // namespace helix

#endif // HELIX_HAS_IFS
