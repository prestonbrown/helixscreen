// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"

#include "ams_fault_event.h"
#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "core/file_io.h"
#include "core/http_executor.h"
#include "core/run_after.h"
#include "core/static_subject_registry.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "error_wording.h"
#include "firmware_lane_writer.h"
#include "gcode_response_lines.h"
#include "hardware_object_table.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_fs.h"
#include "helix_regex.h"
#include "host_identity.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "max_flow.h"
#include "notice.h"
#include "post_op_cooldown_manager.h"
#include "print_lifecycle_state.h"
#include "print_start_params.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "temperature_rules.h"
#include "toolhead_homing.h"
#include "translation_loader.h"
#include "zmod_color_status.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <lvgl.h>
#include <thread>

namespace helix {

namespace hfs = fs;

using json = nlohmann::json;

namespace {

/// The heating phase's status line in the current language. The target and
/// the current temperature are independently optional (0 until an extruder
/// frame or a RESPOND line reports one), so it names only what is known.
std::string heating_detail(int target_deci, int current_deci) {
    const auto shown = [](int deci) {
        return units::format_display_temp(helix::temperature_rules::deci_to_degrees(deci));
    };
    if (target_deci > 0 && current_deci > 0) {
        return fmt::format(fmt::runtime(lv_tr("Heating nozzle to {} ({})")), shown(target_deci),
                           shown(current_deci));
    }
    if (target_deci > 0) {
        return fmt::format(fmt::runtime(lv_tr("Heating nozzle to {}")), shown(target_deci));
    }
    if (current_deci > 0) {
        return fmt::format(fmt::runtime(lv_tr("Heating nozzle ({})")), shown(current_deci));
    }
    return lv_tr("Heating nozzle");
}

/// Slot registry units for @p ports ports, four to a unit: one physical IFS
/// each. A single IFS keeps the plain "IFS" name; slot names are the 1-based
/// port numbers, which reorganize() keys on, so a lane keeps its state when
/// the count changes.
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

/// This frame's presence reading for 1-based @p port, nullopt when the frame
/// carries no Ports array or the array stops short of the port.
[[nodiscard]] std::optional<bool> frame_port_present(const ad5x::ZColorSilentResult& result,
                                                     int port) {
    if (!result.ifs_ports || port < 1 || static_cast<size_t>(port) > result.ifs_ports->size()) {
        return std::nullopt;
    }
    return (*result.ifs_ports)[static_cast<size_t>(port - 1)];
}

/// True when the printer's job state is PAUSED.
///
/// Reads the same subject handle_status() already uses to pick the
/// Adventurer5M.json poll cadence, so there is one way this backend learns the
/// print state. Null-safe: before PrinterState::init_subjects() (cold boot,
/// non-LVGL unit tests) the accessor returns nullptr and we answer "not paused",
/// which keeps the runout detector inert rather than guessing.
[[nodiscard]] bool print_is_paused() {
    // The LIFECYCLE subject, because the comparison below is against PrintState.
    // These two enums do NOT share numbering — PrintJobState::PAUSED is 2 while
    // PrintState::Paused is 3 — so reading one and casting to the other silently
    // answers "paused" for a COMPLETE job and "not paused" for a real pause.
    if (!get_printer_state().are_subjects_initialized()) {
        return false;
    }
    // PrintState::Paused, not job_holds_machine(): this asks specifically
    // whether the job is PAUSED, which is what makes a head-empty a real runout.
    // derive_print_state() excepts PAUSED from the "a live phase outranks the job
    // state" rule, so this reads the same as the job's own PAUSED state, on the
    // one axis everything else reads.
    return get_printer_state().print_state().get_print_lifecycle() == PrintState::Paused;
}

/// The print lifecycle, or Idle before PrinterState's subjects exist.
[[nodiscard]] PrintState current_print_lifecycle() {
    if (!get_printer_state().are_subjects_initialized()) {
        return PrintState::Idle;
    }
    return get_printer_state().print_state().get_print_lifecycle();
}

/// homed_axes holds x, y and z. Not homed before PrinterState's subjects exist,
/// which keeps every homing-gated offer withdrawn rather than guessing.
[[nodiscard]] bool toolhead_homed_now() {
    return get_printer_state().are_subjects_initialized() && toolhead_is_homed(get_printer_state());
}

[[nodiscard]] bool job_holds_machine_now() {
    return get_printer_state().are_subjects_initialized() &&
           job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
}

/// Klipper's idle_timeout reads "Printing": some G-code is executing.
[[nodiscard]] bool klipper_busy_now() {
    return get_printer_state().are_subjects_initialized() &&
           lv_subject_get_int(
               get_printer_state().calibration_state().get_idle_timeout_printing_subject()) == 1;
}

/// Runout recovery purge on a printer without zMod's bin macros: 50 mm of fresh
/// filament at 10 mm/s, in place. Same numbers as the shared purge fallback
/// (filament_purge_fallback_gcode()). A bare `G1 E` needs no homing, so it
/// cannot reach the loadcell `_G28` that shuts the AD5X down mid-job (see
/// build_recovery_actions()).
constexpr int kRunoutPurgeMm = 50;
constexpr int kRunoutPurgeFeedrateMmMin = 10 * 60;

/// The ffmColor / ffmType pair to persist into Adventurer5M.json for one slot.
struct FfmSlotFields {
    std::string color; ///< ffmColorN value ("" or "#RRGGBB")
    std::string type;  ///< ffmTypeN value ("?" or a material name)
};

/// zmod's own fallback colour, from `gcmd.get('HEX', '161616')` in
/// zmod_color.py's cmd_RUN_ZCOLOR.
constexpr const char* kZmodDefaultHex = "161616";

/// Map an in-memory slot (hex colour, material) onto the ffmColor/ffmType pair
/// stock ZMOD expects in Adventurer5M.json.
///
/// An unset entry keeps the firmware-native sentinels: live stock ZMOD FFMInfo
/// uses ffmColor='' and ffmType='?' for "no filament". Our in-memory "no colour"
/// placeholder is 808080 (parse_adventurer_json maps an empty ffmColor to it),
/// so both an empty hex and the placeholder mean "no colour".
///
/// A slot that HAS a material never gets an empty ffmColor, because zmod's
/// cmd_RUN_ZCOLOR (zmod_color.py) builds its "Change type" prompt button as
/// `CHANGE_ZCOLOR SLOT=n HEX={ffmColor}` with no TYPE= param. An empty ffmColor
/// makes that literal gcode `CHANGE_ZCOLOR SLOT=n HEX=`, and cmd_CHANGE_ZCOLOR
/// emits `action:prompt_end` BEFORE it validates, then raises because HEX and
/// TYPE are both empty - so the dialog closes and nothing reopens. Writing
/// zmod's own default colour instead of "" sidesteps it. Drop this branch if
/// zmod ever validates before closing the prompt.
[[nodiscard]] FfmSlotFields ffm_fields_for_slot(const std::string& hex,
                                                const std::string& material) {
    const bool no_color = hex.empty() || hex == "808080";
    const bool no_material = material.empty();
    std::string color;
    if (!no_color) {
        color = "#" + hex;
    } else if (!no_material) {
        color = std::string{"#"} + kZmodDefaultHex;
    }
    return {std::move(color), no_material ? std::string{"?"} : material};
}

} // namespace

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

namespace {
/// Z-Mod's change macro; its last_data.channel is the change in flight.
constexpr const char* kZmodChangeMacro = "gcode_macro END_CHANGE_FILAMENT";
/// last_data.channel when no change is running.
constexpr int kZmodChangeIdleChannel = 99;

/// The change macro's last_data.channel in this status frame; nullopt when the
/// frame does not carry it (a diff frame without last_data did not change it).
[[nodiscard]] std::optional<int> zmod_change_channel(const nlohmann::json& status) {
    auto* it = helix::json_util::find_object(status, kZmodChangeMacro);
    if (it == nullptr) {
        return std::nullopt;
    }
    auto* data = helix::json_util::find_object(*it, "last_data");
    if (data == nullptr) {
        return std::nullopt;
    }
    const auto channel = helix::json_util::read_integer_field(*data, "channel");
    if (!channel) {
        return std::nullopt;
    }
    return *channel;
}

/// What each synthesized phase projects to, by the phase index the tracker
/// publishes. The step model and the tracker's action both read these, so the
/// two cannot disagree.
constexpr std::array kIfsUnloadPhases{AmsAction::HEATING, AmsAction::CUTTING, AmsAction::UNLOADING};
constexpr std::array kIfsLoadPhases{AmsAction::HEATING, AmsAction::LOADING, AmsAction::PURGING};
} // namespace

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

AmsBackendAd5xIfs::BinPurgeMacros
AmsBackendAd5xIfs::bin_purge_macros(const helix::PrinterDiscovery& hw) {
    BinPurgeMacros macros;
    macros.home_if_needed = hw.has_macro("_G28");
    macros.goto_bin = hw.has_macro("_GOTO_TRASH");
    macros.stock_purge = hw.has_macro("PURGE_FILAMENT");
    return macros;
}

std::string AmsBackendAd5xIfs::bin_purge_preamble(const BinPurgeMacros& macros,
                                                  bool job_holds_machine) {
    if (!macros.bin_route()) {
        return {};
    }
    // zMod's `_G28` homes only when an axis is unhomed, and `_GOTO_TRASH` is the
    // same park its own pause uses. A job holding the machine has homed already,
    // and homing then would probe the loadcell nozzle down into the part.
    return job_holds_machine ? "_GOTO_TRASH" : "_G28\n_GOTO_TRASH";
}

std::string AmsBackendAd5xIfs::runout_purge_gcode(const BinPurgeMacros& macros,
                                                  float max_flow_mm3_s,
                                                  float filament_diameter_mm) {
    if (macros.bin_route() && macros.stock_purge) {
        return bin_purge_preamble(macros, /*job_holds_machine=*/true) + "\nPURGE_FILAMENT";
    }
    return "M83\nG1 E" + std::to_string(kRunoutPurgeMm) + " F" +
           std::to_string(helix::max_flow::hold_feed_rate_mm_min(
               kRunoutPurgeFeedrateMmMin, max_flow_mm3_s, filament_diameter_mm));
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

void AmsBackendAd5xIfs::handle_status(const json& status) {
    // First, so the frame's slot readings meet the store this answer opens.
    apply_lane_writer_status(status);

    // The parse reads the frame's plugin rows under the prefix already known.
    std::string known_prefix;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        known_prefix = var_prefix_;
    }
    const ad5x::StatusFrame frame = ad5x::parse_status_frame(status, known_prefix);
    const ad5x::SensorFrame& sensors = frame.sensors;

    std::unique_lock<std::mutex> lock(mutex_);

    bool state_changed = false;
    bool sensor_changed = false;

    if (apply_firmware_identities_locked(status)) {
        state_changed = true;
    }

    if (frame.save_variables) {
        apply_save_variables_locked(*frame.save_variables);
        settle_bypass_pending_locked();
        // A frame out of direct feed with no write of ours pending: the user
        // left it in Z-Mod's own menu, so a record from before is stale.
        if (!bypass_pending_ && zmod_direct_feed_applies_locked() &&
            !zmod_direct_feed::feeds_direct(frame.save_variables->zmod_feed)) {
            lifetime_.defer("AmsBackendAd5xIfs::drop_stale_direct_feed_record", [this]() {
                {
                    std::lock_guard<std::mutex> relock(mutex_);
                    if (bypass_pending_ || !zmod_feed_ ||
                        zmod_direct_feed::feeds_direct(*zmod_feed_)) {
                        return;
                    }
                }
                if (direct_feed_store_->load()) {
                    spdlog::info("{} Direct feed was left outside HelixScreen; dropping the "
                                 "saved settings",
                                 backend_log_tag());
                    direct_feed_store_->clear();
                }
            });
        }
        state_changed = true;
    }

    // The _IFS_VARS macro's own get_status() dict. The plugin's live settings
    // (notably `variable_backup`, the auto-switch-to-a-backup-spool toggle) are
    // the only Moonraker-visible answer to "will this printer recover from a
    // runout by itself?" (#1250, #1247).
    if (frame.ifs_vars_macro && apply_ifs_vars_macro_locked(*frame.ifs_vars_macro)) {
        state_changed = true;
    }

    // The standalone [ifs] module's tool_map is the remap capability gate AND
    // the table itself.
    if (frame.ifs_tool_map && apply_ifs_tool_map_locked(*frame.ifs_tool_map)) {
        state_changed = true;
    }

    for (int port = 1; port <= kDefaultPorts; ++port) {
        if (const auto detected = sensors.port_detected[static_cast<size_t>(port - 1)]) {
            parse_port_sensor(port, *detected);
            state_changed = true;
            sensor_changed = true;
        }
    }

    // Native ZMOD: when a port sensor changes, the user may have swapped filament.
    // Schedule a re-read of Adventurer5M.json to pick up any color/type changes.
    if (sensor_changed && !has_ifs_vars_) {
        lock.unlock();
        schedule_json_reread();
        lock.lock();
    }

    // Native ZMOD IFS: single motion sensor replaces per-port presence sensors.
    // Maps to head_filament_ since it detects filament at the toolhead. The live
    // AD5X publishes this under the zmod_ifs_motion_sensor namespace rather than
    // the stock filament_motion_sensor section; parse_sensor_frame accepts either.
    if (sensors.motion_detected) {
        bool detected = *sensors.motion_detected;
        bool was = head_filament_;
        parse_head_sensor(detected);
        // During a purge, ifs_motion_sensor activity means filament is still
        // moving — the purge is progressing, not stalled. Reset the timeout
        // clock so a long-but-healthy purge isn't falsely failed; the PURGING
        // budget then measures time since the last motion (#1065).
        if (system_info_.action == AmsAction::PURGING && detected) {
            action_start_time_ = std::chrono::steady_clock::now();
        }
        // Motion-sensor activity means filament is still moving — a genuine
        // progress signal for the indeterminate detector, for any phase of a
        // tracked op (#1065), so a busy-but-moving op never reads as a
        // frozen "Working…".
        if (phase_tracker_.active && detected) {
            note_phase_progress_locked();
        }
        // Phase tracker (active op WE started) advances the phase on a head
        // transition. detect_load_unload_completion keeps the
        // snap-to-IDLE when the tracker is inactive.
        if (phase_tracker_.active && was != detected) {
            on_head_transition_locked(detected);
        }
        detect_load_unload_completion(detected);
        state_changed = true;
    }

    // Parse head sensor. The live AD5X publishes this under the
    // zmod_ifs_switch_sensor namespace rather than the stock
    // filament_switch_sensor section, so accept either key (switch semantics).
    // The standalone module registers its toolhead sensor under the stock
    // section with its own name ("toolhead"); parse_sensor_frame accepts all three.
    if (sensors.head_detected) {
        bool detected = *sensors.head_detected;
        bool was = head_filament_;
        parse_head_sensor(detected);
        // Latch the SWITCH sensor's own authority, separate from the conflated
        // head_filament_ (which the motion sensor also writes, false-negating
        // while loaded-idle). Only the switch's reading can authoritatively say
        // the head is empty for the #1065 head-gate and for the runout
        // detector (#1250). Maintain the runout edge state BEFORE overwriting
        // the latch - note_head_switch_reading_locked needs the previous value.
        note_head_switch_reading_locked(detected);
        head_switch_seen_ = true;
        head_switch_present_ = detected;
        if (phase_tracker_.active && was != detected) {
            on_head_transition_locked(detected);
        }
        detect_load_unload_completion(detected);
        state_changed = true;
    }

    // Parse extruder temp/target — primary HEATING-completion signal for the
    // load/unload phase tracker. High-frequency, so only mark state_changed
    // when the synthesized action actually moves (mirrors CFS).
    if (sensors.has_extruder) {
        if (sensors.extruder_target) {
            last_extruder_target_deci_ = helix::units::to_decidegrees(*sensors.extruder_target);
        }
        if (sensors.extruder_temperature) {
            last_extruder_temp_deci_ = helix::units::to_decidegrees(*sensors.extruder_temperature);
        }
        if (phase_tracker_.active) {
            AmsAction before = system_info_.action;
            std::string detail_before = system_info_.operation_detail;
            on_extruder_temp_locked(last_extruder_temp_deci_, last_extruder_target_deci_);
            if (system_info_.action != before || system_info_.operation_detail != detail_before) {
                state_changed = true;
            }
        }
    }

    if (state_changed) {
        system_info_.current_tool = active_tool_;
        system_info_.filament_loaded = head_filament_;

        recompute_current_slot_locked();

        for (int i = 0; i < port_count(); ++i) {
            update_slot_from_state(i);
        }
    }

    // Check for stuck operations on every status update. Capture the
    // indeterminate flag across the call: a frozen-feed frame that changed
    // nothing else can still flip "Working…" on/off, and the UI only sees it via
    // an EVENT_STATE_CHANGED -> sync_from_backend refresh, so treat a toggle as a
    // state change worth publishing (#1065).
    const bool indet_before = system_info_.operation_indeterminate;
    const AmsAction action_before_timeout = system_info_.action;
    // A frame that ends the Z-Mod change also reads idle; apply_zmod_change_macro
    // below finishes that change, so the timeout check must not call it abandoned.
    check_action_timeout(zmod_change_channel(status) == kZmodChangeIdleChannel);
    const bool indet_toggled = system_info_.operation_indeterminate != indet_before;
    const bool timeout_changed_action = system_info_.action != action_before_timeout;

    // Unattended-runout detector (#1250). Deliberately AFTER check_action_timeout:
    // a timed-out operation owns the ERROR state, and the runout predicate
    // requires action == IDLE so the two can never fight over it. Its own return
    // value drives the emit below - the dwell means the raise usually lands on a
    // status frame that changed nothing else, and without this the action would
    // flip to ERROR with no EVENT_STATE_CHANGED to carry it to the UI.
    const bool runout_changed = evaluate_runout_locked();

    // Consume the #1247 repair request under the same lock hold that staged
    // it; dispatch below with the lock released (execute_gcode blocks).
    const bool repair_staged = ifs_vars_repair_staged_;
    ifs_vars_repair_staged_ = false;

    lock.unlock();

    if (repair_staged) {
        dispatch_ifs_vars_repair();
    }

    // Native ZMOD's pushed IFS state, on firmware that has it. Same keys the
    // IFS_STATUS / GET_ZCOLOR responses carry, so it lands through the same
    // apply path with no second parser. Additive on purpose: the macro and
    // Adventurer5M.json paths still run, because FFMInfo.channel adoption
    // (the seated-lane authority, #1065) is head-gated inside
    // parse_adventurer_json and has no equivalent here. Retiring those
    // polls (#1344) needs a rig running the released firmware to prove
    // equivalence first.
    apply_zmod_status_objects(status);

    // The standalone IFS module's pushed state (`ifs` / `ifs_materials`), on
    // firmware that has it. Same readers, same apply path as the zmod objects
    // above; additionally the module's own `ifs_loaded` save_variable and the
    // board's `activity` are applied, which is what lets both ZMOD polls stand
    // down (see apply_ifs_module_objects).
    apply_ifs_module_objects(status);
    apply_zmod_change_macro(status);

    // No AD5X-specific plugin subjects to publish: the auto-switchover state is
    // carried by the backend-neutral `ams_endless_state` / `ams_endless_text`
    // subjects, which AmsState derives from get_endless_spool_capabilities() when
    // it handles the EVENT_STATE_CHANGED below.
    if (state_changed || indet_toggled || runout_changed || timeout_changed_action) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // Freshness backstop: zmod can mutate Adventurer5M.json via the on-printer
    // "Select print materials" dialog without echoing a CHANGE_ZCOLOR token
    // through notify_gcode_response (zmod's dialog handler is closed-source).
    //
    // We poll the JSON content over HTTP (invisible to the gcode console) and
    // only fire GET_ZCOLOR when the content actually changed. An unconditional
    // 15s GET_ZCOLOR backstop produces 1-2 GET_ZCOLOR/s
    // on connected printers and makes the
    // Mainsail/Fluidd console unusable. Piggybacking on notify_status_update
    // gives us sub-second cadence; rate-limit via steady_clock so the actual
    // download fires no more often than the interval below.
    //
    // The interval slows to 30s while actively printing. FFMInfo carries only
    // per-slot colour and material labels — cosmetic metadata — and measured
    // against a real AD5X session the tight cadence earned nothing: 3902
    // downloads produced 3 content changes, two of which were the first poll
    // after boot establishing its baseline. Meanwhile each fetch is a loopback
    // HTTP GET on a 2-core board that is simultaneously feeding the MCU step
    // queue, and 'Timer too close' shutdowns are exactly what host starvation
    // there looks like. PAUSED deliberately keeps the 5s cadence: a pause is
    // when a user actually swaps a spool and relabels it.
    // RAW_PRINT_STATE_OK: picks the poll cadence from what the MCU is actually
    // doing. During a host-side block the board is not yet feeding the step
    // queue, so the fast cadence is still the right choice there.
    bool printing_now = false;
    if (get_printer_state().are_subjects_initialized()) {
        printing_now = get_printer_state().print_state().get_print_job_state() ==
                       helix::PrintJobState::PRINTING;
    }

    // While the HelixPrint plugin pushes the file, the poll drops to a slow
    // backstop.
    refresh_vendor_push();
    auto now = std::chrono::steady_clock::now();
    if (should_poll_json(printing_now, json_poll_was_printing_, now - last_json_poll_kick_,
                         vendor_push_.pushing())) {
        last_json_poll_kick_ = now;
        poll_adventurer_json();
    }
    json_poll_was_printing_ = printing_now;
}

void AmsBackendAd5xIfs::refresh_vendor_push() {
    const helix::PluginFeatureProbe probe =
        helix::current_plugin_feature(kVendorPushFeature, kVendorPushMinVersion);
    const uint64_t connection = client_ ? client_->connection_generation() : 0;
    if (vendor_push_.update(probe.state, probe.seq, connection)) {
        last_json_poll_kick_ = std::chrono::steady_clock::now();
        spdlog::debug("{} Adventurer5M.json pushed by the HelixPrint plugin; reading it once",
                      backend_log_tag());
        poll_adventurer_json();
    }
}

void AmsBackendAd5xIfs::on_vendor_state(const json& payload) {
    // The poll's own stand-down holds for a push too.
    if (!vendor_push_.pushing() || ifs_module_live_.load()) {
        return;
    }
    const auto content = helix::json_util::read_field<std::string>(payload, "content");
    if (!content) {
        return;
    }
    apply_json_content(*content, "json_push");
}

bool AmsBackendAd5xIfs::should_poll_json(bool printing_now, bool was_printing,
                                         std::chrono::steady_clock::duration since_last,
                                         bool pushing) {
    if (pushing) {
        return since_last >= helix::kVendorPushBackstop;
    }
    // printing->anything else: poll immediately rather than waiting out the slow
    // interval, so the firmware's post-print FFMInfo revert is seen as promptly
    // as it is without the backoff.
    if (was_printing && !printing_now) {
        return true;
    }
    return since_last >= (printing_now ? kJsonPollPrinting : kJsonPollIdle);
}

void AmsBackendAd5xIfs::apply_save_variables_locked(const ad5x::SaveVariables& parsed) {
    // Auto-detect variable prefix: lessWaste/zmod uses "less_waste_*", bambufy uses "bambufy_*".
    // Check once per status update — the prefix can't change at runtime, but we may not
    // see both sets of variables in the initial query.
    if (parsed.prefix) {
        if (var_prefix_ != *parsed.prefix) {
            var_prefix_ = *parsed.prefix;
            spdlog::debug("{} Detected {} variable prefix", backend_log_tag(),
                          var_prefix_ == "bambufy" ? "bambufy" : "lessWaste");
        }
        if (!ifs_macro_confirmed_missing_) {
            has_ifs_vars_ = true;
        }
    }

    // User-defined material types from bambufy_custom_types. Surfaced via
    // get_supported_materials() so the edit modal's dropdown isn't restricted
    // to the firmware whitelist (PLA, PLA-CF, SILK, TPU, ABS, PETG, PETG-CF) —
    // PLA+, rPLA, PETG-Pro etc. round-trip cleanly through zmod's COLOR macro
    // and don't get silently normalized to PLA on save (#904).
    // Always read regardless of has_ifs_vars_: user-defined types are
    // orthogonal to plugin activation.
    if (parsed.custom_types) {
        size_t count = parsed.custom_types->size();
        {
            std::lock_guard<std::mutex> lock(custom_types_mutex_);
            custom_material_types_ = *parsed.custom_types;
        }
        if (count > 0) {
            spdlog::debug("{} Loaded {} bambufy_custom_types entries", backend_log_tag(), count);
        }
    }

    // The standalone module's lane records. Stored whatever the module latch
    // says, because this frame can arrive before the one that latches it, and
    // ahead of the plugin branch's early return; unload_lane_decision_locked()
    // and apply_zcolor_result() read them only while the module is live.
    module_at_hub_ = parsed.module_at_hub;
    module_loaded_ = parsed.module_loaded;
    zmod_feed_ = parsed.zmod_feed;

    // NOTE on colors/types: <prefix>_colors and <prefix>_types live in the
    // lessWaste/bambufy plugin's PRIVATE save_variables namespace. zmod does
    // NOT read them — its authoritative color/type store is its own in-memory
    // state, persisted to Adventurer5M.json, mutated only by CHANGE_ZCOLOR.
    // Trusting <prefix>_colors here would poison colors_[]/materials_[] with
    // values that diverge silently from zmod's truth (Adventurer5M.json and
    // less_waste_colors can be out of sync).
    // Color/type reads come from GET_ZCOLOR SILENT=1 (live) and
    // Adventurer5M.json (boot snapshot) only.
    //
    // The fields below — tools, current_tool, external — DO live only in the
    // plugin's save_variables namespace (no other Moonraker-visible source),
    // so we keep reading them — but ONLY when the plugin is actually active
    // (has_ifs_vars_ requires both the prefix detection above AND the live
    // gcode_macro _ifs_vars existence check from on_started). save_variables
    // rows persist in printer_data/database/ even after a plugin uninstall;
    // without the gate, a user who removes lessWaste/bambufy but leaves the rows
    // behind silently keeps using the stale tool map and last active-tool guess
    // forever. The gate makes "macro present" load-bearing for trusting the
    // plugin's data, matching the contract has_ifs_vars_ already advertises.
    if (has_ifs_vars_) {
        // Tool mapping: 16-element array, index=tool, value=port 1-4 or
        // kUnmappedPort (the parse turns the plugin's 5 into it).
        //
        // Both-prefixes-conflict guard (#904): TMTYD's printer had bambufy_tools=
        // [4,2,4,3,...] AND less_waste_tools=[2,1,3,4] left over from past plugin
        // activations, with NEITHER plugin currently driving state (only nopoop
        // active). Our prefix-detect picks bambufy first and applies [4,2,4,3,...]
        // — putting T0 on port 4 and breaking every per-port T-badge in the UI.
        //
        // Rule: if both prefixes have _tools arrays AND they disagree, neither is
        // authoritative. Fall back to the default 1:1 mapping (T0→port1, T1→port2,
        // …) and skip current_tool / external reads too — those came from the same
        // poisoned source.
        //
        // Single-prefix-stale-data is NOT handled here — if only bambufy_* exists
        // (or only less_waste_*) and the plugin has been uninstalled, the
        // ifs_macro_confirmed_missing_ latch from on_started's gcode_macro
        // existence check catches it: has_ifs_vars_ stays false and we never
        // reach this branch. The guard below only matters for the
        // both-installed-then-deactivated scenario.
        if (parsed.tools_conflict) {
            spdlog::warn("{} Both bambufy_tools and less_waste_tools present and disagree "
                         "— stale data from a deactivated plugin; falling back to default "
                         "1:1 tool mapping",
                         backend_log_tag());
            install_identity_tool_map_locked();
            return;
        }

        for (size_t i = 0; i < parsed.tools.size(); ++i) {
            if (parsed.tools[i]) {
                tool_map_[i] = *parsed.tools[i];
            }
        }

        // #1247 shape guard: lessWaste's `_colors`/`_types` arrays are
        // kToolMapSize-entry tool-indexed state. A 4-entry port-indexed list
        // pushed in their place truncates them: `_IFS_VARS` replaces the arrays
        // wholesale, after which `_RUNOUT_HEAD`'s scan of tools 4..15 can never
        // find a backup lane. SAVE_VARIABLE persists the damage across reboots,
        // and lessWaste's own start dialog only re-heals it until the next such
        // push. Detect the truncated shape and stage a repair; handle_status()
        // dispatches it with mutex_ released. bambufy arrays legitimately hold 4
        // entries, so the parse reports a short list for lessWaste only.
        if (parsed.short_tool_list && !ifs_vars_repair_staged_) {
            spdlog::warn("{} {} carries {} entries; lessWaste expects {} "
                         "tool-indexed — staging _IFS_VARS repair (#1247)",
                         backend_log_tag(), parsed.short_tool_list->first,
                         parsed.short_tool_list->second, kToolMapSize);
            ifs_vars_repair_staged_ = true;
        }

        if (parsed.current_tool) {
            active_tool_ = *parsed.current_tool;
        }
        if (parsed.external) {
            external_mode_ = *parsed.external;
        }

        // Rebuild SlotRegistry tool mapping from IFS tool_map_. Only meaningful
        // when tool_map_ was populated above; without an active plugin the map
        // is whatever default values the registry was constructed with, and
        // running this loop would lock those defaults in over real data that
        // might arrive later via apply_zcolor_result's extruder_slot path.
        rebuild_slot_tool_mapping_locked();
    } else if (ifs_module_live_.load() && parsed.module_loaded) {
        // Standalone IFS module: `ifs_loaded` is the module's own
        // success-confirmed record of the lane in the nozzle (SAVE_VARIABLE at
        // the end of IFS_LOAD / IFS_UNLOAD, cleared on eject), and it survives
        // restarts - the client just reads it. The board's `active_channel`
        // (applied in apply_ifs_module_objects as the Chan equivalent) tracks
        // the last channel the switching mechanism ENGAGED, which includes a
        // cold eject; ifs_loaded only moves on a completed load/unload, so it
        // is the stronger seated authority and overwrites seated_chan_ whenever
        // the module is live. Gated on the latch because save_variables rows
        // persist after a firmware change, same lesson as the plugin rows
        // above.
        const int loaded = *module_loaded_;
        if (loaded != seated_chan_) {
            spdlog::debug("{} module ifs_loaded={} (was Chan {}) — adopting as seated channel",
                          backend_log_tag(), loaded, seated_chan_);
            seated_chan_ = loaded;
        }
        // Keep current_tool in step too — handle_status snapshots
        // active_tool_ into system_info_ on this same frame, and the identity
        // tool map the latch installed makes tool == channel - 1.
        active_tool_ = valid_port(loaded) ? loaded - 1 : -1;
        module_last_chan_ = loaded;
        sync_remembered_lane_to_module_locked();
    }

    for (int i = 0; i < port_count(); ++i) {
        update_slot_from_state(i);
    }
}

void AmsBackendAd5xIfs::rebuild_slot_tool_mapping_locked() {
    // Re-derive each lane's SlotInfo::mapped_tool from tool_map_. tool_map_ is
    // the register every adapter fills at its own edge (the ZMOD plugin path
    // from save_variables, the Forge-X module from printer.ifs frames); this
    // is the one place the reverse direction is projected onto the slot model
    // the UI reads. Caller holds mutex_.
    for (int i = 0; i < port_count(); ++i) {
        slots_.set_tool_mapping(i, find_first_tool_for_port(i + 1)); // port is 1-based
    }
}

void AmsBackendAd5xIfs::install_identity_tool_map_locked() {
    // Clear first: `_tools` is a 16-entry tool-indexed array, and a tool left
    // aimed at a lane past T3 still shows up in get_system_info()'s attachment
    // map, which carries no contract gate.
    tool_map_.fill(kUnmappedPort);
    for (int t = 0; t < port_count(); ++t) {
        tool_map_[static_cast<size_t>(t)] = t + 1;
    }
    rebuild_slot_tool_mapping_locked();
    for (int i = 0; i < port_count(); ++i) {
        update_slot_from_state(i);
    }
}

void AmsBackendAd5xIfs::apply_ifs_vars_macro_absent_locked() {
    if (!ifs_macro_confirmed_missing_ || has_ifs_vars_) {
        spdlog::warn("{} _IFS_VARS macro no longer present (post FIRMWARE_RESTART) — "
                     "disabling _IFS_VARS writes",
                     backend_log_tag());
    }
    ifs_macro_confirmed_missing_ = true;
    demote_ifs_vars_locked();
    // The plugin went away with the macro; a remembered variable_backup would be
    // a claim about software that is no longer installed.
    ifs_backup_variable_.reset();
    system_info_.endless_spool_enabled = false;
}

void AmsBackendAd5xIfs::demote_ifs_vars_locked() {
    has_ifs_vars_ = false;

    // The wire table keeps itself current by subscription, and a routing the
    // user set with IFS_MAP_TOOL is live firmware state — neither is the
    // withdrawn plugin's to hand back. Only a module-live rig with no wire
    // contract is left holding a table nothing owns, and there the module's own
    // macros are the firmware truth the latch would have installed.
    if (ifs_module_live_.load() && !ifs_tool_map_live_) {
        install_identity_tool_map_locked();
    }
}

bool AmsBackendAd5xIfs::apply_ifs_tool_map_locked(const ad5x::ToolMap& parsed) {
    if (!ifs_tool_map_live_) {
        ifs_tool_map_live_ = true;
        if (has_ifs_vars_) {
            // Both contracts detected. The wire table wins (live firmware
            // state; save_variables rows survive a firmware swap), but the
            // plugin signal is recorded rather than silently dropped.
            spdlog::info("{} printer.ifs tool_map is live and takes precedence over the "
                         "_IFS_VARS tool mapping (both signals present) — IFS_MAP_TOOL "
                         "remapping available",
                         backend_log_tag());
        } else {
            spdlog::info("{} printer.ifs tool_map is live — IFS_MAP_TOOL remapping available",
                         backend_log_tag());
        }
    }

    bool changed = false;
    for (size_t t = 0; t < kToolMapSize; ++t) {
        if (tool_map_[t] != parsed[t]) {
            tool_map_[t] = parsed[t];
            changed = true;
        }
    }
    if (!changed) {
        return false;
    }

    // Rebuild the per-lane reverse mapping so SlotInfo::mapped_tool badges
    // follow the wire table (mirrors the apply_save_variables_locked tail).
    rebuild_slot_tool_mapping_locked();
    for (int i = 0; i < port_count(); ++i) {
        update_slot_from_state(i);
    }
    return true;
}

std::optional<bool> AmsBackendAd5xIfs::slot_insert_presence(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!valid_slot(slot_index) || !ifs_answering() ||
        !(ifs_status_ports_seen_.load() || has_per_port_sensors_))
        return std::nullopt;
    const auto idx = static_cast<size_t>(slot_index);
    // A held port has not read empty, whatever the lane shows.
    return port_presence_[idx] || eject_hold_[idx] != EjectHold::None;
}

InsertIdentity AmsBackendAd5xIfs::slot_insert_identity(int slot_index) const {
    (void)slot_index;
    return InsertIdentity::NotRead;
}

void AmsBackendAd5xIfs::parse_port_sensor(int port_1based, bool detected) {
    int slot = port_1based - 1;
    if (valid_slot(slot) && !eject_holds_reading_locked(static_cast<size_t>(slot), detected)) {
        bool was_first = !has_per_port_sensors_;
        const bool was_present = port_presence_[static_cast<size_t>(slot)];
        bool changed = was_present != detected;
        has_per_port_sensors_ = true;
        port_presence_[static_cast<size_t>(slot)] = detected;
        if (was_first || changed) {
            spdlog::debug("{} Port {} sensor: {} (per_port_sensors=true{})", backend_log_tag(),
                          port_1based, detected ? "present" : "empty",
                          was_first ? ", first detection" : "");
        }
        note_presence_transition_locked(slot, was_present, detected);
    }
}

void AmsBackendAd5xIfs::note_presence_transition_locked(int slot_index, bool was_present,
                                                        bool now_present, bool sensor_edge) {
    const auto idx = static_cast<size_t>(slot_index);
    if (std::exchange(eject_hold_[idx], EjectHold::None) != EjectHold::None && now_present) {
        presence_observed_[idx] = true;
        if (sensor_edge) {
            helix::ui::queue_update("Ad5xIfsBackend::eject_still_present", [slot_index] {
                publish_notice({NoticeSeverity::WARNING,
                                fmt::format(lv_tr("Filament is still in {}. Pull it out by hand."),
                                            helix::ui::active_lane_label(slot_index)),
                                10000});
            });
        }
        return;
    }
    // The first sighting of a port is the session's baseline, never an edge:
    // a spool seated at boot is not an insert.
    if (!presence_observed_[idx]) {
        presence_observed_[idx] = true;
        return;
    }
    if (was_present == now_present) {
        return;
    }
    if (!was_present && now_present && sensor_edge) {
        // The IFS reads nothing off a spool: its colour and material are its own memory
        // of the last write, so an insert carries no evidence under the slot spec's
        // insert rule and the user is asked instead (docs/specs/filament_slots.md §6).
        helix::ui::queue_update("AmsBackendAd5xIfs::note_presence_transition_locked", [slot_index] {
            helix::publish_ui_request(
                {helix::UiRequestKind::OfferClearAfterUnverifiedInsert, slot_index});
        });
    }
}

void AmsBackendAd5xIfs::parse_head_sensor(bool detected) {
    if (head_filament_ != detected) {
        spdlog::debug("{} Head sensor: {}", backend_log_tag(),
                      detected ? "filament detected" : "no filament");
    }
    head_filament_ = detected;
}

bool AmsBackendAd5xIfs::head_empty_for_unload_routing_locked() const {
    // Positive switch evidence is required to claim "empty". See the header for
    // the full rationale, the error asymmetry, and the `filamentValue` ADC that
    // is the firmware's actual predicate.
    if (head_switch_seen_) {
        return !head_switch_present_;
    }
    return !head_filament_;
}

bool AmsBackendAd5xIfs::load_unloads_toolhead_now() const {
    // The routing predicate's bias toward "loaded" is the safe side here too:
    // a head it cannot prove empty keeps a paused load refused.
    std::lock_guard<std::mutex> lock(mutex_);
    return !head_empty_for_unload_routing_locked();
}

void AmsBackendAd5xIfs::update_slot_from_state(int slot_index) {
    if (!valid_slot(slot_index))
        return;

    auto* entry = slots_.get_mut(slot_index);
    if (!entry)
        return;

    auto idx = static_cast<size_t>(slot_index);

    // Color: read the string through the shared lane grammar. observed_color
    // is what this call read out of colors_[idx], and it is the ONLY
    // firmware-truth colour in scope below - entry->info.color_rgb stops being
    // one the moment apply_resolved_lane() has run over this persistent
    // SlotInfo once.
    //
    // colors_[idx] is not guaranteed to be six hex digits: parse_adventurer_json
    // stores ffmColorN as the printer sent it, minus a leading '#', and the
    // stock UI writes the '#RGB' short form. Only an Observed reading is a
    // colour; anything else leaves color_rgb alone so the last good colour
    // stays on screen. Cleared lands there too, because an empty colors_[idx]
    // is a slot no source has spoken for yet rather than the board stating the
    // lane has no colour - apply_save_variables_locked and handle_status run
    // before parse_adventurer_json fills it.
    std::optional<uint32_t> observed_color;
    if (const auto reading = ams::read_lane_color(colors_[idx]);
        reading.kind == ams::ColorReadingKind::Observed) {
        observed_color = reading.rgb;
        entry->info.color_rgb = reading.rgb;
    }

    // Material follows the color rule above: an empty materials_[idx] is a
    // slot no source has spoken for yet (apply_save_variables_locked and
    // handle_status run before parse_adventurer_json fills it), not
    // the board stating the lane has no material. The vendor-cache filing
    // below already treats it that way, and painting "" here would wipe an
    // identity the lane model cannot restore — a sync carries no declaration
    // of its own.
    if (!materials_[idx].empty()) {
        entry->info.material = materials_[idx];
    }

    bool is_active_slot = (system_info_.current_slot == slot_index);
    bool has_filament = port_presence_[idx];
    // The head switch is on the printer's own board and stays live; the port
    // reading comes over the IFS link and does not.
    const bool ports_live = ifs_answering();

    SlotStatus prev_status = entry->info.status;
    // The seated lane is LOADED whenever the head sensor sees filament,
    // WITHOUT requiring the lane's own port sensor. Two reasons:
    //
    //  - A runout drops port_presence_ while the filament that lane already fed
    //    is still in the toolhead (#995) — the state can_unload_from_toolhead()
    //    keeps the unload gate open for. Requiring the port sensor demotes the
    //    lane to EMPTY at exactly the moment the user needs to recover it.
    //  - Native ZMOD publishes no per-port sensors at all, so port_presence_ is
    //    false for every lane; this is what keeps the seated one off EMPTY
    //
    // head_filament_ is also what system_info_.filament_loaded is assigned from,
    // so the per-slot status and the aggregate pair agree by construction —
    // the precondition for has_per_slot_loaded_authority().
    if (is_active_slot && head_filament_) {
        entry->info.status = SlotStatus::LOADED;
    } else if (!ports_live) {
        entry->info.status =
            is_active_slot && head_reads_loaded_locked() ? SlotStatus::LOADED : SlotStatus::UNKNOWN;
    } else if (has_filament) {
        entry->info.status = SlotStatus::AVAILABLE;
    } else {
        entry->info.status = SlotStatus::EMPTY;
    }

    if (entry->info.status != prev_status) {
        spdlog::debug("{} Slot {} status: {} → {} (port_presence={}, active={}, head={}, "
                      "per_port_sensors={}, color={}, material={})",
                      backend_log_tag(), slot_index, static_cast<int>(prev_status),
                      static_cast<int>(entry->info.status), port_presence_[idx], is_active_slot,
                      head_filament_, has_per_port_sensors_, colors_[idx], materials_[idx]);
    }

    entry->info.mapped_tool = find_first_tool_for_port(slot_index + 1);

    // External-edit detection MUST run BEFORE apply_resolved_lane: it compares
    // a firmware reading against the last firmware baseline, and
    // apply_resolved_lane overwrites entry->info with the lane's resolved
    // answer, in which a declared field outranks this frame's vendor reading.
    //
    // observed_color is nullopt whenever this call read no colour at all: an
    // empty colors_[idx] (apply_save_variables_locked / handle_status run
    // before parse_adventurer_json fills it), or a string that would not parse.
    // That is the helper's explicit "no reading" signal, and it establishes no
    // baseline, so a genuine later reading is not misread as an external edit.
    // Any uint32_t inside the optional IS a reading, 0 for pure black included.
    //
    // Pass slot_has_filament so the helper skips creating a phantom override
    // when a slot read came back as the empty-placeholder #808080 — the eject
    // path in parse_adventurer_json clears the override explicitly.
    check_external_color_change(slot_index, observed_color, port_presence_[idx]);
    // Material counterpart: a type-only firmware edit (same color) doesn't trip
    // the color detector, so the record's material would go stale beside the
    // firmware's (#981/#1065).
    check_external_type_change(slot_index, materials_[idx], observed_color, port_presence_[idx]);

    // Translate this frame's signal into the lane source model. Every value
    // read here is one this call produced, never entry->info:
    // apply_resolved_lane rewrites that struct in place, so reading it back
    // files a declared value as something the board reported. What makes this correct
    // is the values, not the position - the same block one line lower, reading
    // entry->info, would launder every user edit into a vendor reading.
    {
        helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
        // port_presence_ reads false on every lane until a sensor has actually
        // spoken, which is a sensor nobody has queried rather than an empty
        // lane. The record is filed either way: "nothing observed" and "no
        // translation ran" are different facts.
        if (ports_live && (ifs_status_ports_seen_.load() || has_per_port_sensors_)) {
            // The seated lane holding the head's filament is present whatever its port
            // reads: the tail of a spool has cleared the port sensor and still prints.
            sensed.present = port_presence_[idx] || entry->info.status == SlotStatus::LOADED;
        }
        helix::ams::ingest(lane_id(slot_index), sensed);

        // Adventurer5M.json keeps colour and type across an eject, so it is a
        // cache of a past declaration and never evidence of presence.
        helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
        cache.color_rgb = observed_color;
        if (!materials_[idx].empty()) {
            cache.material = materials_[idx];
        }
        // A firmware that writes lane_data states the spool link, and the
        // vendor and name it was sent; a vendor or name it could not take stays
        // in our own record, so only a stated one is a reading. One that is our
        // record's text with the characters the command cannot carry dropped
        // is that text: the record shows it whole.
        if (const auto stated = firmware_identities_.find(slot_index);
            firmware_writes_lane_records_ == true && stated != firmware_identities_.end()) {
            const auto own_it = overrides_.find(slot_index);
            const helix::ams::FilamentSlotOverride* own =
                own_it != overrides_.end() ? &own_it->second : nullptr;
            const auto is_ours_sent = [own](const std::string& stated_text,
                                            std::string helix::ams::FilamentSlotOverride::*field) {
                return own != nullptr && own->*field != stated_text &&
                       helix::lane_writer::sendable_text(own->*field) == stated_text;
            };
            cache.spoolman_id = stated->second.spool_id;
            if (!stated->second.vendor.empty() &&
                !is_ours_sent(stated->second.vendor, &helix::ams::FilamentSlotOverride::brand)) {
                cache.brand = stated->second.vendor;
            }
            if (!stated->second.name.empty() &&
                !is_ours_sent(stated->second.name, &helix::ams::FilamentSlotOverride::spool_name)) {
                cache.spool_name = stated->second.name;
            }
            // The firmware keeps the user's bed temperature; the lane model has
            // no field for it, so it is the slot's own.
            if (stated->second.bed_temp) {
                entry->info.bed_temp = *stated->second.bed_temp;
            }
        }
        helix::ams::ingest(lane_id(slot_index), cache);
    }

    // Lay the lane's resolved values over the struct built above. Only a field
    // some source observed is written; one nobody observed keeps the firmware
    // value read here. Of the sources, a DECLARED field outranks the vendor
    // cache this frame just filed, and a merely remembered one does not.
    // Callers hold mutex_, which also covers overrides_ writes from
    // on_started() and apply_user_edit(); apply_resolved_lane() requires that
    // lock, as its declaration in ams_backend.h states.
    //
    // The clear runs first because the struct persists across frames: without
    // it, a field an earlier frame's paint wrote outlives the record that
    // stated it, and the paint below faithfully keeps it there.
    prepare_lane_repaint_locked(slot_index, entry->info);
    apply_resolved_lane(entry->info, slot_index);
}

bool AmsBackendAd5xIfs::check_external_color_change(int slot_index,
                                                    std::optional<uint32_t> observed_color,
                                                    bool slot_has_filament) {
    // observed_color is the reading update_slot_from_state() took from
    // colors_[idx]: firmware truth from a printer frame, always. A user edit
    // never reaches this helper as a value: it goes to the firmware, and when
    // the echo parse lands the edited colour here, the delta copies it into
    // the record like any other firmware change.
    //
    // `nullopt` is the explicit "no reading available" signal (empty
    // colors_[idx], unread slot, transient JSON parse race). Treat as
    // non-signal: don't update the baseline, don't sync. Otherwise every
    // empty-slot poll would overwrite a real prior color and mask a genuine
    // subsequent edit on the next non-empty poll.
    //
    // CRITICAL: a value of 0 (pure black, #000000) is a LEGITIMATE color, not
    // a no-reading sentinel — an `observed_color == 0` skip silently drops
    // genuine black filament from external-edit detection.
    if (!observed_color.has_value())
        return false;
    const uint32_t color = *observed_color;

    auto it = last_firmware_color_.find(slot_index);
    if (it == last_firmware_color_.end()) {
        // First observation for this slot — establish baseline. Even if the
        // override's color_rgb differs from firmware, the initial startup
        // observation is NEVER an external-edit signal. apply_resolved_lane
        // still runs after us and a declared colour outranks this reading.
        last_firmware_color_[slot_index] = color;
        spdlog::debug("{} Slot {} baseline color: #{:06X}", backend_log_tag(), slot_index, color);
        return false;
    }
    if (it->second == color)
        return false; // unchanged — no edit signal

    const uint32_t old_color = it->second;

    if (!slot_has_filament) {
        // Two sub-cases, both "not a real present-lane color":
        //   - Empty slot: reads back the #808080 placeholder — the absence of a
        //     reading, not an edit. Eject is handled by the parse path dropping
        //     presence; the lane->Spoolman override is RETAINED across empty
        //     (#1071), not cleared.
        //   - Presence-lag insert: on modern ZMOD the firmware color can surface
        //     one parse frame BEFORE IFS_STATUS Ports flips the slot present.
        // Do NOT advance the baseline here. Advancing consumes the delta while
        // the slot is still "absent", so when presence catches up the baseline
        // already equals the new color and the sync is swallowed entirely:
        // the freshly inserted spool keeps the previous color (#1065). Hold the
        // last real color so the delta survives until a present-lane frame.
        spdlog::debug("{} Slot {} color reading #{:06X} while slot not present — "
                      "baseline held at #{:06X}, sync deferred to presence (#1065)",
                      backend_log_tag(), slot_index, color, old_color);
        return false;
    }
    // Present-lane real reading: advance the baseline before syncing so a failed
    // save_async doesn't make us re-fire every poll.
    it->second = color;

    // Provenance-neutral wording: the delta between two firmware readings is
    // a fact, whether it is our own write echoing back or a foreign edit.
    spdlog::info("{} Slot {} firmware color changed #{:06X} -> #{:06X}, "
                 "syncing override + Moonraker DB lane_data",
                 backend_log_tag(), slot_index, old_color, color);

    // External edit (Mainsail console, AD5X LCD, native zmod dialog,
    // CHANGE_ZCOLOR from any non-Helix path). Refresh the record's
    // color_rgb + material — preserving brand/spool_name/spoolman_id —
    // and push it to lane_data so OrcaSlicer's MoonrakerPrinterAgent
    // sees the new state.
    sync_override_to_firmware_locked(slot_index, color,
                                     materials_[static_cast<size_t>(slot_index)]);
    return true;
}

bool AmsBackendAd5xIfs::check_external_type_change(int slot_index,
                                                   const std::string& observed_material,
                                                   std::optional<uint32_t> observed_color,
                                                   bool slot_has_filament) {
    // Track a material baseline across empty lanes — mirroring
    // check_external_color_change, which keeps a live baseline over an empty
    // lane (empty color parses to the #808080 placeholder). A top-level
    // `if (observed_material.empty()) return` bails BEFORE baselining, so a
    // lane that is empty at boot never records a baseline; the FIRST insert
    // then hits the "first observation" branch below instead of "changed",
    // silently swallowing the type delta — color updates on screen, material
    // sticks on the stale override (#981/#1065 empty->insert). Baselining a
    // genuinely-empty lane to "" makes a later "" -> PETG a real edit that syncs.
    //
    // But an empty observed_material is NOT always an empty lane. It is also the
    // "no reading yet" signal when the parse hasn't populated materials_[idx]
    // (pre-GET_ZCOLOR boot) or when a split update sets color before material.
    // Distinguish them the same way the color path does: an empty material is a
    // genuine empty-lane reading ONLY when the lane is actually empty
    // (slot_has_filament == false) AND a firmware reading exists (observed_color
    // has a value — on a real empty lane that's the #808080 placeholder). When
    // the lane is present-but-empty-material, or no color reading exists yet,
    // treat empty as "no reading": skip without baselining, so the first REAL
    // material observation becomes the baseline (not a bogus "" -> X change that
    // would fabricate an override on a slot HelixScreen never touched).
    if (observed_material.empty() && (slot_has_filament || !observed_color.has_value()))
        return false;

    auto it = last_firmware_material_.find(slot_index);
    if (it == last_firmware_material_.end()) {
        // First observation for this slot — establish baseline (may be ""),
        // never an edit signal.
        last_firmware_material_[slot_index] = observed_material;
        spdlog::debug("{} Slot {} baseline material: '{}'", backend_log_tag(), slot_index,
                      observed_material);
        return false;
    }
    if (it->second == observed_material)
        return false; // unchanged — no edit signal

    const std::string old_material = it->second;

    // Only a present slot reporting a real (non-empty) material is an external
    // type edit worth syncing. Two skip sub-cases, treated differently for the
    // baseline (this asymmetry is what keeps an insert's type delta from being
    // swallowed, #1065):
    //   - EMPTY observation while the slot is empty == eject. Advance the
    //     baseline to "" so the subsequent insert is a genuine "" -> MATERIAL
    //     delta that syncs. (The top guard already returned for empty material
    //     on a PRESENT slot / no-color-reading, so here empty implies eject.)
    //   - NON-EMPTY material while the slot is not yet present == modern-ZMOD
    //     presence-lag insert: the firmware type surfaced one parse frame before
    //     IFS_STATUS Ports flipped the slot present. Do NOT advance the baseline
    //     — hold the old value so the delta survives until a present-lane frame,
    //     otherwise the sync is swallowed and the new type never reaches the
    //     override (color updated on screen, material stuck — #981/#1065).
    if (!slot_has_filament || observed_material.empty()) {
        if (observed_material.empty())
            it->second = observed_material; // eject: baseline -> ""
        spdlog::debug("{} Slot {} firmware material '{}' -> '{}' "
                      "(slot empty / no material — {}, sync skipped)",
                      backend_log_tag(), slot_index, old_material, observed_material,
                      observed_material.empty() ? "baseline updated" : "baseline held (#1065)");
        return false;
    }
    it->second = observed_material; // present-lane real delta: advance + sync below

    // The mirror inside sync_override_to_firmware_locked refreshes BOTH color
    // and material from the passed values, so we must hand it the real firmware
    // color — never a phantom — or it could clobber the override's color. On
    // AD5X ffmColor and ffmType come from the same parse, so a present material
    // implies a present color; if the color reading is somehow absent, update
    // the baseline but defer the sync to the next parse when both are readable.
    if (!observed_color.has_value()) {
        spdlog::debug("{} Slot {} firmware material changed {} -> {} but no color reading yet — "
                      "sync deferred",
                      backend_log_tag(), slot_index, old_material, observed_material);
        return false;
    }

    spdlog::info("{} Slot {} firmware material changed {} -> {}, syncing override "
                 "+ Moonraker DB lane_data",
                 backend_log_tag(), slot_index, old_material, observed_material);

    sync_override_to_firmware_locked(slot_index, *observed_color, observed_material);
    return true;
}

bool AmsBackendAd5xIfs::sync_override_to_firmware_locked(int slot_index, uint32_t firmware_color,
                                                         const std::string& firmware_material) {
    // The record carries what the firmware holds, for OrcaSlicer and other
    // lane_data readers; the lane itself shows the firmware reading filed
    // beside it, so an LCD or CHANGE_ZCOLOR edit wins whatever the record says.
    if (!mirror_firmware_identity_locked(slot_index, firmware_color, firmware_material)) {
        // The baseline already moved, so no later reading repeats this change:
        // the first record read copies it instead.
        if (!lane_records_ready()) {
            record_copy_owed_.insert(slot_index);
        }
        return false;
    }

    // parse_adventurer_json reads external_sync_count_ before/after its loop
    // to decide whether to also push an _IFS_VARS mirror to the
    // lessWaste/bambufy plugin's save_variables — see the comment block there
    // for why that's required (the plugins don't self-sync).
    ++external_sync_count_;
    return true;
}

void AmsBackendAd5xIfs::on_lane_records_read_locked() {
    if (override_store_ && override_store_->holds_extras_only() && !private_store_empty_) {
        private_store_empty_ = overrides_.empty();
        carry_over_lane_extras_locked();
    }
    for (const int slot_index : std::exchange(record_copy_owed_, {})) {
        const auto color = last_firmware_color_.find(slot_index);
        const auto material = last_firmware_material_.find(slot_index);
        if (color == last_firmware_color_.end() || material == last_firmware_material_.end()) {
            continue;
        }
        if (sync_override_to_firmware_locked(slot_index, color->second, material->second)) {
            ifs_vars_push_owed_ = true;
        }
    }
}

namespace {
/// Whether @p err says Klipper is not there to answer (restarting, or Moonraker
/// not connected to it), as opposed to a printer that answered or timed out.
bool klippy_unavailable(const MoonrakerError& err) {
    return err.type == MoonrakerErrorType::NOT_READY ||
           err.type == MoonrakerErrorType::CONNECTION_LOST ||
           err.message.find("Klippy") != std::string::npos;
}
} // namespace

void AmsBackendAd5xIfs::query_lane_writer(int attempt) {
    if (!client_ || firmware_writes_lane_records_) {
        return;
    }
    lane_writer_waits_for_klippy_ = false;
    json objects = json_util::null_object(lane_writer_objects_);
    auto token = lifetime_.token();
    const uint64_t session = lane_writer_session_;
    client_->send_jsonrpc(
        "printer.objects.query", json_util::objects_params(std::move(objects)),
        [this, token, session](const json& response) {
            json status = json::object();
            if (const json* found = json_util::find_path(response, "result", "status")) {
                status = *found;
            }
            token.defer("Ad5xIfsBackend::lane_writer_answer", [this, status, session]() {
                if (session != lane_writer_session_) {
                    return;
                }
                apply_lane_writer_status(status);
                // A reply that does not say leaves HelixScreen the writer, as on
                // a firmware that never is one.
                if (!firmware_writes_lane_records_) {
                    open_ifs_lane_records(false);
                }
            });
        },
        [this, token, attempt, session](const MoonrakerError& err) {
            token.defer("Ad5xIfsBackend::lane_writer_unanswered", [this, attempt, err, session]() {
                if (session != lane_writer_session_ || firmware_writes_lane_records_) {
                    return;
                }
                // Klipper not there yet says nothing about who writes lane_data:
                // ask again once it is ready (register_lane_writer_ready_listener()).
                if (klippy_unavailable(err)) {
                    spdlog::info("{} lane_data writer query: Klipper not ready ({}); asking "
                                 "once it is",
                                 backend_log_tag(), err.message);
                    lane_writer_waits_for_klippy_ = true;
                    return;
                }
                if (attempt > static_cast<int>(kLaneWriterRetryDelaysMs.size())) {
                    spdlog::warn("{} lane_data writer never answered ({}); HelixScreen writes "
                                 "lane_data",
                                 backend_log_tag(), err.message);
                    open_ifs_lane_records(false);
                    return;
                }
                const uint32_t delay = kLaneWriterRetryDelaysMs[static_cast<size_t>(attempt - 1)];
                spdlog::info("{} lane_data writer query failed ({}); asking again in {} ms",
                             backend_log_tag(), err.message, delay);
                schedule_lane_writer_query(attempt + 1, delay);
            });
        },
        kLaneWriterQueryTimeoutMs, /*silent=*/true);
}

void AmsBackendAd5xIfs::schedule_lane_writer_query(int attempt, uint32_t delay_ms) {
    auto token = lifetime_.token();
    const uint64_t session = lane_writer_session_;
    auto ask = [this, token, attempt, session]() {
        token.defer("Ad5xIfsBackend::lane_writer_retry", [this, attempt, session]() {
            if (session == lane_writer_session_) {
                query_lane_writer(attempt);
            }
        });
    };
    if (lv_is_initialized()) {
        helix::run_after_ms(delay_ms, std::move(ask));
    } else {
        ask();
    }
}

void AmsBackendAd5xIfs::register_lane_writer_ready_listener() {
    if (!client_) {
        return;
    }
    auto token = lifetime_.token();
    client_->register_method_callback(
        "notify_klippy_ready", kLaneWriterReadyHandler, [this, token](const json& /*msg*/) {
            token.defer("Ad5xIfsBackend::lane_writer_klippy_ready", [this]() {
                if (lane_writer_waits_for_klippy_ && !firmware_writes_lane_records_) {
                    query_lane_writer(1);
                }
            });
        });
}

void AmsBackendAd5xIfs::apply_lane_writer_status(const json& status) {
    const std::optional<bool> writes = helix::lane_writer::firmware_writes_lane_records(status);
    if (!writes || writes == firmware_writes_lane_records_ || !api_) {
        return;
    }
    // Once the firmware has taken lane_data, a lower version later in the same
    // session would hand its records back to a whole-record writer of ours.
    if (firmware_writes_lane_records_ == true) {
        spdlog::warn("{} the firmware no longer reports writing lane_data; keeping it the "
                     "writer until reconnect",
                     backend_log_tag());
        return;
    }
    open_ifs_lane_records(*writes);
}

void AmsBackendAd5xIfs::open_ifs_lane_records(bool firmware_writes) {
    firmware_writes_lane_records_ = firmware_writes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        own_lane_extras_.reset();
        private_store_empty_.reset();
        lane_extras_carried_ = false;
        // The identity frames that came before the answer are the firmware's.
        for (int slot = 0; slot < port_count(); ++slot) {
            update_slot_from_state(slot);
        }
    }
    spdlog::info("{} lane records: {}", backend_log_tag(),
                 firmware_writes ? "the firmware writes lane_data; ours are kept privately"
                                 : "HelixScreen writes lane_data");
    if (firmware_writes) {
        open_lane_record_store("ifs", kOverrideNamespace);
    } else {
        open_lane_record_store("ifs");
    }
}

helix::ams::ExtrasFields AmsBackendAd5xIfs::private_extras_fields() {
    helix::ams::ExtrasFields fields;
    fields.remaining_weight = true;
    fields.total_weight = true;
    return fields;
}

void AmsBackendAd5xIfs::configure_lane_record_store_locked(
    helix::ams::FilamentSlotOverrideStore& store) {
    // The firmware holds type, color, spool link, vendor and name. Vendor and
    // name stay here as well, for the text its command cannot carry; weights
    // it has no field for.
    store.set_extras_fields(private_extras_fields());
}

void AmsBackendAd5xIfs::refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) {
    if (!api_ || !store.holds_extras_only()) {
        return;
    }
    {
        // The firmware's identity arrives by status; lane_data is read only
        // until the carry-over has it.
        std::lock_guard<std::mutex> lock(mutex_);
        if (own_lane_extras_) {
            return;
        }
    }
    auto token = lifetime_.token();
    api_->database_get_namespace(
        helix::ams::kLaneDataNamespace,
        [this, token](const json& doc) {
            token.defer("Ad5xIfsBackend::adopt_own_lane_extras",
                        [this, doc]() { adopt_own_lane_extras(doc); });
        },
        [this, token](const MoonrakerError& err) {
            // Nothing written yet is an empty namespace, not an unreachable one.
            if (err.is_not_found()) {
                token.defer("Ad5xIfsBackend::no_own_lane_extras",
                            [this]() { adopt_own_lane_extras(json::object()); });
            }
        });
}

bool AmsBackendAd5xIfs::written_by_helixscreen(const json& wire) {
    if (helix::json_util::safe_string(wire, "writer") == helix::ams::kLaneDataWriter) {
        return true;
    }
    if (!wire.is_object()) {
        return false;
    }
    bool helix_key = false;
    json_util::for_each_member(wire, [&](const std::string& key, const json&) {
        helix_key = helix_key || key.rfind("helix_", 0) == 0;
    });
    return helix_key;
}

void AmsBackendAd5xIfs::adopt_own_lane_extras(const json& namespace_doc) {
    if (firmware_writes_lane_records_ != true) {
        return;
    }
    std::unordered_map<int, helix::ams::FilamentSlotOverride> own_extras;
    for (auto& [slot, entry] : helix::ams::parse_namespace_document(
             namespace_doc, helix::ams::LaneKeyStyle::Lane, backend_log_tag())) {
        if (entry.record.external_mirror) {
            continue;
        }
        // Records HelixScreen wrote while it was the writer hold its notes, signed
        // by it or carrying its keys under another writer's signature.
        if (written_by_helixscreen(entry.wire)) {
            own_extras.emplace(slot,
                               helix::ams::extras_only(entry.record, private_extras_fields()));
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!own_lane_extras_) {
        own_lane_extras_ = std::move(own_extras);
        carry_over_lane_extras_locked();
    }
}

bool AmsBackendAd5xIfs::apply_firmware_identities_locked(const json& status) {
    // Kept before the firmware's answer too: the status sends a slot again
    // only when it changes.
    // Every port the hardware can have is kept, not only today's count: the
    // frame that raises the count is read after this, and update_slot_from_state()
    // reads only the ports that exist.
    bool changed = false;
    for (auto& [slot, identity] : helix::lane_writer::slot_identities(status)) {
        if (slot >= ad5x::kMaxPorts) {
            continue;
        }
        const auto it = firmware_identities_.find(slot);
        if (it != firmware_identities_.end() && it->second.spool_id == identity.spool_id &&
            it->second.vendor == identity.vendor && it->second.name == identity.name &&
            it->second.filament_id == identity.filament_id &&
            it->second.bed_temp == identity.bed_temp) {
            continue;
        }
        firmware_identities_[slot] = std::move(identity);
        changed = changed || firmware_writes_lane_records_ == true;
    }
    return changed;
}

void AmsBackendAd5xIfs::carry_over_lane_extras_locked() {
    if (lane_extras_carried_ || !own_lane_extras_ || !private_store_empty_ || !override_store_) {
        return;
    }
    lane_extras_carried_ = true;
    if (!*private_store_empty_) {
        return;
    }
    // The private store starts empty when the firmware takes lane_data: the
    // notes HelixScreen kept in its own lane_data records move there once.
    // lane_data itself is the firmware's and is left as it is.
    // A slot that already holds a record of ours (an edit made since the read)
    // keeps it.
    int carried = 0;
    for (const auto& [slot, extras] : *own_lane_extras_) {
        if (overrides_.count(slot) > 0) {
            continue;
        }
        overrides_[slot] = extras;
        helix::ams::save_override_async(override_store_.get(), slot, extras, backend_log_tag(),
                                        "Carried-over record", lane_id(slot));
        ++carried;
    }
    if (carried > 0) {
        spdlog::info("{} carried {} lane record(s) of ours into {}", backend_log_tag(), carried,
                     kOverrideNamespace);
    }
}

std::string AmsBackendAd5xIfs::firmware_identity_params_locked(
    int slot_index, const std::string& material,
    const helix::ams::FilamentSlotOverride& prior) const {
    if (firmware_writes_lane_records_ != true) {
        return {};
    }
    const auto staged = overrides_.find(slot_index);
    if (staged == overrides_.end()) {
        return {};
    }
    // The record's identity as the edit leaves it, with the type the firmware
    // will store: the Orca id and temperatures are the ones a lane_data record
    // of ours would carry.
    helix::ams::FilamentSlotOverride o = staged->second;
    o.material = material;
    helix::lane_writer::SlotIdentity identity;
    identity.spool_id = o.spoolman_id;
    identity.vendor = o.brand;
    identity.name = o.spool_name;
    // A Generic preset is only a material claim: sent empty, the firmware
    // names its own profile for the type.
    const helix::ams::OrcaFilamentId orca = helix::ams::orca_filament_id_for(o);
    identity.filament_id = orca.generic ? std::string() : orca.id;
    // A temperature goes out only when this edit set or cleared it: one set on
    // the printer's own screen is the firmware's to keep. The firmware states
    // the bed temperature it holds, which is what the edit changes; it states
    // no user nozzle temperature, so that one is compared with our record.
    int bed_before = prior.bed_temp;
    if (const auto stated = firmware_identities_.find(slot_index);
        stated != firmware_identities_.end() && stated->second.bed_temp) {
        bed_before = *stated->second.bed_temp;
    }
    if (o.bed_temp != bed_before) {
        identity.bed_temp = o.bed_temp;
    }
    if (o.nozzle_temp != prior.nozzle_temp) {
        identity.nozzle_temp = o.nozzle_temp;
    }
    return helix::lane_writer::slot_identity_params(identity);
}

helix::FirmwareRouting AmsBackendAd5xIfs::firmware_default_routing() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // A DEFAULT is what the firmware routes with no help. The lessWaste/bambufy
    // plugin's table persists, so it is a standing default and the branch below
    // reports it. The [ifs] module's tool_map is per-print state (identity
    // until IFS_MAP_TOOL, cleared at print end), so a wire-table rig has no
    // standing table either — and reporting one full of -1 would strand every
    // tool unresolved, so answer the majority shape instead.
    if (!has_ifs_vars_) {
        return helix::FirmwareRouting::identity();
    }

    helix::FirmwareRouting routing;
    routing.head_for_tool.reserve(static_cast<size_t>(kToolMapSize));
    for (int t = 0; t < kToolMapSize; ++t) {
        const int port = tool_map_[static_cast<size_t>(t)]; // 1-based; kUnmappedPort = none
        routing.head_for_tool.push_back(valid_port(port) ? port - 1 : -1);
    }
    routing.fallback_head = -1; // tools past the table have no port
    return routing;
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

AmsError AmsBackendAd5xIfs::do_load_filament(int slot_index) {
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }

    int port = slot_index + 1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        note_filament_op_dispatch_locked();
        system_info_.action = AmsAction::HEATING;
        action_start_time_ = std::chrono::steady_clock::now();
        begin_phase_tracking_locked(/*is_unload=*/false);
        // Swap detection (#1065): if another lane is
        // currently seated, INSERT_PRUTOK_IFS will run an implicit UNLOAD of
        // it before loading the new lane. The default 90s LOADING budget
        // would fire mid-swap; flip swap_expected so check_action_timeout
        // applies kSwapLoadingTimeoutSeconds, and on_head_transition_locked
        // resets the LOADING clock when the implicit-unload head drop fires.
        // seated_chan_ is the live seated-port authority (1-based; 0 = none).
        if (seated_chan_ > 0 && seated_chan_ != port) {
            phase_tracker_.swap_expected = true;
            spdlog::info("{} Load slot {} while slot {} seated — swap_expected "
                         "(extended LOADING budget + head-drop clock reset)",
                         backend_log_tag(), slot_index, seated_chan_ - 1);
        }
        apply_phase_action_locked();
    }
    // Publish the busy state immediately (lock released) so the sidebar action
    // buttons hide and the context menu disables before the user can re-tap —
    // the action moved IDLE→HEATING above, so a STATE_CHANGED is always due.
    emit_event(EVENT_STATE_CHANGED);
    spdlog::info("{} Loading filament from port {}", backend_log_tag(), port);
    // Finalize on the macro's own completion (its gcode ack). INSERT_PRUTOK_IFS
    // is a linear, synchronous zmod macro (home → heat → feed → purge → unclamp);
    // it acks only after the purge fully runs. Like the unload, the synthesized
    // Purge phase has no sensor event and the confirming query can silently fail
    // on native ZMOD — without this the load sticks at Purge until the 90s
    // timeout flips to ERROR.
    //
    // ensure_homed_then() WITHOUT skip_homing does not double-home (#1248): the
    // macro's leading _G28 is conditional on homed_axes, so once our G28 has
    // run it falls through - one home either way.
    if (ifs_module_live_.load()) {
        // Standalone module: IFS_LOAD SLOT=n is the whole choreography - heat
        // to the slot material's own handling temperature (no TEMP= needed),
        // unload whichever lane is seated, feed to the toolhead sensor, then
        // the colour-distance-scaled purge. Same ack-finalize contract as the
        // zmod macro below: the ack fires only after the purge fully ran.
        return dispatch_load_macro("IFS_LOAD SLOT=" + std::to_string(port));
    }
    return dispatch_load_macro("INSERT_PRUTOK_IFS PRUTOK=" + std::to_string(port));
}

AmsError AmsBackendAd5xIfs::dispatch_load_macro(std::string gcode) {
    auto token = lifetime_.token();
    return ensure_homed_then(
        std::move(gcode), [this]() { finalize_op_after_macro(/*is_unload=*/false); },
        [this, token](const MoonrakerError& err) {
            token.defer("Ad5xIfsBackend::load_macro_failed",
                        [this, err]() { fail_op_after_macro(/*is_unload=*/false, err); });
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs, /*skip_homing=*/false, /*silent=*/true,
        // The firmware's own `!!` error is the user-facing report; this
        // callback only moves the op to ERROR.
        /*caller_surfaces_errors=*/false);
}

AmsError AmsBackendAd5xIfs::do_unload_filament(int slot_index) {
    bool head_empty;
    int current_slot;
    int seated_slot; // 0-based slot of the IFS_STATUS-seated port (-1 = none)
    UnloadLaneDecision decision;
    bool ffm_file_read;
    std::optional<int> ffm_file_channel;
    int nozzle_target_deci;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Stamp here, at the top, and not in the heated-unload branch below:
        // three of the four exits from this function route to eject_lane()
        // without ever touching phase_tracker_ or system_info_.action, so the
        // backend stays IDLE through an operation that legitimately empties the
        // toolhead. The stamp is what stops the runout detector reading that as
        // an unattended runout (#1250).
        note_filament_op_dispatch_locked();
        // Snapshot the routing decision under the lock, then act unlocked (the
        // eject/gcode paths re-acquire mutex_). NOT head_filament_ on its own:
        // the motion sensor also writes it and false-negatives on a loaded-idle
        // lane, and reading that as "empty" cold-ejects seated filament.
        head_empty = head_empty_for_unload_routing_locked();
        current_slot = system_info_.current_slot;
        seated_slot = seated_chan_ > 0 ? seated_chan_ - 1 : -1;
        decision = unload_lane_decision_locked();
        ffm_file_read = ffm_file_read_;
        ffm_file_channel = ffm_file_channel_;
        nozzle_target_deci = last_extruder_target_deci_;
    }
    const bool module_live = ifs_module_live_.load();
    bool clear_toolhead = slot_index == kClearToolheadSlot;

    // A specific slot that is NOT the firmware's active slot is never seated at
    // the toolhead — its filament sits in the lane, not the nozzle. Route it to a
    // cold per-lane eject (IFS_F11 on that port) instead of the heated
    // _IFS_REMOVE_CURRENT_PRUTOK, which resolves the channel from FFMInfo.channel
    // and backs out whatever is actually at the nozzle regardless of slot index.
    // Without this, "unload channel 1" while channel 3 is loaded heats the nozzle
    // and backs out channel 3, never touching channel 1, then stalls.
    // Fall through to the toolhead unload only when the slot IS
    // the active one (slot_index == current_slot), the caller asked to unload
    // whatever is active (slot_index < 0), or the firmware has lost its active
    // pointer while the head is loaded (current_slot < 0) — the unknown-origin
    // recovery case where removing the head is the intended action (see
    // can_unload_from_toolhead()).
    //
    // current_slot is derived through tool_map_/active_tool_; on the plugin path
    // it is owned by save_variables and can point at the wrong slot loaded-idle.
    // IFS_STATUS "Chan" is the physically seated port and is trusted directly: if
    // the tapped slot IS the seated channel, it must take the heated toolhead
    // unload even when current_slot disagrees — otherwise we cold-eject a seated,
    // un-cut filament and grind it (#981).
    if (slot_index >= 0 && current_slot >= 0 && slot_index != current_slot &&
        slot_index != seated_slot) {
        spdlog::info("{} Unload requested for non-active slot {} (active slot {}, seated slot {}) "
                     "-> cold lane eject",
                     backend_log_tag(), slot_index, current_slot, seated_slot);
        return eject_lane(slot_index);
    }

    // Firmware dropped its active pointer (current_slot < 0) but IFS_STATUS still
    // reports a physically seated port. Trust Chan as the seated authority: a tap
    // on a NON-seated slot must cold-eject that lane, not toolhead-cut the seated
    // one (a wrong-lane heat+cut). A tap ON the seated slot
    // falls through to the heated toolhead unload below. When neither authority
    // knows the seated slot (both < 0) we keep the existing unknown-origin recovery
    // (toolhead cut) untouched.
    if (slot_index >= 0 && current_slot < 0 && seated_slot >= 0 && slot_index != seated_slot) {
        spdlog::info("{} Unload requested for non-seated slot {} (no active slot, seated slot {}) "
                     "-> cold lane eject",
                     backend_log_tag(), slot_index, seated_slot);
        return eject_lane(slot_index);
    }

    // No filament seated at the nozzle: the toolhead unload would be a firmware
    // no-op. IFS_REMOVE_CURRENT_PRUTOK — and the _IFS_REMOVE_CURRENT_PRUTOK macro
    // that wraps it — early-returns when get_extruder_sensor() reads empty
    // (zmod_ifs.py:1149), so ZMOD homes (_G28) and then does nothing:
    // the user sees "homes and nothing happens." The filament is still in the lane, not the
    // toolhead, so route to the cold per-lane retract instead of a guaranteed
    // no-op (7AC4SDEX: head_switch_sensor empty, ifs_motion_sensor present — the
    // switch pair still calls that empty, so 7AC4SDEX keeps this branch).
    if (head_empty && clear_toolhead) {
        spdlog::info("{} Toolhead clear with empty toolhead sensor -> nothing to unload",
                     backend_log_tag());
        return AmsError(AmsResult::WRONG_STATE, "unload_filament: head sensor empty",
                        lv_tr("Nothing to unload: no filament at the nozzle"));
    }
    if (head_empty) {
        // "Unload whatever is active" (slot_index < 0) needs a concrete lane for
        // the cold eject — resolve through the seated channel, then the active
        // slot. Passing -1 through to eject_lane() fails validate_slot_index(),
        // and a caller that discards that error freezes the sidebar in "Heating".
        int eject_slot = slot_index >= 0    ? slot_index
                         : seated_slot >= 0 ? seated_slot
                                            : current_slot;
        if (eject_slot < 0) {
            spdlog::info("{} Unload with empty toolhead sensor and no seated/active lane -> "
                         "nothing to unload",
                         backend_log_tag());
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: head sensor empty, no seated or active lane",
                            lv_tr("Nothing to unload: no filament at the nozzle"));
        }
        spdlog::info("{} Unload with empty toolhead sensor -> cold lane eject (slot {})",
                     backend_log_tag(), eject_slot);
        return eject_lane(eject_slot);
    }

    // With no live active slot, decide_unload_lane() names the lane from the
    // records (#1324). Anything only the user can answer - which lane, or
    // whether to clear the extruder alone - is refused here, before anything
    // heats, and the caller asks (unload_lane_question()).
    int lane = slot_index;
    if (!clear_toolhead && slot_index < 0 && current_slot < 0) {
        switch (decision.verdict) {
        case UnloadLaneVerdict::UnloadLane:
            lane = decision.lane;
            break;
        case UnloadLaneVerdict::ConfirmClear:
            spdlog::info("{} Toolhead unload with no lane holding filament -> refused, the "
                         "extruder clear must be confirmed",
                         backend_log_tag());
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: only an extruder clear is possible, unconfirmed",
                            lv_tr("Confirm clearing the extruder to unload it"));
        case UnloadLaneVerdict::ConfirmLane:
        case UnloadLaneVerdict::PickLane:
            spdlog::info("{} Toolhead unload with no active, seated or remembered lane -> "
                         "refused, the lane must be chosen",
                         backend_log_tag());
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: no lane names the filament in the toolhead",
                            lv_tr("Choose which lane is in the toolhead to unload it"));
        case UnloadLaneVerdict::NotToolhead:
            break;
        }
    }
    // The module's IFS_UNLOAD is always told the lane: bare, it falls back on
    // its own records, which can disagree with the active slot shown here.
    if (module_live && !clear_toolhead && lane < 0 && current_slot >= 0) {
        lane = current_slot;
    }

    // Native ZMOD unloads the lane in FFMInfo.channel. With no active slot
    // that record has to be the lane being unloaded, and only the file says
    // what it holds: Helix's own copy is zeroed on an eject while the file
    // keeps the ejected lane.
    bool declare_lane = false;
    if (!module_live && !clear_toolhead && lane >= 0 && current_slot < 0) {
        switch (native_lane_dispatch(lane, ffm_file_read, ffm_file_channel)) {
        case NativeLaneDispatch::AsRecorded:
            break;
        case NativeLaneDispatch::Declare:
            declare_lane = true;
            break;
        case NativeLaneDispatch::RecordUnread:
            spdlog::info("{} Toolhead unload of slot {} before FFMInfo was read -> refused, "
                         "re-reading",
                         backend_log_tag(), lane);
            read_adventurer_json();
            return AmsError(AmsResult::WRONG_STATE, "unload_filament: FFMInfo.channel not read yet",
                            lv_tr("Still reading the printer's lane record. Try again in a "
                                  "moment."));
        case NativeLaneDispatch::NoRecord:
            spdlog::info("{} Toolhead unload of slot {} with no FFMInfo.channel in the file -> "
                         "refused, only the extruder clear can run",
                         backend_log_tag(), lane);
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: Adventurer5M.json has no FFMInfo.channel",
                            no_lane_record_message());
        case NativeLaneDispatch::RecordNamesOther:
            spdlog::info("{} Toolhead unload of slot {} while FFMInfo.channel={} -> refused",
                         backend_log_tag(), lane, ffm_file_channel.value_or(0));
            return AmsError(
                AmsResult::WRONG_STATE, "unload_filament: FFMInfo.channel names another lane",
                fmt::format(fmt::runtime(lv_tr("The printer records lane {} in the toolhead, "
                                               "not this one")),
                            ffm_file_channel.value_or(0)));
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::HEATING;
        action_start_time_ = std::chrono::steady_clock::now();
        begin_phase_tracking_locked(/*is_unload=*/true);
        apply_phase_action_locked();
    }
    // Publish the busy state immediately (lock released) so the sidebar action
    // buttons hide and the context menu disables before the user can re-tap.
    // Without this, the busy action is not surfaced until the next ~1.4s status
    // frame, leaving a window where a second tap hits the busy precondition and
    // produces the confusing "Unload failed: AMS is busy" toast (7L44W2B7). The
    // action moved IDLE→HEATING above, so a STATE_CHANGED is always due.
    emit_event(EVENT_STATE_CHANGED);

    // Dispatch ZMOD's own toolhead-unload macro rather than reconstructing it.
    // _IFS_REMOVE_CURRENT_PRUTOK is the firmware's "Remove from extruder" button
    // (observed working on hardware): it self-homes
    // (_G28), calls IFS_REMOVE_CURRENT_PRUTOK with NEED_TRASH=1
    // BYPASS_TEMPERATURE_CHECK=1, then resets the hotend to 0 and refreshes
    // color. Send it raw via execute_gcode(), never the bare Python command -
    // that skips the trash drop and leaves the nozzle hot. Verified against the
    // device cfg and ZMOD v1.7.1.
    //
    // Raw rather than ensure_homed_then() because the macro's own _G28 already
    // covers the unhomed case, so our G28 would add nothing. _G28 is conditional
    // on homed_axes and no-ops once we have homed (see filament_ops_self_home()
    // in the header).
    spdlog::info("{} Unloading filament from toolhead (slot {}, current_slot {}, seated_slot {}, "
                 "head_empty {})",
                 backend_log_tag(), slot_index, current_slot, seated_slot, head_empty);
    // Finalize on the macro's own completion (its gcode ack). The synthesized
    // Retract phase has no sensor event, and the IFS_STATUS Chan==0 / GET_ZCOLOR
    // confirm can silently fail on native ZMOD — leaving the op stuck at Retract
    // until the 90s timeout flips it to ERROR. The
    // macro ack is the reliable "unload fully ran" signal.
    auto on_complete = [this]() { finalize_op_after_macro(/*is_unload=*/true); };
    // A refusal for want of an IMoonrakerAPI runs on_error on this stack, so
    // the failure still hops to main itself.
    auto token = lifetime_.token();
    auto on_error = [this, token](const MoonrakerError& err) {
        token.defer("Ad5xIfsBackend::unload_macro_failed",
                    [this, err]() { fail_op_after_macro(/*is_unload=*/true, err); });
    };
    AmsError result;
    if (clear_toolhead) {
        spdlog::info("{} No lane can be named for the toolhead filament -> clearing the "
                     "extruder only",
                     backend_log_tag());
        result = execute_gcode(clear_toolhead_gcode(module_live, nozzle_target_deci), on_complete,
                               on_error);
    } else if (module_live) {
        // Standalone module: IFS_UNLOAD takes the nozzle contents back into the
        // lane and leaves it threaded (70 mm), resolving the heat from the
        // slot's material.
        std::string cmd = "IFS_UNLOAD";
        if (lane >= 0) {
            cmd += " SLOT=";
            cmd += std::to_string(lane + 1); // DISPLAY_NUMBERING_OK: gcode wire, not a label
        }
        result = execute_gcode(std::move(cmd), on_complete, on_error);
    } else {
        // _IFS_REMOVE_CURRENT_PRUTOK unloads the lane in FFMInfo.channel and
        // does nothing at all when that is 0, so a 0 gets the lane declared
        // first: SET_EXTRUDER_SLOT only writes FFMInfo.channel and moves nothing.
        std::string cmd;
        if (declare_lane) {
            cmd = "SET_EXTRUDER_SLOT SLOT=" +
                  std::to_string(lane + 1) + // DISPLAY_NUMBERING_OK: gcode wire, not a label
                  "\n";
        }
        cmd += "_IFS_REMOVE_CURRENT_PRUTOK";
        result = execute_gcode(std::move(cmd), on_complete, on_error);
    }
    // Backup re-query: for inactive-slot unloads on native ZMOD the head
    // sensor never changes, so detect_load_unload_completion() won't fire.
    // schedule_zcolor_query() coalesces with any trigger from the gcode
    // stream listener, so this is cheap when they overlap.
    schedule_zcolor_query("toolhead_unload");
    return result;
}

bool AmsBackendAd5xIfs::slot_unloads_to_toolhead(int slot_index, bool /*loaded_hint*/) const {
    int current_slot;
    int seated_slot;
    bool head_empty;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current_slot = system_info_.current_slot;
        seated_slot = seated_chan_ > 0 ? seated_chan_ - 1 : -1;
        head_empty = head_empty_for_unload_routing_locked();
    }
    // MUST mirror unload_filament()'s eject-vs-toolhead routing so the context
    // menu labels and dispatches the action correctly (Eject vs Unload). Any
    // divergence is caught by the "label matches routing" unit test. The
    // recovery-broadened loaded_hint (can_unload_from_toolhead returns true for
    // every slot when current_slot < 0 && head loaded) is intentionally ignored
    // here — the seated channel is the authority.
    if (slot_index >= 0 && current_slot >= 0 && slot_index != current_slot &&
        slot_index != seated_slot)
        return false; // cold lane eject (existing #981 guard)
    if (slot_index >= 0 && current_slot < 0 && seated_slot >= 0 && slot_index != seated_slot)
        return false; // firmware dropped pointer, seated known -> cold eject (5HR3HHS6)
    if (head_empty)
        return false; // empty toolhead -> cold lane eject
    return true;      // heated toolhead unload (cut)
}

void AmsBackendAd5xIfs::finalize_op_after_macro(bool is_unload) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Only finalize the op WE started and that is still in flight. If a
        // confirming IFS_STATUS / GET_ZCOLOR query already finalized it, or the
        // user moved on, phase_tracker_ is no longer our op — do nothing.
        if (phase_tracker_.active && phase_tracker_.is_unload == is_unload) {
            spdlog::info("{} {} macro complete (gcode ack) -> IDLE", backend_log_tag(),
                         is_unload ? "Unload" : "Load");
            system_info_.action = AmsAction::IDLE;
            if (is_unload) {
                clear_head_loaded_after_unload_locked();
                // Unlike the Chan/GET_ZCOLOR finalize paths (which refresh slots
                // in their own loops), this gcode-ack path otherwise wouldn't —
                // so the just-cleared head wouldn't reach the cached slot status.
                for (int i = 0; i < port_count(); ++i) {
                    update_slot_from_state(i);
                }
            }
            end_phase_tracking_locked();
            set_operation_detail_locked("");
            changed = true;
        }
    }
    if (changed) {
        PostOpCooldownManager::instance().schedule();
        // Reconcile presence/colours now that the lane state changed (drives the
        // present<->absent override-clear via GET_ZCOLOR / IFS_STATUS Ports).
        schedule_zcolor_query(is_unload ? "unload_macro_complete" : "load_macro_complete");
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendAd5xIfs::fail_op_after_macro(bool is_unload, const MoonrakerError& err) {
    if (err.type == MoonrakerErrorType::TIMEOUT) {
        return;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_tracker_.active && phase_tracker_.is_unload == is_unload) {
            spdlog::warn("{} {} macro failed -> ERROR: {}", backend_log_tag(),
                         is_unload ? "Unload" : "Load", err.message);
            system_info_.action = AmsAction::ERROR;
            system_info_.operation_indeterminate = false;
            end_phase_tracking_locked();
            if (!err.message.empty()) {
                set_operation_detail_locked(err.message);
            }
            changed = true;
        }
    }
    if (changed) {
        schedule_zcolor_query(is_unload ? "unload_macro_failed" : "load_macro_failed");
        emit_event(EVENT_STATE_CHANGED);
    }
}

AmsError AmsBackendAd5xIfs::do_select_slot(int slot_index) {
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }

    // Standalone module: it has no point-without-load command — selection IS a
    // load there (T<n> / IFS_SELECT wrap IFS_LOAD). SET_EXTRUDER_SLOT is zmod
    // vocabulary and would draw "Unknown command" from the console, so decline
    // rather than silently doing nothing (or worse, feeding filament from a
    // tap that promised not to).
    if (ifs_module_live_.load()) {
        return AmsError(AmsResult::NOT_SUPPORTED,
                        "select_slot: the standalone IFS module has no load-free selection",
                        lv_tr("This firmware can only switch slots by loading them"));
    }

    int port = slot_index + 1; // DISPLAY_NUMBERING_OK: 1-based SET_EXTRUDER_SLOT gcode parameter
    spdlog::info("{} Selecting port {}", backend_log_tag(), port);
    return execute_gcode("SET_EXTRUDER_SLOT SLOT=" + std::to_string(port));
}

AmsError AmsBackendAd5xIfs::do_change_tool(int tool_number) {
    if (tool_number < 0 || tool_number >= kToolMapSize) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }

    int port;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        port = tool_map_[static_cast<size_t>(tool_number)];
    }

    if (!valid_port(port)) {
        return AmsErrorHelper::invalid_parameter("Tool " + helix::ui::tool_label(tool_number) +
                                                 " is not mapped to any port");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        note_filament_op_dispatch_locked();
        system_info_.action = AmsAction::LOADING;
        action_start_time_ = std::chrono::steady_clock::now();
    }
    // Publish LOADING immediately, matching do_load_filament/do_unload_filament.
    // A tool change is a full swap - it drops the head sensor partway through -
    // and without this emit nothing tells the UI (or the runout detector's
    // "is an operation in flight" gate) that the busy state has begun until the
    // next ~1.4 s status frame.
    //
    // A_CHANGE_FILAMENT deliberately does NOT arm the phase tracker. The tracker
    // is finalized either by a macro-completion callback (load/unload both
    // install one) or by the ERROR timeout, and this call site has neither;
    // arming it here would make detect_load_unload_completion() early-return on
    // the head rise that currently snaps the action back to IDLE, so a tool
    // change would hang busy until the 90 s budget flipped it to ERROR. The
    // LOADING action above is what the runout gate keys on instead.
    emit_event(EVENT_STATE_CHANGED);
    spdlog::info("{} Changing to tool T{} (port {})", backend_log_tag(), tool_number, port);
    if (ifs_module_live_.load()) {
        // Standalone module: T<n> IS the tool change (T0..T3 -> IFS_SELECT
        // SLOT=1..4, with the mid-print save/restore IFS_SELECT wraps around
        // IFS_LOAD). The mapping lives in the module's macros, so send the
        // slicer spelling rather than re-deriving the slot here; the identity
        // tool_map_ the latch installs keeps port == tool_number + 1 anyway.
        // HEAD_LABEL_OK: the IFS module's own T<n> is its lane change into its one nozzle
        return ensure_homed_then("T" + std::to_string(tool_number));
    }
    // ensure_homed_then() without skip_homing, and NOT because A_CHANGE_FILAMENT
    // is known to need it. Unlike INSERT_PRUTOK_IFS / _IFS_REMOVE_CURRENT_PRUTOK,
    // this macro is not in the ZMOD tree at all: ZMOD ships CHANGE_FILAMENT and
    // _A_CHANGE_FILAMENT as RESPOND-only stubs and drives its own swaps through
    // INSERT_PRUTOK_IFS (zmod_color.py). A_CHANGE_FILAMENT comes from the stock
    // FlashForge config, which we have no copy of, so whether it self-homes is
    // unverified in either direction. Homing first is the safe side of that
    // unknown: an extra conditional _G28 costs nothing, while skipping ours in
    // front of a macro that does NOT self-home hands Klipper toolhead moves on
    // unhomed axes. Do not "fix" this to skip_homing=true without the cfg.
    return ensure_homed_then("A_CHANGE_FILAMENT CHANNEL=" + std::to_string(port));
}

AmsError AmsBackendAd5xIfs::eject_lane(int slot_index) {
    int len = filament_eject_default_.first;
    int speed = filament_eject_default_.second;
    std::string material;
    // The module's IFS_EJECT of its own loaded lane also clears the extruder,
    // heated to TEMP=, else the slot material's temperature, else the nozzle
    // target, and raises an error with none of them. An unlabelled lane has no
    // material temperature, so name one.
    std::optional<int> eject_temp_c;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }

        // A cold lane eject leaves system_info_.action IDLE, so it is invisible
        // to every "is something in flight" test the runout detector could make.
        // The dispatch stamp is that test (#1250).
        note_filament_op_dispatch_locked();

        if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
            return err;
        }

        // Refuse to cold-eject the lane currently seated at the toolhead: the
        // backward retract would fight the loaded filament. Mirror AFC's wording
        // so the UI surfaces a consistent message across backends.
        //
        // Shares head_empty_for_unload_routing_locked() with unload_filament()'s
        // router by necessity, not tidiness: the router sends an empty-head
        // unload HERE, so a refusal keyed on a different notion of "empty" could
        // reject the very call it just routed, and tell the user to "unload from
        // the toolhead first" for an unload that is already trying. Sharing the
        // predicate also closes the direct-Eject-tap half of the grinding hazard:
        // a motion-sensor false negative lets head_filament_ read false on
        // a seated lane and wave the cold retract straight through.
        if (system_info_.current_slot == slot_index && !head_empty_for_unload_routing_locked()) {
            return AmsError(AmsResult::WRONG_STATE, "Lane is loaded in toolhead",
                            lv_tr("Unload from toolhead first"), lv_tr("Use Unload before Eject"));
        }

        // Resolve the cold-retract LEN/SPEED from filament.json keyed by the
        // lane's material, falling back to the file's "default" entry (already
        // captured in filament_eject_default_), then to the hardcoded 1000/1200
        // the default pair is initialized to. An empty material or an
        // un-fetched/404 filament.json simply leaves the defaults in place.
        material = materials_[slot_index];
        if (!material.empty()) {
            auto it = filament_eject_params_.find(material);
            if (it != filament_eject_params_.end()) {
                len = it->second.first;
                speed = it->second.second;
            }
        }
        if (module_loaded_ == std::optional<int>(slot_index + 1) && material.empty()) {
            eject_temp_c = clear_toolhead_temp_c(last_extruder_target_deci_);
        }
    }

    int port = slot_index + 1; // DISPLAY_NUMBERING_OK: 1-based SLOT= gcode parameter (IFS_EJECT)
    const std::string port_str = std::to_string(port);
    AmsError err39;
    // A failed eject may have left the filament where it was: the port says.
    const auto finished = [this, slot_index]() { on_eject_finished(slot_index); };
    const auto failed = [finished](const MoonrakerError&) { finished(); };
    if (ifs_module_live_.load()) {
        // Standalone module: IFS_EJECT SLOT=n is the full per-lane eject
        // (clamp, retract the whole tube at the module's own speed, release),
        // clearing the extruder itself when - and only when - the ejected lane
        // is the loaded one. One command, one ack.
        spdlog::info("{} Eject lane {} (port {}) -> IFS_EJECT", backend_log_tag(), slot_index,
                     port);
        err39 = execute_gcode("IFS_EJECT SLOT=" + port_str +
                                  (eject_temp_c ? " TEMP=" + std::to_string(*eject_temp_c) : ""),
                              finished, failed);
    } else {
        spdlog::info("{} Cold eject lane {} (port {}, material '{}') -> IFS_F24 / IFS_F11 LEN={} "
                     "SPEED={} / IFS_F39",
                     backend_log_tag(), slot_index, port, material, len, speed);

        // Full per-lane eject mirroring zmod's _REMOVE_PRUTOK_IFS macro: clamp
        // the lane (F24) so the gear actually grips, cold-retract the full tube
        // length at the configured speed (F11 — no heat, no homing), then
        // unclamp (F39) so the filament is free to pull out by hand. Three
        // separate execute_gcode() calls in order, propagating the first error.
        // Use the plain execute_gcode() helper (NOT ensure_homed_then(), which
        // is for toolhead moves like load/unload).
        AmsError err = execute_gcode("IFS_F24 PRUTOK=" + port_str);
        if (!err.success()) {
            return err;
        }
        err = execute_gcode("IFS_F11 PRUTOK=" + port_str + " LEN=" + std::to_string(len) +
                            " SPEED=" + std::to_string(speed));
        if (!err.success()) {
            return err;
        }
        err39 = execute_gcode("IFS_F39 PRUTOK=" + port_str, finished, failed);
    }
    if (err39.success()) {
        // Optimistically reflect the eject locally so the menu updates at once,
        // even if the confirming GET_ZCOLOR/IFS_STATUS poll starves behind the
        // blocking eject gcode on the constrained AD5X (#1065: the ejected lane
        // keeps showing loaded and still offers Eject). IFS_F11 cold-retracts the
        // filament clear of the port silk sensor, so the lane is empty; the
        // scheduled poll re-confirms it when it lands. The lane can't be the
        // seated one (refused above), so clearing its presence never disturbs the
        // seated channel. The Spoolman override is retained (#1071) — only
        // presence drops, mirroring the IFS_STATUS Ports present->absent path.
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Belt-and-suspenders (#1065): the firmware doesn't blank
            // FFMInfo.channel / IFS_STATUS Chan on eject, so if a stale seated
            // pointer targets the just-ejected lane, kill the Unload affordance
            // now instead of waiting for the next head-gated poll.
            if (clear_seated_if_ejected_locked(slot_index)) {
                changed = true;
            }
            if (port_presence_[slot_index]) {
                port_presence_[slot_index] = false;
                eject_hold_[static_cast<size_t>(slot_index)] = EjectHold::Running;
                changed = true;
            }
            if (changed) {
                update_slot_from_state(slot_index);
            }
        }
        if (changed) {
            emit_event(EVENT_STATE_CHANGED);
        }
        schedule_zcolor_query("eject_lane");
    }
    return err39;
}

bool AmsBackendAd5xIfs::eject_holds_reading_locked(size_t idx, bool detected) {
    if (!detected) {
        eject_hold_[idx] = EjectHold::None;
    }
    return eject_hold_[idx] == EjectHold::Running;
}

void AmsBackendAd5xIfs::on_eject_finished(int slot_index) {
    auto judge = [this, token = lifetime_.token(), slot_index]() {
        token.defer("Ad5xIfsBackend::judge_ejected_port",
                    [this, slot_index]() { judge_ejected_port(slot_index); });
    };
    if (lv_is_initialized()) {
        helix::run_after_ms(kEjectSettleMs, std::move(judge));
    } else {
        judge();
    }
}

void AmsBackendAd5xIfs::judge_ejected_port(int slot_index) {
    const auto idx = static_cast<size_t>(slot_index);
    bool still_present = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (eject_hold_[idx] != EjectHold::Running) {
            return;
        }
        eject_hold_[idx] = EjectHold::Finished;
        // Port sensors arrive by subscription here, on change only, so an empty
        // reading would have released the hold already.
        still_present = has_per_port_sensors_ || ifs_module_live_.load();
        if (still_present) {
            port_presence_[idx] = true;
            note_presence_transition_locked(slot_index, false, true);
            update_slot_from_state(slot_index);
        }
    }
    if (still_present) {
        emit_event(EVENT_STATE_CHANGED);
    } else {
        schedule_zcolor_query("eject_finished");
    }
}

AmsError AmsBackendAd5xIfs::recover() {
    // Clear any latched ERROR state first — recovery is the explicit user
    // acknowledgement that the fault is dismissed, regardless of running_ state.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action == AmsAction::ERROR) {
            spdlog::info("{} Recovery: clearing ERROR state", backend_log_tag());
            system_info_.action = AmsAction::IDLE;
            set_operation_detail_locked("");
        }
        clear_runout_locked("recover()");
    }

    auto err = check_preconditions();
    if (!err.success())
        return err;

    // IFS_UNLOCK resets the IFS driver state machine — safest recovery command.
    // The standalone module's equivalent is IFS_RESET_DRIVER (stepper-driver
    // fault reset).
    const char* recover_cmd = ifs_module_live_.load() ? "IFS_RESET_DRIVER" : "IFS_UNLOCK";
    spdlog::info("{} Recovery: {}", backend_log_tag(), recover_cmd);
    return execute_gcode(recover_cmd);
}

AmsError AmsBackendAd5xIfs::reset() {
    // Clear any latched ERROR state first — reset is an explicit user recovery
    // acknowledgement, mirrors the recover() clearing policy.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action == AmsAction::ERROR) {
            spdlog::info("{} Reset: clearing ERROR state", backend_log_tag());
            retire_fault_locked("reset()");
        }
        clear_runout_locked("reset()");
    }

    auto err = check_preconditions();
    if (!err.success())
        return err;

    // IFS_UNLOCK resets the IFS driver — F15 (hard reset) is not exposed as a safe macro.
    // Same module mapping as recover(): IFS_RESET_DRIVER there.
    const char* reset_cmd = ifs_module_live_.load() ? "IFS_RESET_DRIVER" : "IFS_UNLOCK";
    spdlog::info("{} Reset: {}", backend_log_tag(), reset_cmd);
    return execute_gcode(reset_cmd);
}

void AmsBackendAd5xIfs::release_zmod_change_locked(const char* reason) {
    spdlog::warn("{} Z-Mod filament change released: {}", backend_log_tag(), reason);
    if (system_info_.action == AmsAction::SELECTING) {
        system_info_.action = AmsAction::IDLE;
        set_operation_detail_locked("");
    }
    zmod_change_owns_action_ = false;
    zmod_change_stale_ = true;
}

bool AmsBackendAd5xIfs::can_cancel_operation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !zmod_change_owns_action_;
}

void AmsBackendAd5xIfs::apply_zmod_change_macro(const json& status) {
    const std::optional<int> channel = zmod_change_channel(status);
    if (!channel) {
        return;
    }
    const bool changing = *channel != kZmodChangeIdleChannel;
    const bool in_job = job_holds_machine_now();

    bool action_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const AmsAction before = system_info_.action;
        if (changing) {
            // Our own ops drive the action through the phase tracker; this only
            // speaks for a change nothing of ours started.
            if (!zmod_change_stale_ && !phase_tracker_.active &&
                system_info_.action == AmsAction::IDLE) {
                system_info_.action = AmsAction::SELECTING;
                action_start_time_ = std::chrono::steady_clock::now();
                set_operation_detail_locked(TR_NOOP("Changing filament"));
                zmod_change_owns_action_ = true;
                zmod_change_in_job_ = in_job;
                zmod_change_saw_busy_ = klipper_busy_now();
            }
        } else {
            zmod_change_stale_ = false;
            if (zmod_change_owns_action_) {
                if (system_info_.action == AmsAction::SELECTING) {
                    system_info_.action = AmsAction::IDLE;
                    set_operation_detail_locked("");
                }
                zmod_change_owns_action_ = false;
            }
        }
        if (phase_tracker_.active) {
            zmod_change_owns_action_ = false;
        }
        action_changed = system_info_.action != before;
    }
    if (action_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendAd5xIfs::retire_fault_locked(const char* why) {
    system_info_.action = AmsAction::IDLE;
    clear_runout_locked(why);
    if (phase_tracker_.active) {
        end_phase_tracking_locked();
    }
    set_operation_detail_locked("");
}

AmsError AmsBackendAd5xIfs::clear_fault(int /*slot_index*/) {
    auto err = check_preconditions();
    if (!err.success())
        return err;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action != AmsAction::ERROR) {
            return AmsErrorHelper::success();
        }
        // The module reports its driver fault once, on the change into
        // driver_error, so a retired mirror would never come back while the
        // board stays faulted. Only IFS_RESET_DRIVER (recover()) clears it.
        if (module_driver_fault_) {
            return AmsErrorHelper::not_supported("Clearing a module driver fault");
        }
        retire_fault_locked("clear_fault()");
    }
    emit_event(EVENT_STATE_CHANGED);
    // The module firmware has no operation lock and no IFS_UNLOCK.
    if (ifs_module_live_.load()) {
        spdlog::info("{} Fault cleared: ERROR -> IDLE", backend_log_tag());
        return AmsErrorHelper::success();
    }
    spdlog::info("{} Fault cleared: ERROR -> IDLE, IFS_UNLOCK", backend_log_tag());
    return execute_gcode("IFS_UNLOCK");
}

AmsError AmsBackendAd5xIfs::do_cancel() {
    // Cancel is the way out of a running or stuck operation, so the busy and
    // link refusals of check_preconditions() would defeat it: cancel() reaches
    // here only with an operation in flight, and needs only a started backend.
    //
    // With the IFS offline it still goes out. Z-Mod's IFS_UNLOCK runs IFS_F18,
    // whose serial wait yields to Klipper's reactor and gives up after 10 s,
    // then _recover() sends IFS_F112 and IFS_F18 under their own bounded waits
    // before a G-code error comes back. Klipper never hangs, but its G-code
    // queue is held for about 25 s: a cancel during a print with the IFS dead
    // stalls the print's motion that long.
    if (!running_) {
        return AmsErrorHelper::not_connected(std::string(backend_log_tag()) +
                                             " backend not started");
    }
    // The rule the Cancel button follows: a Z-Mod filament change owns the
    // action, and its own macro is moving filament that IFS_UNLOCK would cut.
    if (!can_cancel_operation()) {
        return AmsErrorHelper::busy("a Z-Mod filament change");
    }

    // IFS_UNLOCK to abort current operation; the module's abort is IFS_STOP
    // (stop the board feeding mid-move).
    const char* cancel_cmd = ifs_module_live_.load() ? "IFS_STOP" : "IFS_UNLOCK";
    spdlog::info("{} Cancel: {}", backend_log_tag(), cancel_cmd);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::IDLE;
        clear_runout_locked("cancel()");
        if (phase_tracker_.active) {
            end_phase_tracking_locked();
            set_operation_detail_locked("");
        } else {
            system_info_.operation_phase = -1;
        }
    }
    return execute_gcode(cancel_cmd);
}

std::vector<helix::RecoveryAction>
AmsBackendAd5xIfs::runout_recovery_actions(const RunoutRecoveryInputs& in) {
    std::vector<helix::RecoveryAction> actions;
    const bool offer_load = !in.unit_offline && !in.head_has_filament && !in.load_gcode.empty();

    // The firmware's macro resolves the lane's temperature and heats itself, so
    // the load needs no preheat. Its leading `_G28` homes only an unhomed
    // toolhead, which is why it is offered homed and re-checked on the tap.
    if (offer_load) {
        helix::RecoveryAction load{lv_tr("Load"), in.load_gcode, "ifs::load", "primary"};
        load.requires_homed = true;
        actions.push_back(std::move(load));
    }

    // Resuming extrudes on the very next move, so the hotend has to be up: the
    // post-op cooldown or idle_timeout has usually taken it down by now. With
    // the head empty it is not primary, since the firmware refuses it.
    actions.push_back({lv_tr("Resume"), "RESUME", "ifs::resume",
                       in.head_has_filament ? "primary" : "", /*needs_hot_nozzle=*/true});

    // Clear the tail of the old spool and prime with the new one. Never sends
    // `_G28`: the job is paused with its axes already homed. Hot-only.
    actions.push_back(
        {lv_tr("Purge"), in.purge_gcode, "ifs::purge", "", /*needs_hot_nozzle=*/true});

    // Last resort: release the IFS if it wedged. The stock IFS_UNLOCK only
    // unclamps, moves no filament and is what a plain dismiss sends; the
    // module's IFS_RESET_DRIVER resets its stepper driver, so it reads as danger.
    // It goes to the IFS, so it is not offered while the IFS does not answer.
    if (!in.unit_offline) {
        const bool resets_driver = in.unlock_gcode == "IFS_RESET_DRIVER";
        actions.push_back(
            {lv_tr("Recover"), in.unlock_gcode, "ifs::unlock", resets_driver ? "danger" : ""});
    }
    return actions;
}

std::vector<helix::RecoveryAction> AmsBackendAd5xIfs::build_recovery_actions() const {
    // Caller holds mutex_. Atomic read is safe under the lock.
    const char* unlock_cmd = ifs_module_live_.load() ? "IFS_RESET_DRIVER" : "IFS_UNLOCK";
    if (!runout_active_) {
        // Operation-timeout fault. The unlock command releases the firmware's
        // operation lock; it moves no filament, so it stays tappable on a cold
        // nozzle (needs_hot_nozzle defaults false). It goes to the IFS, so an
        // IFS that does not answer gets no Recover.
        if (!ifs_answering()) {
            return {};
        }
        return {{lv_tr("Recover"), unlock_cmd, "ifs::unlock", "primary"}};
    }

    // Unattended runout: the print is paused with an empty toolhead. The load
    // is the backend's own INSERT_PRUTOK_IFS for the lane that ran out, offered
    // only where print_blocks_filament_load() lets a paused job load, which on
    // the loadcell-Z AD5X means the buried `_G28` is skipped because the
    // toolhead is homed. A home there would probe the nozzle into the part.
    RunoutRecoveryInputs in;
    in.head_has_filament = head_switch_seen_ && head_switch_present_;
    // The lane that ran out held the strand being purged out.
    float runout_limit_mm3_s = 0.0f;
    if (const SlotInfo* lane = slot_info_locked(runout_slot_)) {
        runout_limit_mm3_s = helix::max_flow::limit_for(lane->material, lane->catalog_id, 0).mm3_s;
    }
    in.purge_gcode = runout_purge_gcode(bin_purge_macros_, runout_limit_mm3_s,
                                        get_printer_state().get_discovery().filament_diameter_mm());
    in.unlock_gcode = unlock_cmd;
    in.unit_offline = !ifs_answering();
    const bool load_blocked = print_blocks_filament_load(
        current_print_lifecycle(), filament_ops_self_home(), self_home_skipped_when_homed(),
        toolhead_homed_now(), !head_empty_for_unload_routing_locked());
    if (runout_slot_ >= 0 && !load_blocked) {
        const int port = runout_slot_ + 1; // DISPLAY_NUMBERING_OK: 1-based PRUTOK= gcode parameter
        in.load_gcode = "INSERT_PRUTOK_IFS PRUTOK=" + std::to_string(port);
    }
    return runout_recovery_actions(in);
}

std::optional<helix::ErrorEvent> AmsBackendAd5xIfs::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.action != AmsAction::ERROR)
        return std::nullopt;
    if (runout_active_) {
        // Title mirrors Happy Hare's runout wording so the two backends read the
        // same on screen. operation_detail carries build_runout_detail_locked()'s
        // text, including the plugin sentence.
        return helix::make_ams_fault_event(
            helix::ErrorSource::IFS, lv_tr("Filament runout"),
            with_link_note(system_info_.operation_detail.empty()
                               ? std::string(lv_tr("Filament ran out at the toolhead"))
                               : std::string(lv_tr(system_info_.operation_detail.c_str()))),
            build_recovery_actions());
    }
    // A failed load or unload leaves the firmware's own `!!` text as the
    // detail; the wording table says what it means and what to do, in the same
    // words the console copy of that line gets.
    if (const auto known = helix::error_wording::classify(system_info_.operation_detail,
                                                          &get_printer_state().get_discovery())) {
        if (const auto worded = helix::error_wording::word(*known)) {
            return helix::make_ams_fault_event(helix::ErrorSource::IFS, worded->summary,
                                               with_link_note(worded->detail()),
                                               build_recovery_actions());
        }
    }
    return helix::make_ams_fault_event(
        helix::ErrorSource::IFS, lv_tr("Filament System Error"),
        with_link_note(system_info_.operation_detail.empty()
                           ? std::string(lv_tr("Filament operation failed"))
                           : std::string(lv_tr(system_info_.operation_detail.c_str()))),
        build_recovery_actions());
}

std::string AmsBackendAd5xIfs::with_link_note(std::string detail) const {
    if (const AmsError link = link_refusal(); !link.success()) {
        detail += "\n\n";
        detail += link.user_msg;
    }
    return detail;
}

std::optional<bool> AmsBackendAd5xIfs::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // The SWITCH pair is the authority (head_switch_seen_ latches only on a
    // real filament_switch_sensor publish); head_filament_ is conflated with
    // the motion sensor, which reads false on a loaded-but-idle lane — gating
    // on it would misreport a healthy seated lane as unaccounted. Until the
    // switch has ever been seen there is no observation, so no verdict.
    if (!head_switch_seen_) {
        return std::nullopt;
    }
    return head_switch_present_ && system_info_.current_slot < 0;
}

std::optional<int> AmsBackendAd5xIfs::remembered_unload_lane_locked() const {
    if (!persisted_seated_slot_.has_value()) {
        return std::nullopt;
    }
    const int slot = *persisted_seated_slot_;
    if (!valid_slot(slot) || !port_presence_[static_cast<size_t>(slot)]) {
        return std::nullopt;
    }
    return slot;
}

AmsBackendAd5xIfs::UnloadLaneDecision
AmsBackendAd5xIfs::decide_unload_lane(const UnloadLaneInputs& in) {
    if (!in.head_loaded) {
        return {UnloadLaneVerdict::NotToolhead, -1};
    }
    if (in.recorded_lane >= 0) {
        return {UnloadLaneVerdict::UnloadLane, in.recorded_lane};
    }
    // Only one lane fits in the shared path, so filament at the head with lane
    // n holding the hub is lane n's - while lane n still holds filament.
    if (in.module && in.at_hub_lane >= 0 && in.at_hub_lane < kMaxPorts &&
        in.present[static_cast<size_t>(in.at_hub_lane)]) {
        return {UnloadLaneVerdict::UnloadLane, in.at_hub_lane};
    }
    // Presence alone is only a guess: a runout tail or filament fed into the
    // toolhead from outside the IFS breaks it, so the user confirms even a
    // single candidate.
    int lone = -1;
    int count = 0;
    for (int i = 0; i < kMaxPorts; ++i) {
        if (in.present[static_cast<size_t>(i)]) {
            lone = i;
            ++count;
        }
    }
    if (count == 0) {
        return {UnloadLaneVerdict::ConfirmClear, -1};
    }
    if (count == 1) {
        return {UnloadLaneVerdict::ConfirmLane, lone};
    }
    return {UnloadLaneVerdict::PickLane, -1};
}

AmsBackendAd5xIfs::UnloadLaneDecision AmsBackendAd5xIfs::unload_lane_decision_locked() const {
    UnloadLaneInputs in;
    in.module = ifs_module_live_.load();
    in.head_loaded = !head_empty_for_unload_routing_locked();
    if (system_info_.current_slot >= 0) {
        in.recorded_lane = system_info_.current_slot;
    } else if (seated_chan_ > 0) {
        in.recorded_lane = seated_chan_ - 1;
    } else if (!in.module && valid_port(ffm_channel_)) {
        // _IFS_REMOVE_CURRENT_PRUTOK resolves this lane itself.
        in.recorded_lane = ffm_channel_ - 1;
    } else if (in.module || ffm_file_channel_.has_value()) {
        // On native ZMOD the remembered lane stands in only once the file has
        // been read: before that the firmware may record another lane, and
        // declaring this one would overwrite it.
        in.recorded_lane = remembered_unload_lane_locked().value_or(-1);
    }
    in.at_hub_lane = valid_port(module_at_hub_) ? module_at_hub_ - 1 : -1;
    in.present = port_presence_;
    return decide_unload_lane(in);
}

UnloadLaneQuestion AmsBackendAd5xIfs::unload_lane_question() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const UnloadLaneDecision decision = unload_lane_decision_locked();
    UnloadLaneQuestion question;
    if (decision.verdict == UnloadLaneVerdict::ConfirmLane) {
        question.lanes.push_back(decision.lane);
    } else if (decision.verdict == UnloadLaneVerdict::PickLane) {
        for (int i = 0; i < port_count(); ++i) {
            if (port_presence_[static_cast<size_t>(i)]) {
                question.lanes.push_back(i);
            }
        }
    } else if (decision.verdict == UnloadLaneVerdict::ConfirmClear) {
        question.confirm_clear_toolhead = true;
    }
    // Native ZMOD names its lane only through FFMInfo.channel. A file read
    // with no such record leaves no lane the firmware can be told to unload,
    // so the extruder clear is the one answer that can run.
    if (question.asks() && !ifs_module_live_.load() && ffm_file_read_ &&
        !ffm_file_channel_.has_value()) {
        question.lanes.clear();
        question.confirm_clear_toolhead = true;
        question.reason = no_lane_record_message();
    }
    return question;
}

std::string AmsBackendAd5xIfs::no_lane_record_message() {
    return lv_tr("The printer reports no lane record, so only clearing the extruder can unload "
                 "it.");
}

AmsBackendAd5xIfs::NativeLaneDispatch
AmsBackendAd5xIfs::native_lane_dispatch(int lane, bool file_read, std::optional<int> file_channel) {
    if (!file_read) {
        return NativeLaneDispatch::RecordUnread;
    }
    if (!file_channel.has_value()) {
        return NativeLaneDispatch::NoRecord;
    }
    if (*file_channel == 0) {
        return NativeLaneDispatch::Declare;
    }
    return *file_channel == lane + 1 ? NativeLaneDispatch::AsRecorded
                                     : NativeLaneDispatch::RecordNamesOther;
}

int AmsBackendAd5xIfs::clear_toolhead_temp_c(int nozzle_target_deci) {
    // No lane names a material to take a temperature from, so a nozzle the
    // user already heated keeps its target. The module's clear refuses below
    // 150C.
    const int target_c = helix::temperature_rules::deci_to_degrees(nozzle_target_deci);
    return target_c >= kClearToolheadMinTempC ? target_c : kClearToolheadFallbackTempC;
}

std::string AmsBackendAd5xIfs::clear_toolhead_gcode(bool module_live, int nozzle_target_deci) {
    const int temp_c = clear_toolhead_temp_c(nozzle_target_deci);
    if (module_live) {
        // The module's extruder clear (cut, wipe, withdraw) with no SLOT=: it
        // clamps and retracts no lane.
        // The private macro does not restore a toolhead sensor an earlier
        // failed op left muted; every public module entry point does that first.
        return "_IFS_SENSOR_RESUME\n_IFS_CLEAR_EXTRUDER TEMP=" + std::to_string(temp_c);
    }
    // ZMOD's own no-IFS unload, the PRUTOK=0 branch of _REMOVE_PRUTOK_IFS:
    // home, heat, cut, drop the stub in the trash and withdraw the extruder,
    // touching no lane. Called directly because its public wrapper fills TEMP
    // from a lane's config, and lane 0 has none.
    return "_REMOVE_PRUTOK_IFS PRUTOK=0 TEMP=" + std::to_string(temp_c);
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

bool AmsBackendAd5xIfs::apply_ifs_vars_macro_locked(const ad5x::IfsVarsMacro& macro) {
    bool changed = false;

    // lessWaste's runout backup toggle. Accepts the jinja int form the variable
    // dump shows (`variable_backup: 0`) and a bool, since neither plugin's schema
    // is pinned by anything we control.
    if (const auto parsed = macro.backup; parsed && parsed != ifs_backup_variable_) {
        ifs_backup_variable_ = parsed;
        // Mirror into the snapshot so get_system_info() agrees with the capabilities.
        // ifs_backup_variable_ stays the source of truth - it can be nullopt, which
        // the bool cannot express and which caps.enabled reports as Unknown.
        system_info_.endless_spool_enabled = *parsed;
        spdlog::info(
            "{} _IFS_VARS variable_backup = {} (automatic backup-spool switching on runout)",
            backend_log_tag(), *parsed ? "on" : "off");
        changed = true;
    }

    // lessWaste's own post-boot IFS-unlock workaround (`_UNLOCK_IFS` ->
    // IFS_F18 after display_off_timeout). Log-only visibility, no state
    // subjects consume it: when a runout investigation lands on a device where
    // this is off, the bundle must show it, because a plain reboot may itself
    // change IFS behavior (clamped lanes) and confound a comparison against
    // the stock screen (#1247).
    // The plugin owns the unlock; HelixScreen does not send hardware motion
    // unprompted.
    if (const auto parsed = macro.unlock_after_boot; parsed && parsed != ifs_unlock_after_boot_) {
        ifs_unlock_after_boot_ = parsed;
        spdlog::info("{} _IFS_VARS ifs_unlock_after_boot = {} (plugin's own post-boot "
                     "IFS-unlock workaround)",
                     backend_log_tag(), *parsed ? "on" : "off");
    }

    return changed;
}

OperationStepModel AmsBackendAd5xIfs::get_operation_step_model(StepOperationType op) const {
    // The AD5X synthesizes three firmware phases for each direction (see
    // apply_phase_action_locked): unload = Heat → Cut → Retract, load = Heat →
    // Feed → Purge. phase_id matches the operation_phase index (0/1/2) the
    // ams_operation_phase subject carries. Only the Heat step shows a live
    // nozzle temperature. Labels are wrapped in lv_tr() so they are translated
    // and picked up by the string-extraction tooling (mirrors Snapmaker).
    const bool unload = (op == StepOperationType::UNLOAD);
    const auto& phases = unload ? kIfsUnloadPhases : kIfsLoadPhases;
    OperationStepModel model;
    model.steps.push_back({lv_tr("Heat nozzle"), 0, false, /*live_temp=*/true, phases[0]});
    if (unload) {
        model.steps.push_back({lv_tr("Cut filament"), 1, false, false, phases[1]});
        model.steps.push_back({lv_tr("Retract"), 2, false, false, phases[2]});
    } else {
        model.steps.push_back({lv_tr("Feed filament"), 1, false, false, phases[1]});
        model.steps.push_back({lv_tr("Purge"), 2, false, false, phases[2]});
    }
    return model;
}

lv_subject_t* AmsBackendAd5xIfs::get_operation_step_index_subject(StepOperationType /*op*/) {
    // The synthesized phase index (0/1/2) drives the current step directly via
    // AmsState's operation_phase subject — sync_from_backend() copies
    // system_info_.operation_phase into it.
    return AmsState::instance().get_ams_operation_phase_subject();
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

std::string AmsBackendAd5xIfs::write_port_locked(int slot_index, SlotInfo& slot,
                                                 const SlotInfo& info) {
    auto idx = static_cast<size_t>(slot_index);

    // colors_[idx] / materials_[idx] are firmware-truth caches: only a printer
    // frame (a parse) moves them. The edit's own values travel with the
    // callers below and the firmware writers in apply_user_edit(); the echo
    // parse is what finally lands them in the caches.

    // Normalize material to a value the IFS firmware will accept.
    // Empty input stays empty (an empty slot has no material), but any
    // non-empty input is coerced to the firmware whitelist so we never
    // send "PLA+" or "Silk PLA" and hit "Invalid material type".
    const std::string normalized_material =
        info.material.empty() ? std::string{} : normalize_material(info.material);

    // With no presence reading of any kind, infer it from the identity the
    // caller supplied: colour or material means occupied, neither means
    // empty. This is a last resort for devices that report nothing, and it
    // must stand down the moment a real reading exists. Identity survives an
    // eject by design (#1071), so on a device whose silk sensors have
    // spoken, inferring from it resurrects a lane the sensors reported
    // empty. Same guard as the three other inference sites: apply_zcolor's
    // slot lines, the Adventurer5M.json poll, and schedule_zcolor_query.
    if (!has_per_port_sensors_ && !ifs_status_ports_seen_.load()) {
        bool has_data = !normalized_material.empty() || ams::is_declarable_color(info.color_rgb);
        port_presence_[idx] = has_data;
    }

    spdlog::debug("{} slot {} written: color={:06X}, material={} (raw={}), "
                  "presence={}",
                  backend_log_tag(), slot_index, info.color_rgb & 0xFFFFFF, normalized_material,
                  info.material, port_presence_[idx]);

    // Update entry directly. Covers every resolver-owned SlotInfo field the
    // caller may have set, not just the IFS-native color/material, otherwise a
    // sync would silently drop brand / spool_name / spoolman_* / color_name and
    // the UI would snap back to the previous values on the next
    // get_slot_info(). material comes from normalized_material: firmware
    // re-reads the spelling it issued, not the string the user typed.
    helix::ams::copy_resolver_owned_identity(slot, info);
    slot.material = normalized_material;

    return normalized_material;
}

void AmsBackendAd5xIfs::settle_port_locked(int slot_index) {
    auto* entry = slots_.get_mut(slot_index);
    if (!entry) {
        return;
    }

    // write_port_locked() has already put the caller's identity on the slot.
    // Recalculate slot status now that port_presence may have changed, and
    // keep that identity across the recalculation.
    //
    // update_slot_from_state() repaints identity from the firmware-truth
    // caches and the lane's filed records. The write that led here is on
    // neither: an edit's declaration is filed by commit_user_edit() once
    // apply_user_edit() returns, and a sync files nothing at all. Worse, on a
    // re-bind the lane still holds the records describing the spool this write
    // replaces, and user_edit_observation() declares the id alone, so those
    // records never speak for the new binding at all. A paint run here
    // therefore lays the OUTGOING spool's identity over the incoming one
    // (prestonbrown/helixscreen#1672).
    //
    // So snapshot what the caller wrote, let the parse run for the status and
    // presence it recomputes, and put the identity back over its answer. The
    // repaint commit_user_edit() runs once the declaration is filed is what
    // lays down the lane's real verdict.
    const SlotInfo caller = entry->info;
    update_slot_from_state(slot_index);

    if (auto* settled = slots_.get_mut(slot_index)) {
        helix::ams::copy_resolver_owned_identity(settled->info, caller);
    }
}

AmsError AmsBackendAd5xIfs::apply_user_edit(int slot_index, const SlotInfo& info) {
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }

    // Assigned inside the locked block below; hoisted here so the write paths
    // (outside the lock, further down) carry the same normalized value
    // write_port_locked() returned.
    std::string normalized_material;
    // What the firmware edit command takes beyond type and color, where the
    // firmware writes lane_data.
    std::string identity_params;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, port_count() - 1);
        }
        // Which command and which record an edit takes depend on who writes
        // lane_data, so it waits, refused, until the firmware has said.
        if (lane_writer_awaited_ && !firmware_writes_lane_records_) {
            spdlog::info("{} slot {} edit refused: the lane records are not open yet",
                         backend_log_tag(), slot_index);
            return AmsError(AmsResult::BUSY, "apply_user_edit: lane_data writer not known yet",
                            lv_tr("Still reading the printer's lane records"),
                            lv_tr("Try again in a moment."));
        }
        normalized_material = write_port_locked(slot_index, entry->info, info);

        // Brand, spool, weights, colour name and temperatures go in the
        // lane_data record. Colour and type go to the firmware below; the
        // record takes them from the firmware's echo, so it never names a
        // colour the firmware refused.
        // The record before this edit: what the edit changed is sent.
        const auto prior = overrides_.find(slot_index);
        const helix::ams::FilamentSlotOverride prior_record =
            prior != overrides_.end() ? prior->second : helix::ams::FilamentSlotOverride{};
        persist_record_beside_firmware_locked(slot_index, info);
        identity_params =
            firmware_identity_params_locked(slot_index, normalized_material, prior_record);

        settle_port_locked(slot_index);
    }

    restate_pending_as_stored(slot_index, std::nullopt, normalized_material);

    // Bare-hex spelling of the edit's colour — the wire form IFS_SET_MATERIAL,
    // Adventurer5M.json and the _IFS_VARS payloads all carry. The caches still
    // hold the printer's last reading until the echo parse; every writer below
    // takes the edit's own values, not theirs.
    char color_hex[7];
    snprintf(color_hex, sizeof(color_hex), "%06X", info.color_rgb & 0xFFFFFF);

    if (ifs_module_live_.load()) {
        // Standalone module: IFS_SET_MATERIAL is the writer. The module
        // owns Adventurer5M.json itself ("a stock UI that writes it stays
        // in agreement" is its design rule), so writing the file directly
        // from here would race the module's own mtime-cached view — and
        // the _IFS_VARS mirror below has no plugin to talk to. TYPE=/
        // COLOR= absent means leave-alone and empty means clear; we hold
        // the full post-edit state, so always send both. COLOR is bare
        // hex because klipper's parser eats '#' as a comment start — the
        // module re-prefixes it on its side.
        auto err = execute_gcode(
            "IFS_SET_MATERIAL SLOT=" +
            std::to_string(slot_index + 1) + // DISPLAY_NUMBERING_OK: gcode wire, not a label
            " TYPE=" + normalized_material + " COLOR=" + color_hex + identity_params);
        if (!err.success()) {
            return err;
        }
    } else {
        // Write directly to Adventurer5M.json — zmod's authoritative store.
        // CHANGE_ZCOLOR is the macro-level equivalent but always emits the
        // Mainsail "Select print materials" prompt and (on display=True
        // setups) a native AD5X-screen popup, both of which the user must
        // dismiss manually. zmod re-reads Adventurer5M.json on every
        // GET_ZCOLOR call (no in-memory cache), so direct file writes are
        // picked up without ceremony.
        auto err = write_adventurer_json(slot_index, color_hex, normalized_material);
        if (!err.success()) {
            return err;
        }

        // lessWaste/bambufy users: also persist to the plugin's save_variables
        // store so its purge-skip logic sees consistent colors. zmod does not
        // read these — both writes are required for fully-synchronized state.
        // Best-effort: a failure here doesn't fail the operation because zmod's
        // truth (Adventurer5M.json) is already current.
        if (has_ifs_vars_) {
            std::string colors_val;
            std::string types_val;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                // The payload replaces the plugin's whole list, so splice the
                // edited lane's values over the firmware-truth arrays; every
                // other lane keeps what the printer last said.
                colors_val = build_ifs_list_value(/*colors=*/true, slot_index, color_hex);
                types_val = build_ifs_list_value(/*colors=*/false, slot_index, normalized_material);
            }
            auto colors_err = write_ifs_var("colors", colors_val);
            if (!colors_err.success()) {
                spdlog::warn("{} _IFS_VARS colors write failed for slot {}: {}", backend_log_tag(),
                             slot_index, colors_err.technical_msg);
            }
            auto types_err = write_ifs_var("types", types_val);
            if (!types_err.success()) {
                spdlog::warn("{} _IFS_VARS types write failed for slot {}: {}", backend_log_tag(),
                             slot_index, types_err.technical_msg);
            }
        }
    } // zmod/plugin write path (module path dispatched above)

    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return AmsErrorHelper::success();
}

SlotInfo* AmsBackendAd5xIfs::identity_slot_locked(int slot_index) {
    return cached_slot_locked(slot_index);
}

SlotInfo* AmsBackendAd5xIfs::cached_slot_locked(int slot_index) {
    // Only the lane's resolution goes stale between frames: the readings and
    // baselines update_slot_from_state() took are still this port's own, so a
    // repaint re-runs the paint alone.
    auto* entry = slots_.get_mut(slot_index);
    return entry ? &entry->info : nullptr;
}

void AmsBackendAd5xIfs::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto it = overrides_.find(slot_index);
    const helix::ams::FilamentSlotOverride* ovr = it == overrides_.end() ? nullptr : &it->second;
    helix::ams::clear_lane_only_identity(slot, ovr);
    // colour_name joins the shared set here and not in the helper: AD5X
    // firmware has no name key at all, where Happy Hare's gate map states one.
    if (ovr != nullptr && !ovr->color_name.empty()) {
        slot.color_name = ovr->color_name;
    } else {
        slot.color_name.clear();
    }
}

bool AmsBackendAd5xIfs::remap_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Native is declared unconditionally because that is what this backend is
    // built to do. Whether the write can LAND is this question, and two
    // firmware stacks answer it: the Forge-X [ifs] module echoing its
    // tool_map, or ZMOD with the lessWaste/bambufy plugin's _IFS_VARS macro.
    // Either one alone enables remapping for its population, as does a print
    // start that carries the map.
    return ifs_tool_map_live_ || has_ifs_vars_ || print_start_takes_tool_slots_;
}

helix::PrintStartParams
AmsBackendAd5xIfs::print_start_params(const std::map<int, int>& tool_slots) const {
    // A start that carries a lane map turns the IFS on for that print
    // (Z-Mod adds SILENT=1), which is what bypass is there to stop.
    if (!print_start_takes_tool_slots_ || is_bypass_active()) {
        return {};
    }
    std::map<int, int> ports;
    for (const auto& [tool, slot] : tool_slots) {
        if (valid_slot(slot)) {
            ports[tool] = slot + 1; // DISPLAY_NUMBERING_OK: the firmware's 1-based port
        }
    }
    return helix::print_start::tool_slot_params(ports);
}

bool AmsBackendAd5xIfs::owns_tool_mapping_table() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Same gate, different question: get_tool_mapping() returns {} without a
    // contract, so there is no table for a ToolTopology to be built from.
    return ifs_tool_map_live_ || has_ifs_vars_;
}

std::vector<int> AmsBackendAd5xIfs::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ifs_tool_map_live_ && !has_ifs_vars_) {
        return {};
    }
    std::vector<int> result(kToolMapSize, -1);
    int highest_mapped = -1;
    for (size_t t = 0; t < kToolMapSize; ++t) {
        int port = tool_map_[t];
        if (valid_port(port)) {
            result[t] = port - 1;
            highest_mapped = static_cast<int>(t);
        }
    }
    // Stop at the highest tool the firmware actually maps. AmsState's
    // build_ams_topology() takes ToolTopology::tool_count straight from this
    // vector's length, so returning all 16 addressable T-numbers makes a 4-port,
    // single-hotend AD5X advertise a 16-tool machine. Trailing -1 padding is the
    // only thing dropped: entries below the cut keep their index, so an unmapped
    // T1 stays a -1 hole rather than sliding T2 down into its place. An entirely
    // unmapped register yields an empty vector, which is what the
    // !ifs_tool_map_live_ path above already returns and what
    // build_ams_topology() reads as "fall back to a 1:1 map from the slot
    // count".
    result.resize(static_cast<size_t>(highest_mapped + 1));
    return result;
}

AmsError AmsBackendAd5xIfs::can_set_tool_mapping(int tool_number, int slot_index) const {
    if (tool_number < 0 || tool_number >= kToolMapSize) {
        return AmsErrorHelper::invalid_parameter("Invalid tool number");
    }
    bool wire_backed = false;
    bool plugin_backed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wire_backed = ifs_tool_map_live_;
        plugin_backed = has_ifs_vars_;
    }
    if (wire_backed) {
        return validate_slot_index(slot_index);
    }
    // The plugin table is four ports wide, so a lane past the fourth that an
    // IFS Jacker adds cannot be written there. Any other out-of-range slot is
    // stored as unmapped.
    if (plugin_backed && slot_index >= kDefaultPorts && valid_slot(slot_index)) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, kDefaultPorts - 1);
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendAd5xIfs::set_tool_mapping_impl(int tool_number, int slot_index) {
    if (auto err = can_set_tool_mapping(tool_number, slot_index); !err.success()) {
        return err;
    }

    bool wire_backed = false;
    bool plugin_backed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wire_backed = ifs_tool_map_live_;
        plugin_backed = has_ifs_vars_;
    }

    // Forge-X [ifs] module: the wire owns the table. The module applies the
    // verb and echoes the new tool_map by subscription, so there is no
    // optimistic local write — a firmware refusal (aiming a tool at a lane
    // with no filament) leaves get_tool_mapping() reporting what the printer
    // actually has, and the gcode error path reports the refusal itself.
    // slot_index is the AmsBackend contract's 0-based slot; SLOT= is the
    // 1-based lane the module speaks. The module has no "unmapped" state
    // (every tool always aims at a lane), so an out-of-range slot is a
    // structural error, not a verb to send. Takes precedence when both
    // contracts are detected (apply_ifs_tool_map_locked logs that case).
    if (wire_backed) {
        std::string verb = "IFS_MAP_TOOL TOOL=" + std::to_string(tool_number) + " SLOT=";
        verb += std::to_string(slot_index + 1); // DISPLAY_NUMBERING_OK: gcode wire, not a label
        return execute_gcode(verb);
    }

    // ZMOD + lessWaste/bambufy: the plugin's save_variables table. Applied
    // locally (the read-back is polled, not pushed) and persisted through the
    // _IFS_VARS macro the plugin replays at print start.
    // can_set_tool_mapping() refused a lane the plugin table cannot name.
    const int port = valid_slot(slot_index) ? (slot_index + 1) : kUnmappedPort;
    std::string tools_val;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tool_map_[static_cast<size_t>(tool_number)] = port;
        rebuild_slot_tool_mapping_locked();
        if (plugin_backed) {
            tools_val = build_tool_map_value();
        }
    }
    // No contract detected: nothing echoes or replays a mapping, the answer
    // remap_ready() already gives before a caller gets here.
    AmsError result = plugin_backed ? write_ifs_var("tools", tools_val) : AmsErrorHelper::success();
    // Z-Mod's built-in AFC keeps its own lane map for the Fluidd/Mainsail AFC
    // panels, lane N being port N. It does not route the print, which takes
    // the map at the start (print_start_params()), so it only follows the pick,
    // and a refused SET_MAP never costs the table above its write. With AFC
    // off there is no SET_MAP, though the print start may still take the map.
    if (keeps_afc_lane_map_ && port != kUnmappedPort) {
        AmsError lane_map =
            execute_gcode(fmt::format("SET_MAP LANE=lane{} MAP=T{}", port, tool_number));
        if (result.success() && !lane_map.success()) {
            result = lane_map;
        }
    }
    return result;
}

AmsError AmsBackendAd5xIfs::reset_tool_mappings() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ifs_tool_map_live_) {
            // Only the [ifs] module has a reset verb; the plugin contract has
            // none (its table is 16 independently-written entries), so the
            // base's not_supported answer stands for the ZMOD path.
            return AmsErrorHelper::not_supported("IFS tool map not available");
        }
    }
    // The module restores the identity itself and the echo frame rewrites our
    // copy, so no local state is touched here.
    return execute_gcode("IFS_MAP_TOOL RESET=1");
}

AmsError AmsBackendAd5xIfs::enable_bypass() {
    auto err = check_preconditions();
    if (!err.success())
        return err;
    // The firmware reads these settings at every colour change and print start.
    if (auto printing = refuse_if_printing(/*paused_blocks=*/true); !printing.success()) {
        return printing;
    }
    bool direct_feed = false;
    zmod_direct_feed::Settings current;
    {
        // The head reading the unload routing trusts: filament there is
        // unloaded before bypass takes the path.
        std::lock_guard<std::mutex> lock(mutex_);
        if (!head_empty_for_unload_routing_locked()) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is still loaded. Unload it before enabling bypass."),
                            "");
        }
        direct_feed = zmod_direct_feed_applies_locked();
        if (direct_feed && !zmod_feed_) {
            // Saving defaults as the user's values would restore over their own.
            return AmsErrorHelper::wrong_state("Z-Mod settings not read yet",
                                               "a save_variables frame");
        }
        current = zmod_feed_.value_or(zmod_direct_feed::Settings{});
    }

    spdlog::info("{} Enabling bypass (external) mode", backend_log_tag());
    if (direct_feed) {
        // Saved before the write, so a write that lands and an app that dies
        // before the next frame still leave the user's values to restore.
        // Settings already feeding direct are not the user's: a second enable
        // keeps the first one's record. REMOVE_FILAMENT is the exception, as
        // no direct-feed mode set before this one changed it.
        if (!zmod_direct_feed::feeds_direct(current)) {
            direct_feed_store_->save(current);
        } else {
            auto record = direct_feed_store_->load();
            if (!record || !record->remove_filament) {
                zmod_direct_feed::Settings kept = record.value_or(current);
                kept.remove_filament = current.remove_filament;
                direct_feed_store_->save(kept);
            }
        }
        return send_bypass_write(zmod_direct_feed::enable_gcode(), true);
    }
    if (!has_ifs_vars_) {
        // No firmware bypass to switch: the mode is ours alone.
        std::lock_guard<std::mutex> lock(mutex_);
        external_mode_ = true;
        return AmsErrorHelper::success();
    }
    return send_bypass_write("_IFS_VARS external=1", true);
}

AmsError AmsBackendAd5xIfs::disable_bypass() {
    auto err = check_preconditions();
    if (!err.success())
        return err;
    if (auto printing = refuse_if_printing(/*paused_blocks=*/true); !printing.success()) {
        return printing;
    }
    bool direct_feed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        direct_feed = zmod_direct_feed_applies_locked();
    }

    spdlog::info("{} Disabling bypass (external) mode", backend_log_tag());
    if (direct_feed) {
        const auto saved = direct_feed_store_->load();
        // The record goes only once the firmware has taken the values back
        // (the completion runs on main); a failed write keeps it for the next
        // attempt, and the router puts Klipper's refusal on screen.
        std::function<void()> on_restored;
        if (saved) {
            on_restored = [this]() { direct_feed_store_->clear(); };
        }
        return send_bypass_write(zmod_direct_feed::restore_gcode(saved), false,
                                 std::move(on_restored));
    }
    if (!has_ifs_vars_) {
        std::lock_guard<std::mutex> lock(mutex_);
        external_mode_ = false;
        return AmsErrorHelper::success();
    }
    return send_bypass_write("_IFS_VARS external=0", false);
}

AmsError AmsBackendAd5xIfs::send_bypass_write(const std::string& gcode, bool target,
                                              std::function<void()> on_answered) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bypass_pending_ = target;
        bypass_write_answered_ = false;
    }
    // Both continuations run on main, behind the frames that came before them.
    AmsError sent = execute_gcode(
        gcode,
        [this, on_answered = std::move(on_answered)]() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                bypass_write_answered_ = true;
            }
            if (on_answered) {
                on_answered();
            }
        },
        [this](const MoonrakerError&) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                bypass_pending_.reset();
            }
            emit_event(EVENT_STATE_CHANGED);
        },
        /*silent=*/true);
    if (!sent.success()) {
        std::lock_guard<std::mutex> lock(mutex_);
        bypass_pending_.reset();
    }
    return sent;
}

std::string AmsBackendAd5xIfs::build_color_list_value() const {
    return build_ifs_list_value(/*colors=*/true);
}

std::string AmsBackendAd5xIfs::build_type_list_value() const {
    return build_ifs_list_value(/*colors=*/false);
}

std::string AmsBackendAd5xIfs::build_ifs_list_value(bool colors, int override_slot,
                                                    const std::string& override_value) const {
    // Shape is plugin-specific (#1247):
    //
    //   * bambufy: 4-entry, PORT-indexed. `_RUNOUT_HEAD` iterates `ifs.types`
    //     (4 entries) and indexes `ifs.colors[port-1]` — the port-indexed
    //     payload this builder produces for it.
    //   * lessWaste: 16-entry, TOOL-indexed. `variable_tools` maps tool->port
    //     (`[1,2,3,4,5,5,...]`) and `_RUNOUT_HEAD` scans ALL 16 tool slots
    //     comparing `ifs.colors[ifs.current_tool] == ifs.colors[index]` (plus
    //     type + the candidate's own port sensor) to find a backup lane. A
    //     4-entry port-indexed payload is a wholesale replacement
    //     (`_IFS_VARS` does SET_GCODE_VARIABLE + SAVE_VARIABLE), so one push
    //     truncates the arrays to 4 — after which the scan of tools 4..15
    //     reads out of range and no backup can ever match, and the runout
    //     falls through to a plain pause with an empty toolhead.
    //
    // `_IFS_VARS` passes the value straight to SET_GCODE_VARIABLE, which evals
    // it as a Python literal; both shapes ride that unchanged.
    //
    // Entries come from the firmware-truth arrays; an edit's push splices its
    // own value over its lane (the arrays still hold the printer's last
    // reading until the echo parse). override_slot < 0 reads arrays only, and
    // an EMPTY override_value is a value — a cleared material — so the slot
    // index alone discriminates.
    const auto port_entry = [&](int port) -> const std::string& {
        if (port - 1 == override_slot) {
            return override_value;
        }
        const auto i = static_cast<size_t>(port - 1);
        return colors ? colors_[i] : materials_[i];
    };
    std::string ss = "\"[";
    if (var_prefix_ != "less_waste") {
        for (int i = 0; i < kDefaultPorts; ++i) {
            if (i > 0)
                ss += ", ";
            ss += "'" + port_entry(i + 1) + "'";
        }
        ss += "]\"";
        return ss;
    }

    // Tool-indexed projection. Until the plugin's `<prefix>_tools` array has
    // been parsed, tool_map_ is all-UNMAPPED; lessWaste's own default mapping
    // there is identity (T0..T3 -> ports 1..4), so fall back to that rather
    // than overwrite a fresh plugin's defaults with 16 empty entries.
    bool any_mapped = false;
    for (int port : tool_map_) {
        if (valid_port(port)) {
            any_mapped = true;
            break;
        }
    }
    for (int t = 0; t < kToolMapSize; ++t) {
        if (t > 0)
            ss += ", ";
        int port = tool_map_[static_cast<size_t>(t)];
        if (!any_mapped) {
            port = (t < kDefaultPorts) ? t + 1 : kUnmappedPort;
        }
        if (valid_port(port)) {
            ss += "'" + port_entry(port) + "'";
        } else {
            // Unmapped tool: no lane, no colour. A candidate on an unmapped
            // tool can never pass lessWaste's port-sensor check, so the empty
            // entry is inert in `_RUNOUT_HEAD`'s comparisons.
            ss += "''";
        }
    }
    ss += "]\"";
    return ss;
}

std::string AmsBackendAd5xIfs::build_tool_map_value() const {
    // Integer list — no quotes around elements; the plugin writes "no port"
    // as kPluginUnmappedPort.
    // Example: "[1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5]"
    std::string ss = "\"[";
    for (int i = 0; i < kToolMapSize; ++i) {
        if (i > 0)
            ss += ", ";
        const int port = tool_map_[static_cast<size_t>(i)];
        ss +=
            std::to_string((port >= 1 && port <= kDefaultPorts) ? port : ad5x::kPluginUnmappedPort);
    }
    ss += "]\"";
    return ss;
}

AmsError AmsBackendAd5xIfs::write_ifs_var(const std::string& key, const std::string& value) {
    if (!api_) {
        return AmsErrorHelper::invalid_parameter("No API connection");
    }

    // Use _IFS_VARS macro to persist state — works for both lessWaste and bambufy.
    // The macro updates in-memory gcode variables AND writes SAVE_VARIABLE with the
    // correct prefix automatically.
    std::string gcode = "_IFS_VARS " + key + "=" + value;
    spdlog::debug("{} Writing IFS var: {} = {}", backend_log_tag(), key, value);
    return execute_gcode(gcode);
}

void AmsBackendAd5xIfs::dispatch_ifs_vars_repair() {
    // lessWaste-only by construction (only apply_save_variables_locked' lessWaste
    // branch stages it). Re-check the gate under the lock so a macro that went
    // missing between staging and dispatch (FIRMWARE_RESTART mid-frame) can't
    // get an _IFS_VARS write — the Unknown-command self-heal path relies on us
    // not prodding a dead macro.
    std::string colors_val, types_val;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_ifs_vars_) {
            return;
        }
        colors_val = build_color_list_value();
        types_val = build_type_list_value();
    }
    spdlog::info("{} Repairing truncated lessWaste colors/types arrays "
                 "(_IFS_VARS mirror, #1247)",
                 backend_log_tag());
    // No SHOW=0 suffix — lessWaste's _IFS_VARS has no SHOW param (bambufy-only).
    if (auto err = execute_gcode("_IFS_VARS colors=" + colors_val); !err.success()) {
        spdlog::warn("{} repair colors write failed: {}", backend_log_tag(), err.technical_msg);
    }
    if (auto err = execute_gcode("_IFS_VARS types=" + types_val); !err.success()) {
        spdlog::warn("{} repair types write failed: {}", backend_log_tag(), err.technical_msg);
    }
}

AmsError AmsBackendAd5xIfs::write_adventurer_json(int slot_index, const std::string& hex,
                                                  const std::string& material) {
    // Same-host fast path: write the file via direct filesystem access.
    // Avoids Moonraker's HTTP upload, which on AD5X stock-ZMOD does an
    // os.rename across mount points (/root/printer_data/tmp →
    // /usr/prog/config via symlink) and corrupts the file with EXDEV.
    // This exact failure mode leaves Klipper bricked at boot.
    if (!local_adventurer_json_path_.empty()) {
        return write_adventurer_json_local(slot_index, hex, material);
    }

    if (!api_) {
        return AmsErrorHelper::invalid_parameter("No API connection");
    }

    int port = slot_index + 1; // JSON uses 1-based slot numbering

    auto fields = ffm_fields_for_slot(hex, material);
    const std::string color_field = std::move(fields.color);
    const std::string type_field = std::move(fields.type);

    spdlog::info("{} Writing slot {} to Adventurer5M.json (native ZMOD)", backend_log_tag(), port);

    auto result = std::make_shared<AmsError>(AmsErrorHelper::success());
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto token = lifetime_.token();

    api_->transfers().download_file(
        "config", "Adventurer5M.json",
        [this, token, port, color_field, type_field, result, done](const std::string& content) {
            if (token.expired()) { // L081_OK: sync wait wrapper called from main; defer would
                                   // deadlock against caller
                *result =
                    AmsErrorHelper::command_failed("write_adventurer_json", "Connection lost");
                done->store(true);
                return;
            }

            json doc = json::parse(content, nullptr, false);
            if (doc.is_discarded()) {
                spdlog::warn("{} Failed to parse Adventurer5M.json for write", backend_log_tag());
                *result =
                    AmsErrorHelper::command_failed("write_adventurer_json", "JSON parse error");
                done->store(true);
                return;
            }

            if (!doc.contains("FFMInfo")) {
                doc["FFMInfo"] = json::object();
            }

            doc["FFMInfo"]["ffmColor" + std::to_string(port)] = color_field;
            doc["FFMInfo"]["ffmType" + std::to_string(port)] = type_field;

            // Serialize with indentation to match zmod's format
            std::string updated = helix::json_util::safe_dump(doc, 4);

            api_->transfers().upload_file(
                "config", "Adventurer5M.json", updated,
                [this, done, port]() {
                    spdlog::info("{} Wrote slot {} to Adventurer5M.json", backend_log_tag(), port);
                    done->store(true);
                },
                [this, result, done, port](const MoonrakerError& err) {
                    spdlog::warn("{} Failed to upload Adventurer5M.json for slot {}: {}",
                                 backend_log_tag(), port, err.message);
                    *result = AmsErrorHelper::command_failed("write_adventurer_json", err.message);
                    done->store(true);
                });
        },
        [this, result, done](const MoonrakerError& err) {
            spdlog::warn("{} Failed to download Adventurer5M.json for write: {}", backend_log_tag(),
                         err.message);
            *result = AmsErrorHelper::command_failed("write_adventurer_json", err.message);
            done->store(true);
        });

    // Wait for async operation to complete (this is called from a sync API)
    // The existing write_ifs_var / execute_gcode also blocks, so this is consistent.
    for (int i = 0; i < 100 && !done->load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (!done->load()) {
        return AmsErrorHelper::command_failed("write_adventurer_json",
                                              "Timeout writing Adventurer5M.json");
    }

    return *result;
}

AmsError AmsBackendAd5xIfs::write_adventurer_json_local(int slot_index, const std::string& hex,
                                                        const std::string& material) {
    if (local_adventurer_json_path_.empty()) {
        return AmsErrorHelper::command_failed("write_adventurer_json_local",
                                              "Local path not resolved");
    }

    int port = slot_index + 1;

    auto fields = ffm_fields_for_slot(hex, material);
    const std::string color_field = std::move(fields.color);
    const std::string type_field = std::move(fields.type);

    // Read-modify-write. An empty / unparseable existing file is treated as
    // "fresh start with empty FFMInfo" so we auto-repair the bricked-printer
    // case (corrupted Adventurer5M.json from a prior EXDEV upload — the very
    // failure mode this code path exists to fix).
    json doc;
    {
        const std::string content =
            helix::text_io::read_file(local_adventurer_json_path_).value_or("");
        if (content.empty()) {
            doc = json::object();
        } else {
            doc = json::parse(content, nullptr, false);
            if (doc.is_discarded()) {
                spdlog::warn("{} Adventurer5M.json at {} is unparseable; rewriting from scratch",
                             backend_log_tag(), local_adventurer_json_path_);
                doc = json::object();
            }
        }
    }

    if (!helix::json_util::find_object(doc, "FFMInfo")) {
        doc["FFMInfo"] = json::object();
    }
    doc["FFMInfo"]["ffmColor" + std::to_string(port)] = color_field;
    doc["FFMInfo"]["ffmType" + std::to_string(port)] = type_field;

    const std::string updated = helix::json_util::safe_dump(doc, 4);

    // Atomic write: stage to <path>.tmp in the same directory, then rename().
    // POSIX rename() is atomic when src+dst are on the same filesystem — that's
    // guaranteed here because both live in the same directory. Critically, we
    // do NOT cross filesystems the way Moonraker's upload does.
    if (!helix::text_io::write_file_atomic(local_adventurer_json_path_, updated)) {
        return AmsErrorHelper::command_failed("write_adventurer_json_local",
                                              std::string("write failed: ") + std::strerror(errno));
    }

    spdlog::info("{} Wrote slot {} to Adventurer5M.json (direct fs path: {})", backend_log_tag(),
                 port, local_adventurer_json_path_);
    return AmsErrorHelper::success();
}

void AmsBackendAd5xIfs::detect_local_adventurer_json_path() {
    // Only meaningful when Moonraker runs on the same host — otherwise
    // /usr/prog/config/ is on a remote filesystem we can't touch.
    std::string moonraker_host;
    helix::Config* cfg = helix::Config::get_instance();
    moonraker_host = cfg->get<std::string>(cfg->df() + "moonraker_host", "localhost");

    if (!helix::is_moonraker_on_same_host(moonraker_host)) {
        spdlog::debug("{} Moonraker is remote ({}); leaving Adventurer5M.json on upload path",
                      backend_log_tag(), moonraker_host);
        return;
    }

    // Candidate paths in priority order. /usr/prog/config is the AD5X stock-ZMOD
    // canonical install. /opt/config/Adventurer5M.json is where ZMOD-on-ForgeX
    // stages it. Both are the EXDEV-prone destinations on AD5X stock — that's
    // the entire reason we want direct write.
    static constexpr std::array<const char*, 2> candidates = {
        "/usr/prog/config/Adventurer5M.json",
        "/opt/config/Adventurer5M.json",
    };

    for (const auto* candidate : candidates) {
        if (!hfs::exists(candidate)) {
            continue;
        }
        // Must be a regular file (or a symlink resolving to one) and writable.
        if (!hfs::is_regular_file(candidate)) {
            continue;
        }
        if (::access(candidate, W_OK) != 0) {
            spdlog::debug("{} {} exists but is not writable (errno={}); skipping",
                          backend_log_tag(), candidate, errno);
            continue;
        }
        local_adventurer_json_path_ = candidate;
        spdlog::info("{} Resolved Adventurer5M.json local path: {} "
                     "(bypasses Moonraker upload to avoid EXDEV on /usr/prog/config symlink)",
                     backend_log_tag(), candidate);
        return;
    }

    spdlog::debug("{} No local Adventurer5M.json candidate found; staying on Moonraker upload path",
                  backend_log_tag());
}

void AmsBackendAd5xIfs::fetch_user_cfg_materials() {
    if (!api_)
        return;

    auto token = lifetime_.token();
    api_->transfers().download_file(
        "config", "mod_data/user.cfg",
        [this, token](const std::string& content) {
            // BG THREAD: the parse is pure, no this access.
            auto names = ad5x::parse_user_cfg_filament_types(content);
            if (names.empty()) {
                spdlog::debug("[AMS AD5X-IFS] user.cfg parsed: no [zmod_ifs] filament_* "
                              "entries");
                return;
            }

            // MAIN THREAD: merge into custom_material_types_ under member mutex.
            token.defer("Ad5xIfsBackend::user_cfg_apply",
                        [this, names = std::move(names)]() mutable {
                            // Append new names, preserving existing
                            // bambufy_custom_types order and de-duplicating
                            // case-insensitively.
                            auto lower = [](const std::string& s) {
                                std::string out = s;
                                out = helix::text_io::to_lower(out);
                                return out;
                            };
                            size_t total;
                            {
                                std::lock_guard<std::mutex> lock(custom_types_mutex_);
                                for (const auto& n : names) {
                                    std::string n_lc = lower(n);
                                    bool exists = false;
                                    for (const auto& existing : custom_material_types_) {
                                        if (lower(existing) == n_lc) {
                                            exists = true;
                                            break;
                                        }
                                    }
                                    if (!exists) {
                                        custom_material_types_.push_back(n);
                                    }
                                }
                                total = custom_material_types_.size();
                            }
                            spdlog::info("{} user.cfg: loaded {} user-defined filament type(s); "
                                         "total custom types {}",
                                         backend_log_tag(), names.size(), total);
                        });
        },
        [token](const MoonrakerError& err) {
            // BG THREAD: log only — no member access required, so no defer.
            // (token captured to keep the lambda's call signature consistent
            // with other download_file error paths.)
            (void)token;
            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
                spdlog::debug("[AMS AD5X-IFS] user.cfg not present (404) — no user-defined "
                              "types to merge");
            } else {
                spdlog::debug("[AMS AD5X-IFS] user.cfg fetch failed: {}", err.message);
            }
        });
}

void AmsBackendAd5xIfs::read_adventurer_json() {
    if (!api_)
        return;

    auto token = lifetime_.token();
    api_->transfers().download_file(
        "config", "Adventurer5M.json",
        [this, token](const std::string& content) {
            // BG THREAD: log size from local-only data (tag string is constexpr).
            // At trace level (#981): this fires on every ~5s poll.
            spdlog::trace("[AMS AD5X-IFS] Downloaded Adventurer5M.json ({} bytes)", content.size());
            // MAIN THREAD: note_json_content takes mutex_ and parse_adventurer_json
            // mutates extensive member state.
            token.defer("Ad5xIfsBackend::read_json_apply", [this, content]() mutable {
                // Baseline the poll cache so the next periodic poll
                // doesn't see this content as "changed" and
                // double-fire GET_ZCOLOR.
                (void)note_json_content(content);
                parse_adventurer_json(content);
            });
        },
        [this, token](const MoonrakerError& err) {
            // BG THREAD: log error from local-only data; defer the atomic
            // store + 404 logging as it touches a member atomic.
            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
                token.defer("Ad5xIfsBackend::read_json_404", [this]() {
                    json_poll_supported_.store(false);
                    spdlog::info("{} Adventurer5M.json not found — not a native ZMOD AD5X",
                                 backend_log_tag());
                });
            } else {
                spdlog::warn("[AMS AD5X-IFS] Failed to download Adventurer5M.json: {}",
                             err.message);
            }
        });
}

void AmsBackendAd5xIfs::fetch_filament_json() {
    if (!api_ || !filament_json_supported_.load())
        return;

    auto token = lifetime_.token();
    api_->transfers().download_file(
        "config", "mod_data/filament.json",
        [this, token](const std::string& content) {
            // BG THREAD: no member access here — parse_filament_json takes
            // mutex_ and mutates the cache, so defer it to the main thread.
            spdlog::trace("[AMS AD5X-IFS] Downloaded filament.json ({} bytes)", content.size());
            token.defer("Ad5xIfsBackend::filament_json_apply",
                        [this, content]() mutable { parse_filament_json(content); });
        },
        [this, token](const MoonrakerError& err) {
            // BG THREAD: defer the atomic store + 404 logging (touches a member
            // atomic). filament.json is zmod-specific; absence is expected on
            // non-zmod printers and must not retry.
            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
                token.defer("Ad5xIfsBackend::filament_json_404", [this]() {
                    filament_json_supported_.store(false);
                    spdlog::info("{} filament.json not found — using default eject LEN/SPEED",
                                 backend_log_tag());
                });
            } else {
                spdlog::debug("[AMS AD5X-IFS] filament.json fetch failed: {}", err.message);
            }
        });
}

void AmsBackendAd5xIfs::parse_filament_json(const std::string& content) {
    auto table = ad5x::parse_filament_json(content);
    if (!table) {
        spdlog::warn("[AMS AD5X-IFS] filament.json is not a JSON object — ignoring");
        return;
    }
    const auto [default_len, default_speed] = table->default_params;

    size_t cached_count;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        filament_eject_default_ = table->default_params;
        filament_eject_params_ = std::move(table->materials);
        cached_count = filament_eject_params_.size();
    }
    spdlog::info("{} filament.json: cached eject LEN/SPEED for {} material(s); default {}/{}",
                 backend_log_tag(), cached_count, default_len, default_speed);
}

bool AmsBackendAd5xIfs::note_json_content(const std::string& content) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (content == last_json_content_) {
        return false;
    }
    last_json_content_ = content;
    return true;
}

bool AmsBackendAd5xIfs::apply_json_content(const std::string& content, const char* reason) {
    if (!note_json_content(content)) {
        spdlog::trace("{} Adventurer5M.json unchanged ({} bytes, {}), skipping GET_ZCOLOR",
                      backend_log_tag(), content.size(), reason);
        return false;
    }
    spdlog::debug("{} Adventurer5M.json changed ({} bytes, {}), parsing + scheduling GET_ZCOLOR",
                  backend_log_tag(), content.size(), reason);
    parse_adventurer_json(content);
    schedule_zcolor_query(reason);
    return true;
}

void AmsBackendAd5xIfs::poll_adventurer_json() {
    // Standalone module: ifs_materials re-reads Adventurer5M.json when its
    // mtime changes and pushes the diff by subscription, so the loopback HTTP
    // poll buys nothing on a 2-core board that is also feeding the MCU step
    // queue. Standing down is possible here (#1344) because the module also
    // carries the seated lane
    // (ifs_loaded); zmod's objects have no equivalent for FFMInfo.channel.
    if (ifs_module_live_.load())
        return;
    if (!api_ || !json_poll_supported_.load())
        return;
    if (json_poll_in_flight_.exchange(true)) {
        return; // Previous poll still running — coalesce.
    }

    auto token = lifetime_.token();
    auto on_content = [this, token](const std::string& content) {
        // MAIN THREAD: clear in-flight gate AND apply the parse together
        // so we never touch member state on the bg thread. The gate may
        // stay "true" for one extra UpdateQueue tick — harmless coalescing.
        token.defer("Ad5xIfsBackend::poll_json_apply", [this, content]() mutable {
            json_poll_in_flight_.store(false);
            apply_json_content(content, "json_poll");
        });
    };
    auto on_error = [this, token](const MoonrakerError& err) {
        // MAIN THREAD: clearing the gate + atomic + log lives in the defer
        // so no member access happens on the bg thread.
        if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
            token.defer("Ad5xIfsBackend::poll_json_404", [this]() {
                json_poll_in_flight_.store(false);
                json_poll_supported_.store(false);
                spdlog::info("{} Adventurer5M.json poll: file not found, disabling poll",
                             backend_log_tag());
            });
        } else {
            token.defer("Ad5xIfsBackend::poll_json_err", [this, msg = err.message]() {
                json_poll_in_flight_.store(false);
                spdlog::debug("{} Adventurer5M.json poll failed (will retry): {}",
                              backend_log_tag(), msg);
            });
        }
    };

#if defined(ESP_PLATFORM)
    // The backend runs on ESP32 only with CONFIG_HELIX_AMS_HTTP_POLL_BACKENDS.
    // There download_file() is a hard stub (the HTTP lane only supports
    // bounded fetches — see esp_rest_api.cpp). Adventurer5M.json is a small
    // generated config; kAdventurerJsonPollCapBytes is generous enough a real
    // file rarely hits it, and download_file_partial fails loud on an
    // over-cap response rather than silently truncating (see
    // esp_http_lane.cpp) — same graceful degrade as any other poll failure
    // handled by on_error above.
    static constexpr size_t kAdventurerJsonPollCapBytes = 32 * 1024;
    api_->transfers().download_file_partial("config", "Adventurer5M.json",
                                            kAdventurerJsonPollCapBytes, on_content, on_error);
#else
    api_->transfers().download_file("config", "Adventurer5M.json", on_content, on_error);
#endif
}

bool AmsBackendAd5xIfs::on_gcode_response_line(const std::string& line) {
    // Lines arriving while our own GET_ZCOLOR is in flight belong to that
    // response — buffer them and DO NOT treat as external triggers. zmod's
    // GET_ZCOLOR macro body itself echoes RUN_ZCOLOR/CHANGE_ZCOLOR tokens;
    // without this guard the listener self-feeds another schedule_zcolor_query
    // on every response, producing a 2-4 Hz spam loop on the gcode console.
    if (zcolor_query_active_.load()) {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        zcolor_response_buffer_.push_back(line);
        return true;
    }

    // Phase-tracker corroboration (SECONDARY — never load-bearing). The
    // firmware emits exact phase markers we parse for the heat target and the
    // op direction *early*, before the extruder/sensor signals confirm them.
    // The temp+sensor path alone drives the full sequence; these strings only
    // refine the target number and disambiguate direction. English wording
    // varies across forks, so a miss is harmless.
    //
    // NOTE: register_zcolor_listener()'s bg-side pre-filter must admit these
    // tokens too (keep in sync — see the comment block there).
    bool phase_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_tracker_.active) {
            static const helix::Regex heat_re(R"(Heating the nozzle to\s+(\d+))");
            helix::RegexMatch m;
            if (helix::regex_search(line, m, heat_re)) {
                int degrees = std::atoi(m[1].str().c_str());
                if (degrees > 0) {
                    set_phase_heat_target_locked(helix::temperature_rules::degrees_to_deci(degrees),
                                                 last_extruder_temp_deci_);
                    spdlog::debug("{} Phase: RESPOND heat target {}°C", backend_log_tag(), degrees);
                    phase_changed = apply_phase_action_locked();
                }
            } else if (line.find("Unloading filament") != std::string::npos) {
                phase_tracker_.is_unload = true;
                phase_changed = apply_phase_action_locked();
            } else if (line.find("Loading filament") != std::string::npos) {
                phase_tracker_.is_unload = false;
                phase_changed = apply_phase_action_locked();
            }
        }
    }
    // Lock released — publish the synthesized phase transition so the UI's
    // ams_action subject + step tracker advance immediately (lock contract:
    // emit_event must run with mutex_ NOT held).
    if (phase_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // External-unload presence resurrection. When the user unloads (or loads)
    // a lane via zmod's OWN color macro (AD5X LCD / Mainsail), the console
    // stream carries NO RUN_ZCOLOR / CHANGE_ZCOLOR token, so the branch below
    // never fires and the emptied lane keeps showing loaded. zmod's
    // _SET_EXTRUDER_SLOT (zmod_color.py cmd_SET_EXTRUDER_SLOT) emits a bare
    //     Extruder: <N>
    // via respond_raw at the channel-commit step near the END of the
    // operation — the captured live sequence ends with
    // "Extruder: 3" / "Setting active filament T99" / "Enable IFS". We key off
    // that line to schedule one GET_ZCOLOR refresh so the now-empty lane
    // updates.
    //
    // Why THIS token and not the others in the sequence:
    //   - "Setting active filament T", "Enable IFS", "Filament ABSENT in
    //     extruder" are all LOCALIZED by zmod (ru: "Включаю IFS", "Указываю
    //     активный пруток T", "Пруток ОТСУСТВУЕТ в экструдере") — a ru user
    //     would never hit them.
    //   - "Extruder: <N>" is an un-localized f-string and is the channel-commit
    //     marker, so it doubles as a clean terminal signal.
    //   - The literal IN_ZCOLOR token only appears in the dialog button
    //     DEFINITION echo ("action:prompt_button Unload|IN_ZCOLOR ...") at
    //     prompt-render time, NOT when the unload runs — watching it would
    //     false-fire on dialog-open and still miss the real unload.
    //
    // The match is STRICT — bare "Extruder: <int>" only. Both the GET_ZCOLOR
    // SILENT header ("Extruder: ... | IFS: True") and the interactive prompt
    // ("action:prompt_text Extruder: ... | IFS:") carry a " | IFS:" suffix, and
    // per-slot rows look like "3: PLA/HEX"; none match the bare form. Combined
    // with the zcolor_query_active_ early-return guard above (which buffers our
    // own in-flight query echoes), this keeps the self-feedback spam
    // loop closed: GET_ZCOLOR never emits a bare "Extruder: N", so a re-read
    // can't re-trigger itself.
    //
    // Self-trigger note: HelixScreen's own SET_EXTRUDER_SLOT (set_active_tool)
    // also produces a bare "Extruder: N". Re-reading after a Helix-initiated
    // tool change is harmless and desirable (fresh state); schedule_zcolor_query
    // is debounced + idempotent, so it collapses to one query either way.
    static const helix::Regex extruder_commit_re(R"(^\s*(?://\s*)?Extruder:\s*\d+\s*$)");
    if (helix::regex_search(line, extruder_commit_re)) {
        spdlog::debug("{} Detected external channel commit ('{}') in gcode stream — "
                      "scheduling GET_ZCOLOR to resurrect presence",
                      backend_log_tag(), line);
        schedule_zcolor_query("external_extruder_commit");
        return false;
    }

    // NOTE: register_zcolor_listener() has a bg-side pre-filter that drops
    // every line not containing one of these tokens (and not buffering for
    // an active query). If you add a new trigger here, update that filter
    // too — otherwise the new token will be silently dropped before it
    // reaches this function on heavy-print response streams.
    if (line.find("RUN_ZCOLOR") != std::string::npos ||
        line.find("CHANGE_ZCOLOR") != std::string::npos) {
        // Menu-definition echo vs. executed command (#1065).
        // zmod renders every COLOR dialog by echoing its buttons down the
        // console as `// action:prompt_button <label>|<gcode>|<hex>`, or in the
        // older form `<label>|<gcode>|<style>|<hex>`.
        // Those payloads are the menu's OFFER LIST, not a record of anything
        // the firmware did — the "Select color" grid alone carries 24 distinct
        // CHANGE_ZCOLOR candidates. Running them through the extractor below
        // applies all 24 in sequence, so the slot ends up on the LAST swatch
        // (#161616) and the last material in the whitelist (PETG-CF) until the
        // confirming GET_ZCOLOR corrects it ~1s later: a visible flicker,
        // a false external-edit delta, and a lane_data write per
        // phantom apply (25 server.database.post_item requests queued in 300ms
        // on a 473MB MIPS AD5X). 87 echoed buttons produced 162 phantom applies
        // in a two-minute session.
        //
        // A real edit — the AD5X LCD, Mainsail, zmod's own macro, or the native
        // screen's RESPOND MSG="…" re-echo — never carries the action:prompt_
        // prefix, so the synchronous extraction is untouched.
        if (line.find("action:prompt_") != std::string::npos) {
            // One shape IS load-bearing: the root menu's per-slot rows are a
            // four-slot firmware snapshot, and the freshest one in the stream.
            apply_color_menu_slot_row(line);
            ++menu_render_burst_count_;
            schedule_json_reread();
            schedule_zcolor_query("color_menu_render");
            return false;
        }

        // A CHANGE_ZCOLOR in the gcode stream is always a DELIBERATE external
        // edit: HelixScreen persists colors by writing Adventurer5M.json directly
        // and never emits CHANGE_ZCOLOR, so this command can only originate from
        // the AD5X LCD, Mainsail, or zmod's COLOR/material macro. The firmware
        // holds colour and type, so the edit is the lane's new truth (#981): it
        // lands in colors_/materials_ below and the record follows it.
        //
        // TYPE=/HEX= extraction (#1065): the
        // CHANGE_ZCOLOR token carries the user's intent at emission time:
        //   CHANGE_ZCOLOR SLOT=N [TYPE=<material>] [HEX=<rgb>]
        // Both parameters are OPTIONAL — zmod's "Change color" menu button omits
        // HEX= (keeps current color, sets TYPE) and vice versa. The follow-up
        // GET_ZCOLOR SILENT=1 query is otherwise the only path to refresh
        // colors_/materials_, but it queues on Klipper's serial gcode line
        // behind any running IFS op (INSERT_PRUTOK_IFS, IFS_F11 eject, even
        // unrelated long macros) and can take 1-3 minutes to return — or hit
        // the 60s RPC timeout and miss entirely. A user reads that lag as
        // "Failed to update material type".
        // Extracting TYPE=/HEX= directly from the gcode makes the refresh
        // synchronous and lets GET_ZCOLOR degrade to a confirming no-op.
        if (line.find("CHANGE_ZCOLOR") != std::string::npos) {
            static const helix::Regex slot_re(R"(SLOT=(\d+))");
            // Match TYPE= up to the next whitespace, a '|', or end of string.
            // zmod's stock whitelist is single-token (PLA, PLA-CF, PETG, PETG-CF,
            // SILK, ABS, TPU), and custom [zmod_ifs] filament_<NAME> entries are
            // single-word by construction. No quoted/multiword form exists.
            //
            // The '|' stop is load-bearing: zmod's prompt-render macro echoes the
            // per-slot buttons as RESPOND action:prompt_button lines whose payload
            // is `label|gcode|color|hex`, e.g.
            //   action:prompt_button Change color|CHANGE_ZCOLOR SLOT=4 TYPE=SILK|primary|F72224
            // Those lines contain the CHANGE_ZCOLOR substring, so they reach this
            // extractor, and a greedy `TYPE=(\S+)` captures `SILK|primary|F72224`,
            // poisoning materials_/last_firmware_material_ with the button
            // descriptor. The later clean GET_ZCOLOR read then sees a
            // `SILK|primary|F72224 -> SILK` delta and fires a spurious
            // sync_override_to_firmware_locked that pins a stale color into a
            // fresh auto-mirror override (#1065).
            // HEX= is already `{6}`-bounded so it stops at the '|' on its own.
            static const helix::Regex type_re(R"(TYPE=([^\s|]+))");
            // HEX= is exactly 6 hex digits in zmod output. Tolerate lowercase
            // (Mainsail console typing) — canonicalized to upper below.
            static const helix::Regex hex_re(R"(HEX=([0-9A-Fa-f]{6}))");
            helix::RegexMatch m;
            if (helix::regex_search(line, m, slot_re)) {
                // zmod SLOT is 1-based; overrides_ is 0-based.
                int slot0 = std::atoi(m[1].str().c_str()) - 1;

                // Extract optional TYPE= / HEX= payloads BEFORE taking the lock
                // (regex_search is the expensive part; do it once on the local
                // line string). empty optional == "not present in this gcode".
                std::optional<std::string> parsed_type;
                helix::RegexMatch tm;
                if (helix::regex_search(line, tm, type_re) &&
                    !helix::zmod_color::is_unset_type(tm[1].str())) {
                    parsed_type = tm[1].str();
                }
                std::optional<std::string> parsed_hex;
                helix::RegexMatch hm;
                if (helix::regex_search(line, hm, hex_re)) {
                    parsed_hex = hm[1].str();
                    // Canonicalize to upper-case so the follow-up GET_ZCOLOR
                    // response (which parse_zcolor_silent also receives as
                    // upper-case) compares equal — avoiding a spurious
                    // "color changed" re-sync when the query finally returns.
                    for (auto& c : *parsed_hex) {
                        c = static_cast<char>(toupper(c));
                    }
                }

                const bool slot_valid = valid_slot(slot0);
                const bool has_params = parsed_type.has_value() || parsed_hex.has_value();

                bool mutated = false;
                if (slot_valid) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (has_params) {
                        // Apply the user's intent directly to the firmware-truth
                        // arrays. Baselines MUST advance too, so the next
                        // check_external_*_change observation (e.g. from a
                        // GET_ZCOLOR response or a parse_adventurer_json poll)
                        // compares equal and doesn't fire a redundant
                        // sync_override_to_firmware_locked round-trip.
                        const auto idx = static_cast<size_t>(slot0);
                        if (parsed_type) {
                            materials_[idx] = *parsed_type;
                            last_firmware_material_[slot0] = *parsed_type;
                            spdlog::info("{} External CHANGE_ZCOLOR applied TYPE='{}' to slot {} "
                                         "(#1065 gcode-path extraction)",
                                         backend_log_tag(), *parsed_type, slot0);
                            mutated = true;
                        }
                        if (parsed_hex) {
                            colors_[idx] = *parsed_hex;
                            // Don't advance the baseline on the off-chance the
                            // parse failed — the next GET_ZCOLOR poll will
                            // recover.
                            const auto color_value =
                                helix::text_io::parse_leading<unsigned long>(*parsed_hex, 16);
                            if (color_value) {
                                last_firmware_color_[slot0] = static_cast<uint32_t>(*color_value);
                                spdlog::info(
                                    "{} External CHANGE_ZCOLOR applied HEX='{}' to slot {} "
                                    "(#1065 gcode-path extraction)",
                                    backend_log_tag(), *parsed_hex, slot0);
                                mutated = true;
                            }
                        }
                        // The baselines moved above, so no later reading
                        // syncs the record: copy the edit into it here. Only a
                        // record that ALREADY exists: zmod floods the stream
                        // with echoed CHANGE_ZCOLOR button-definition lines on
                        // every prompt render, and creating a record on each
                        // would fabricate lane_data for slots nobody edited.
                        // Skip when no real firmware color baseline exists yet,
                        // so we don't pin black (0x000000) onto the record.
                        if (mutated) {
                            auto ovr_it = overrides_.find(slot0);
                            auto color_it = last_firmware_color_.find(slot0);
                            if (ovr_it != overrides_.end() &&
                                color_it != last_firmware_color_.end()) {
                                sync_override_to_firmware_locked(slot0, color_it->second,
                                                                 materials_[idx]);
                            }
                        }
                    }

                    if (mutated) {
                        update_slot_from_state(slot0);
                    }
                }
                if (mutated) {
                    emit_event(kEventSlotChanged, std::to_string(slot0));
                }
            }
        }
        // Count the detection rather than logging per line — zmod re-emits
        // CHANGE_ZCOLOR on every edit, so one user action floods the stream with
        // trigger lines (24 in a 3s window). schedule_*()
        // already coalesce the actual work; reread_apply logs a single
        // consolidated line carrying this count when the debounced re-read fires.
        ++external_change_burst_count_;
        schedule_json_reread();
        schedule_zcolor_query("external_change_zcolor");
        return false;
    }

    // Self-heal: Klipper/Kalico answer unrecognised commands with
    // `// Unknown command:"X"` (via gcode.cmd_default → respond_info). If
    // our own _IFS_VARS mirror writes come back rejected, the
    // lessWaste/bambufy macro isn't actually loaded even though
    // has_ifs_vars_ said it was — demote and latch missing so the rest of
    // the session takes the native-ZMOD path and stops echoing rejected
    // gcodes on every Adventurer5M.json poll.
    if (line.find("Unknown command:\"_IFS_VARS\"") != std::string::npos) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (has_ifs_vars_ || !ifs_macro_confirmed_missing_) {
            spdlog::warn("{} Klipper rejected _IFS_VARS as unknown command — "
                         "disabling has_ifs_vars_ for the session "
                         "(plugin macro not loaded)",
                         backend_log_tag());
            demote_ifs_vars_locked();
            ifs_macro_confirmed_missing_ = true;
        }
        return false;
    }
    return false;
}

bool AmsBackendAd5xIfs::apply_color_menu_slot_row(const std::string& line) {
    // Shape (zmod _ZCOLOR_MENU render, one per slot):
    //   // action:prompt_button 1: SILK|RUN_ZCOLOR SLOT=1 HEX=F330F9 TYPE=SILK|primary|F330F9
    // The `<n>: ` label prefix is what separates a slot row from the action
    // submenu's buttons (Load|IN_ZCOLOR …, Change color|CHANGE_ZCOLOR …), and
    // RUN_ZCOLOR is display-only — it never mutates firmware state, so a row
    // can be read as a snapshot with no risk of confusing it for a command.
    static const helix::Regex slot_row_re(
        R"(action:prompt_button\s+(\d+)\s*:[^|]*\|\s*RUN_ZCOLOR\b)");
    helix::RegexMatch rm;
    if (!helix::regex_search(line, rm, slot_row_re))
        return false;

    // Same token grammar as the CHANGE_ZCOLOR extractor: TYPE stops at the '|'
    // that begins the button's style/hex suffix, HEX is 6 digits.
    static const helix::Regex slot_re(R"(SLOT=(\d+))");
    static const helix::Regex type_re(R"(TYPE=([^\s|]+))");
    static const helix::Regex hex_re(R"(HEX=([0-9A-Fa-f]{6}))");
    helix::RegexMatch sm;
    if (!helix::regex_search(line, sm, slot_re))
        return false;
    // The label index and SLOT= must agree, or this isn't the row we think it
    // is (a localized or restyled menu, a future zmod layout). Bail rather than
    // write firmware-truth arrays from a line we don't actually understand.
    if (rm[1].str() != sm[1].str())
        return false;

    const int slot0 = std::atoi(sm[1].str().c_str()) - 1; // zmod SLOT is 1-based
    if (!valid_slot(slot0))
        return false;

    helix::RegexMatch tm;
    helix::RegexMatch hm;
    // TYPE=? names no material, so the row carries no type reading.
    const bool has_type =
        helix::regex_search(line, tm, type_re) && !helix::zmod_color::is_unset_type(tm[1].str());
    const bool has_hex = helix::regex_search(line, hm, hex_re);
    if (!has_type && !has_hex)
        return false;

    std::string hex;
    if (has_hex) {
        hex = hm[1].str();
        for (auto& c : hex) {
            c = static_cast<char>(toupper(c));
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto idx = static_cast<size_t>(slot0);
        const bool same =
            (!has_type || materials_[idx] == tm[1].str()) && (!has_hex || colors_[idx] == hex);
        if (same)
            return false; // Nothing moved — the common case on a re-render.

        if (has_type)
            materials_[idx] = tm[1].str();
        if (has_hex)
            colors_[idx] = hex;

        spdlog::info("{} Slot {} refreshed from COLOR-menu row (material='{}' color='{}')",
                     backend_log_tag(), slot0, materials_[idx], colors_[idx]);

        // Deliberately does NOT pre-advance last_firmware_* the way the
        // CHANGE_ZCOLOR path does: this is a firmware READING, so it must flow
        // through check_external_*_change exactly as a GET_ZCOLOR response
        // would, refreshing the lane_data record. It is the same data the
        // debounced query returns, only ~500ms sooner.
        update_slot_from_state(slot0);
    }
    emit_event(kEventSlotChanged, std::to_string(slot0));
    return true;
}

void AmsBackendAd5xIfs::register_zcolor_listener() {
    if (!client_)
        return;

    static const std::string handler_name = "ifs_zcolor_watcher";
    auto token = lifetime_.token();

    client_->register_method_callback(
        "notify_gcode_response", handler_name, [this, token](const json& msg) {
            // BG THREAD: extract the line from the JSON envelope into a local;
            // no `this` access here.
            std::string line;
            if (const std::string* first = helix::first_gcode_response_param(msg)) {
                line = *first;
            } else if (msg.is_array() && !msg.empty() && msg[0].is_string()) {
                line = msg[0].get<std::string>();
            } else {
                return;
            }

            // BG-side pre-filter (queue-pressure economy): notify_gcode_response
            // fires for EVERY gcode console line — hundreds/sec on a busy print
            // with macros echoing. on_gcode_response_line only acts in two
            // cases: (a) `zcolor_query_active_` is set, in which case the line
            // is buffered as part of a GET_ZCOLOR SILENT=1 response, or (b) the
            // line contains the RUN_ZCOLOR / CHANGE_ZCOLOR token that signals
            // an externally-driven color change. Every other line is dropped on
            // the main thread. Move that filter to bg so non-matching lines
            // never hit the UpdateQueue.
            //
            // Race analysis: zcolor_query_active_ is std::atomic<bool>, set via
            // exchange(true) BEFORE api_->execute_gcode("GET_ZCOLOR SILENT=1")
            // is called (see query_zcolor_silent). Klipper guarantees gcode-
            // response ordering, so any response line emitted by the GET_ZCOLOR
            // macro body necessarily arrives on the WS thread AFTER the bg load
            // sees zcolor_query_active_ == true. Lines emitted before the macro
            // started can't be query-response lines and are correctly dropped
            // (matches main-thread behaviour: load() would also be false there
            // because the deferred lambda preserves arrival order via the
            // FIFO UpdateQueue).
            const bool query_active = zcolor_query_active_.load(std::memory_order_acquire);
            const bool is_zcolor_token = (line.find("RUN_ZCOLOR") != std::string::npos ||
                                          line.find("CHANGE_ZCOLOR") != std::string::npos);
            // External-unload presence resurrection: zmod's _SET_EXTRUDER_SLOT
            // emits a bare "Extruder: <N>" at the channel-commit step (no
            // RUN_ZCOLOR/CHANGE_ZCOLOR in the stream). Cheap substring admit
            // here; on_gcode_response_line applies the STRICT bare-form regex
            // so SILENT-response "Extruder: ... | IFS:" headers and per-slot
            // rows don't actually schedule. Keep this admit in sync with the
            // extruder_commit_re branch in on_gcode_response_line.
            const bool is_extruder_commit = (line.find("Extruder:") != std::string::npos);
            // Self-heal: if our _IFS_VARS mirror writes come back as
            // "Unknown command", the lessWaste/bambufy macro isn't actually
            // loaded — demote has_ifs_vars_ so we stop spamming the console.
            // The substring match (no leading `// `) handles both Klipper's
            // and Kalico's response framing.
            const bool is_unknown_ifs_vars =
                (line.find("Unknown command:\"_IFS_VARS\"") != std::string::npos);
            // Phase-tracker corroboration tokens (target temp + op direction).
            // String .find() on the LOCAL line only — no member access on the
            // bg thread. Must mirror the parse triggers in
            // on_gcode_response_line.
            const bool is_phase_token = (line.find("Heating the nozzle to") != std::string::npos ||
                                         line.find("Unloading filament") != std::string::npos ||
                                         line.find("Loading filament") != std::string::npos);
            if (!query_active && !is_zcolor_token && !is_unknown_ifs_vars && !is_phase_token &&
                !is_extruder_commit) {
                return;
            }

            // MAIN THREAD: on_gcode_response_line touches several member fields
            // (zcolor_query_active_, zcolor_buffer_mutex_, schedule_*).
            token.defer("Ad5xIfsBackend::zcolor_listener_apply",
                        [this, line = std::move(line)]() mutable { on_gcode_response_line(line); });
        });
}

void AmsBackendAd5xIfs::register_klippy_ready_listener() {
    if (!client_)
        return;

    // notify_klippy_ready fires on every klippy startup->ready transition (cold
    // boot once klippy finishes initialising, and after FIRMWARE_RESTART). This
    // is the point at which zmod has actually come online and GET_ZCOLOR
    // SILENT=1 can return per-slot state.
    static const std::string handler_name = "ifs_klippy_ready_watcher";
    auto token = lifetime_.token();

    client_->register_method_callback(
        "notify_klippy_ready", handler_name, [this, token](const json& /*msg*/) {
            // MAIN THREAD: schedule_* helpers spawn HttpExecutor work that
            // re-reads via api_; both rely on `this` being alive.
            token.defer("Ad5xIfsBackend::klippy_ready_apply", [this]() {
                spdlog::info("{} notify_klippy_ready — scheduling GET_ZCOLOR SILENT=1",
                             backend_log_tag());
                // Re-check macro existence: FIRMWARE_RESTART can change which
                // gcode_macros are loaded (e.g. user uninstalls lessWaste and
                // restarts Klipper while helixscreen is still running). Without
                // this, has_ifs_vars_ stays cached true and we keep firing
                // _IFS_VARS writes that Klipper rejects as "Unknown
                // command:".
                recheck_ifs_vars_macro();
                // Re-read the JSON cache too — firmware may have persisted new
                // colors during boot, and the stream may have missed
                // RUN_ZCOLOR notifications that happened before we reconnected.
                schedule_json_reread();
                schedule_zcolor_query("reconnect_macro_check");
            });
        });
}

void AmsBackendAd5xIfs::recheck_ifs_vars_macro() {
    if (!client_)
        return;

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query",
        json_util::objects_params(json_util::null_object({"gcode_macro _ifs_vars"})),
        [this, token](const json& response) {
            // BG THREAD: extract macro_exists; no `this` access.
            // Same detection rule as on_started: key presence isn't enough
            // (Klipper returns `{}` for missing objects), require a non-empty
            // variables dict.
            bool macro_exists = false;
            json macro_status;
            if (const json* status = json_util::find_path(response, "result", "status")) {
                const json* ifs_vars = json_util::find_object(*status, "gcode_macro _ifs_vars");
                macro_exists = ifs_vars && !ifs_vars->empty();
                // Keep the dict, not just the existence bool: `gcode_macro
                // _ifs_vars` is NOT in the standing objects.subscribe set, so the
                // initial on_started() query and this recheck are the only two
                // places variable_backup ever reaches us (#1250).
                if (macro_exists) {
                    macro_status = *ifs_vars;
                }
            }
            token.defer("Ad5xIfsBackend::recheck_macro_apply",
                        [this, macro_exists, macro_status = std::move(macro_status)]() {
                            const auto macro = ad5x::parse_ifs_vars_macro(macro_status);
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (macro_exists) {
                                if (macro) {
                                    apply_ifs_vars_macro_locked(*macro);
                                }
                                if (ifs_macro_confirmed_missing_) {
                                    spdlog::info(
                                        "{} _IFS_VARS macro now present (post FIRMWARE_RESTART) — "
                                        "re-enabling save_variables tool-mapping reads",
                                        backend_log_tag());
                                    ifs_macro_confirmed_missing_ = false;
                                }
                            } else {
                                apply_ifs_vars_macro_absent_locked();
                            }
                        });
        });
}

void AmsBackendAd5xIfs::unregister_moonraker_listeners() {
    if (!client_)
        return;
    client_->unregister_method_callback("notify_gcode_response", "ifs_zcolor_watcher");
    client_->unregister_method_callback("notify_klippy_ready", "ifs_klippy_ready_watcher");
    client_->unregister_method_callback("notify_klippy_ready", kLaneWriterReadyHandler);
    helix::unsubscribe_vendor_state(*client_, "ifs_vendor_state");
}

void AmsBackendAd5xIfs::schedule_json_reread() {
    if (reread_pending_.exchange(true))
        return;

    auto token = lifetime_.token();

    // Bounded worker pool — bare std::thread on AD5M can hit EAGAIN under
    // thread exhaustion (feedback_no_bare_threads_arm.md).
    helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
        // BG THREAD: only the debounce sleep — no member touch.
        if (!debounce_wait(cancel, std::chrono::seconds(2)))
            return;

        // MAIN THREAD: clear the gate atomic and chain into read_adventurer_json,
        // which itself touches api_ and member state.
        token.defer("Ad5xIfsBackend::reread_apply", [this]() {
            reread_pending_.store(false);
            const int edits = external_change_burst_count_;
            const int renders = menu_render_burst_count_;
            external_change_burst_count_ = 0;
            menu_render_burst_count_ = 0;
            if (edits > 0 || renders > 0) {
                spdlog::debug("{} Re-reading Adventurer5M.json + querying zcolor after {} "
                              "external colour edit(s) and {} colour-menu render line(s)",
                              backend_log_tag(), edits, renders);
            } else {
                // Reread scheduled by a non-stream trigger (klippy_ready, etc.).
                spdlog::debug("{} Re-reading Adventurer5M.json after external change",
                              backend_log_tag());
            }
            read_adventurer_json();
        });
    });
}

void AmsBackendAd5xIfs::schedule_zcolor_query(const char* reason) {
    // Standalone module: GET_ZCOLOR / IFS_STATUS do not exist as commands on
    // that firmware, and presence/seated state arrive by subscription. Sending
    // the query would just draw an "Unknown command" from the console.
    if (ifs_module_live_.load()) {
        return;
    }
    if (!zcolor_silent_supported_.load() && !ifs_status_ports_seen_.load()) {
        // GET_ZCOLOR SILENT is unsupported AND we have never seen IFS_STATUS
        // Ports — nothing clean to query, fall to JSON polling. Once IFS_STATUS
        // Ports has been seen, keep scheduling so IFS_STATUS (clean JSON, no
        // prompt) refreshes presence even after a SILENT demotion (#981).
        return;
    }
    zcolor_schedule_count_.fetch_add(1, std::memory_order_relaxed);
    // Diagnostic-only: record which operation wants this refresh. Last-writer-
    // wins when bursts coalesce into a single query — fine for field diagnostics.
    zcolor_query_reason_pending_ = reason;
    // Semantics of zcolor_query_pending_: "a refresh is wanted". Set here and
    // re-set by query_zcolor_silent() when it can't run (active in flight).
    // Cleared on claim by the first worker to wake OR by finalize_zcolor_response.
    zcolor_query_pending_.store(true);

    // Coalesce: only ONE debounce worker is ever in flight. A burst of
    // CHANGE_ZCOLOR lines (zmod re-pops the color prompt on every edit) would
    // submit one fast()-pool worker each (20+ in a 40ms window),
    // every one sleeping out 500ms on a pool slot while a single query
    // actually fired. The pending flag above already carries the intent, so once
    // a worker is armed, later callers just set it and return. (Mirror of the
    // reread_pending_ gate in schedule_json_reread().)
    if (zcolor_schedule_armed_.exchange(true)) {
        return;
    }
    zcolor_worker_submit_count_.fetch_add(1, std::memory_order_relaxed);

    auto token = lifetime_.token();
    helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
        // BG THREAD: just the debounce sleep — no member touch.
        // Short debounce — coalesce bursts from port-sensor changes, the
        // gcode stream, and unload-complete triggers.
        if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
            return;

        // MAIN THREAD: disarm so a trigger arriving after this point arms a fresh
        // worker, then claim the pending flag and run the query. Both touch
        // members (zcolor_query_pending_, api_ via query_zcolor_silent).
        token.defer("Ad5xIfsBackend::zcolor_debounce_apply", [this]() {
            zcolor_schedule_armed_.store(false);
            if (!zcolor_query_pending_.exchange(false)) {
                return; // Another worker (or finalize) already claimed this refresh.
            }
            query_zcolor_silent();
        });
    });
}

void AmsBackendAd5xIfs::query_zcolor_silent() {
    // Standalone module: same stand-down as schedule_zcolor_query() — the
    // commands do not exist on that firmware. Belt-and-braces for any caller
    // that reaches here without going through the scheduler.
    if (ifs_module_live_.load())
        return;
    if (!api_)
        return;
    const bool silent = zcolor_silent_supported_.load();
    // After a SILENT demotion we still want IFS_STATUS (clean JSON, no prompt) to
    // keep presence live — but only if the device actually speaks it. With
    // neither path available, fall to JSON polling.
    if (!silent && !ifs_status_ports_seen_.load())
        return;
    if (zcolor_query_active_.exchange(true)) {
        // Already in flight — mark pending so finalize will re-schedule.
        zcolor_query_pending_.store(true);
        spdlog::debug("{} GET_ZCOLOR SILENT=1 already in flight, deferring", backend_log_tag());
        return;
    }

    // Real fire path: promote the pending trigger reason so it rides this query
    // through to the IFS_STATUS Chan diagnostic log (diagnostic-only).
    zcolor_query_reason_active_ = zcolor_query_reason_pending_;

    {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        zcolor_response_buffer_.clear();
    }

    auto token = lifetime_.token();

    // Always fire IFS_STATUS (fire-and-forget): its respond_info JSON carries the
    // seated channel ("Chan") and per-port presence ("Ports"). Chan persists at
    // the loaded port while idle — unlike GET_ZCOLOR's "Extruder:" feed view that
    // reads "None" when loaded-idle. zcolor_query_active_ is already set, so the
    // JSON line lands in zcolor_response_buffer_ and is parsed by
    // parse_zcolor_silent. Clean JSON (not a prompt dialog), so it works even on
    // old zmod where GET_ZCOLOR degrades to a prompt-fallback. Routed through the
    // backend's fire-and-forget execute_gcode() rather than the callback-taking
    // IMoonrakerAPI overload.
    execute_gcode("IFS_STATUS");

    if (!silent) {
        // SILENT demoted — IFS_STATUS is the only query this turn. Nothing
        // drives finalize, so schedule it ourselves after the same collection
        // window the GET_ZCOLOR callback uses, so the IFS_STATUS response in the
        // buffer gets parsed + applied (Ports presence stays live, #981).
        spdlog::debug("{} Querying IFS_STATUS only (SILENT demoted)", backend_log_tag());
        helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
            if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
                return;
            token.defer("Ad5xIfsBackend::ifs_status_finalize_apply",
                        [this]() { finalize_zcolor_response(); });
        });
        return;
    }

    spdlog::debug("{} Querying GET_ZCOLOR SILENT=1", backend_log_tag());
    // silent=true: this is a background color-state poll. Klipper runs gcode
    // serially, so when a physical IFS operation stalls (e.g. "Purging old
    // filament timed out"), this poll queues behind it on the printer and hits
    // the 60s RPC timeout — which would otherwise raise a scary user-facing
    // "Printer command 'printer.gcode.script' timed out" toast on top of the
    // real filament-error modal the user is already seeing.
    // The error callback below still logs + clears the in-flight flag
    // so the next trigger re-arms the poll. Mirrors get_sensors() / EXCLUDE_OBJECT.
    api_->execute_gcode(
        "GET_ZCOLOR SILENT=1",
        [this, token, cancel = debounce_cancel_]() {
            // BG THREAD: HttpExecutor::fast() is a static accessor and the
            // cancel handle was captured on the main thread — no `this` touch
            // — so we can submit the debounce worker without a guard.
            // Response lines arrive via notify_gcode_response listener;
            // schedule finalization after a short collection window.
            helix::http::HttpExecutor::fast().submit([this, token, cancel]() {
                // BG THREAD: just the debounce sleep.
                if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
                    return;
                // MAIN THREAD: finalize touches mutex_, atomics, and chains
                // into apply_zcolor_result + possibly query_zcolor_silent.
                token.defer("Ad5xIfsBackend::zcolor_finalize_apply",
                            [this]() { finalize_zcolor_response(); });
            });
        },
        [this, token](const MoonrakerError& err) {
            // MAIN THREAD: log + clear the active flag together so no member
            // touch happens on the bg execute_gcode error thread.
            token.defer("Ad5xIfsBackend::zcolor_query_err", [this, msg = err.message]() {
                spdlog::warn("{} GET_ZCOLOR SILENT=1 failed: {}", backend_log_tag(), msg);
                zcolor_query_active_.store(false);
            });
        },
        /*timeout_ms=*/0, /*silent=*/true, /*on_queued=*/nullptr,
        // The error callback logs and re-arms the poll; it shows the user
        // nothing. Recording it for dedup would mute GcodeErrorRouter's `!!`
        // copy of a real GET_ZCOLOR rejection. See include/rpc_error_policy.h.
        /*caller_surfaces_errors=*/false);
}

void AmsBackendAd5xIfs::finalize_zcolor_response() {
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        lines.swap(zcolor_response_buffer_);
    }
    zcolor_query_active_.store(false);

    if (!lines.empty()) {
        auto result = ad5x::parse_zcolor_silent(lines);
        if (result.ifs_available) {
            note_ifs_available(*result.ifs_available);
        }
        if (result.ifs_chan.has_value()) {
            // Diagnostic: the seated channel + presence view, so a field
            // bundle shows Chan's loaded-idle behaviour.
            std::string ports_str;
            if (result.ifs_ports) {
                for (bool p : *result.ifs_ports) {
                    ports_str += ports_str.empty() ? "[" : ", ";
                    ports_str += p ? "true" : "false";
                }
                ports_str += "]";
            }
            spdlog::info("{} IFS_STATUS trigger={} Chan={} State={} Ports={}", backend_log_tag(),
                         zcolor_query_reason_active_, *result.ifs_chan,
                         result.ifs_state.value_or(-1), ports_str);
        }
        apply_zcolor_result(result);
    } else {
        spdlog::debug("{} GET_ZCOLOR SILENT=1 returned no lines", backend_log_tag());
    }

    // If a trigger arrived during the active window, query again directly —
    // we just finished a query, no need to debounce further.
    if (zcolor_query_pending_.exchange(false)) {
        spdlog::debug("{} Re-querying GET_ZCOLOR SILENT=1 (trigger fired during last query)",
                      backend_log_tag());
        // Diagnostic-only: mark the re-fire so its IFS_STATUS log is
        // distinguishable from the original trigger.
        zcolor_query_reason_pending_ = "requeue_pending";
        query_zcolor_silent();
    }
}

bool AmsBackendAd5xIfs::apply_zmod_status_objects(const json& status) {
    ZColorSilentResult result;
    std::optional<int> ffm_channel;
    bool saw_object = false;

    if (const auto* it = json_util::find_object(status, "zmod_ifs")) {
        ad5x::read_ifs_status_object(*it, result);
        saw_object = true;
        // Before the reading is applied: apply_zcolor_result() drops the port
        // reading of a frame that arrives while the IFS is offline.
        if (result.ifs_available) {
            note_ifs_available(*result.ifs_available);
        }

        // Re-supply an omitted Chan from the last frame that carried one: a
        // diff frame leaves out what did not change, and dropping the field
        // would drop the presence update riding with it.
        std::lock_guard<std::mutex> lock(mutex_);
        if (result.ifs_chan.has_value()) {
            zmod_last_chan_ = *result.ifs_chan;
        } else if (result.ifs_ports.has_value() && zmod_last_chan_.has_value()) {
            result.ifs_chan = *zmod_last_chan_;
        }
    }
    if (auto* it = helix::json_util::find_object(status, "zmod_color")) {
        ad5x::read_zmod_color_object(*it, result, ffm_channel);
        saw_object = true;
    }
    if (!saw_object) {
        return false;
    }

    if (!zmod_status_live_.exchange(true)) {
        spdlog::info("{} Native ZMOD IFS status objects are live — IFS state now arrives by "
                     "subscription instead of IFS_STATUS/GET_ZCOLOR polling",
                     backend_log_tag());
    }

    // A frame that changed nothing we read (State ticking, say) is not a reason
    // to re-run the whole apply path. A port count alone is applied without
    // touching presence: the apply path stops short of the slots when the
    // frame carried no reading.
    if (result.saw_valid_response || result.port_count) {
        apply_zcolor_result(result);
    }
    return true;
}

void AmsBackendAd5xIfs::note_ifs_available(bool available) {
    if (ifs_available_.exchange(available) == available) {
        return;
    }
    if (available) {
        spdlog::info("{} IFS answering again (zmod_ifs.available=true); lanes stay unknown until "
                     "a fresh port reading lands",
                     backend_log_tag());
    } else {
        ifs_ports_stale_.store(true);
        spdlog::warn("{} IFS not responding (zmod_ifs.available=false): lane presence unknown, "
                     "lane actions refused until it answers",
                     backend_log_tag());
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < port_count_.load(); ++i) {
            update_slot_from_state(i);
        }
    }
    emit_event(EVENT_STATE_CHANGED);
    if (available) {
        refresh_zmod_status_objects();
    }
}

void AmsBackendAd5xIfs::refresh_zmod_status_objects(int attempt) {
    if (!client_) {
        return;
    }
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query",
        json_util::objects_params(json_util::null_object({"zmod_ifs", "zmod_color"})),
        [this, token, attempt](const json& response) {
            json status = json::object();
            if (const json* found = json_util::find_path(response, "result", "status")) {
                status = *found;
            }
            token.defer("Ad5xIfsBackend::zmod_status_refresh", [this, status, attempt]() {
                apply_zmod_status_objects(status);
                retry_zmod_status_refresh(attempt, "the answer carried no port reading");
            });
        },
        [this, token, attempt](const MoonrakerError& err) {
            token.defer("Ad5xIfsBackend::zmod_status_refresh_err",
                        [this, attempt, msg = err.message]() {
                            retry_zmod_status_refresh(attempt, "re-read failed: " + msg);
                        });
        });
}

void AmsBackendAd5xIfs::retry_zmod_status_refresh(int attempt, const std::string& why) {
    // Nothing to retry once a port reading has landed, or once the IFS is down
    // again (its return starts a fresh refresh).
    if (!ifs_available_.load() || !ifs_ports_stale_.load()) {
        return;
    }
    if (attempt > static_cast<int>(kIfsRefreshRetryDelaysMs.size())) {
        spdlog::warn("{} zmod_ifs re-read: {}; giving up, lanes stay unknown until a frame "
                     "carrying Ports arrives",
                     backend_log_tag(), why);
        return;
    }
    const uint32_t delay = kIfsRefreshRetryDelaysMs[static_cast<size_t>(attempt - 1)];
    spdlog::info("{} zmod_ifs re-read: {}; asking again in {} ms", backend_log_tag(), why, delay);
    auto token = lifetime_.token();
    auto ask = [this, token, attempt]() {
        token.defer("Ad5xIfsBackend::zmod_status_retry",
                    [this, attempt]() { refresh_zmod_status_objects(attempt + 1); });
    };
    if (lv_is_initialized()) {
        helix::run_after_ms(delay, std::move(ask));
    } else {
        ask();
    }
}

AmsError AmsBackendAd5xIfs::link_refusal() const {
    if (!ifs_answering()) {
        return AmsErrorHelper::unit_offline(std::string(backend_log_tag()) +
                                            " IFS not responding (zmod_ifs.available=false)");
    }
    return AmsErrorHelper::success();
}

bool AmsBackendAd5xIfs::apply_ifs_module_objects(const json& status) {
    ZColorSilentResult result;
    // "Carried the object" is not enough to count as evidence the module is
    // there: on_started()'s objects.query lists `ifs` / `ifs_materials`
    // unconditionally, and Klipper echoes a requested-but-missing object as an
    // EMPTY dict (the key stays present — same trap the _ifs_vars probe
    // documents). A {} echo on ZMOD firmware must not latch the module path,
    // or every ZMOD poll and macro stands down. Only a frame carrying an
    // actual module FIELD counts.
    bool saw_module_content = false;
    std::string activity;
    std::string error_text;

    if (const auto* it = json_util::find_object(status, "ifs")) {
        auto obj = ad5x::parse_ifs_module_object(*it);
        if (obj.loaded_ports) {
            result.ifs_ports =
                std::vector<bool>(obj.loaded_ports->begin(), obj.loaded_ports->end());
            result.saw_valid_response = true;
            saw_module_content = true;
        }
        // active_channel is the F13 `chan` - the same field zmod's Chan is,
        // with the same "last channel the mechanism engaged" stickiness, so it
        // rides the same guarded seated-adoption path in apply_zcolor_result.
        if (obj.active_channel) {
            result.ifs_chan = *obj.active_channel;
            result.saw_valid_response = true;
            saw_module_content = true;
        }
        if (obj.activity) {
            activity = std::move(*obj.activity);
            saw_module_content = true;
        }
        if (obj.error) {
            error_text = std::move(*obj.error);
            saw_module_content = true;
        }
    }
    if (auto* it = helix::json_util::find_object(status, "ifs_materials")) {
        if (ad5x::read_ifs_materials_object(*it, result)) {
            saw_module_content = true;
        }
    }
    if (!saw_module_content) {
        return false;
    }

    if (!ifs_module_live_.exchange(true)) {
        spdlog::info("{} Standalone IFS module objects are live — IFS state arrives by "
                     "subscription; the Adventurer5M.json poll and GET_ZCOLOR stand down",
                     backend_log_tag());
        // The module's own macros map T0..T3 to slots 1..4, so the identity
        // tool map is firmware truth here — unless a plugin already owns the
        // table. A rig can run the module objects with an active
        // lessWaste/bambufy plugin (has_ifs_vars_, latched in
        // apply_save_variables_locked); there the plugin's parsed map is what the
        // firmware actually replays, and installing identity over it would
        // reroute every tool. Arrival order must not decide precedence:
        // plugin-then-module is skipped here, module-then-plugin is
        // overwritten by the parse. Ownership is "a mapped port exists in
        // tool_map_", not the latch alone: has_ifs_vars_ latches on the
        // plugin's `_colors` rows with no `_tools` array required, and a
        // latched-but-mapless plugin must not leave every slot's mapped_tool
        // at -1 (the op dispatch's change_tool rewrite would have no tool to
        // name). Refresh the registry + slot view immediately — the latch can
        // fire on a frame that carries neither Chan nor slots, and
        // mapped_tool would otherwise wait for the next slot-bearing frame
        // (same loop pair the both-plugins-conflict fallback in
        // apply_save_variables_locked runs).
        std::lock_guard<std::mutex> lock(mutex_);
        const bool plugin_owns_table = std::any_of(tool_map_.begin(), tool_map_.end(),
                                                   [this](int port) { return valid_port(port); });
        if (!plugin_owns_table) {
            install_identity_tool_map_locked();
        }
    }

    // Re-supply an omitted active_channel from the last frame that carried one
    // (or from ifs_loaded) - mirrors zmod_last_chan_: a diff frame that moved
    // only a silk sensor omits the channel, and every presence update in
    // apply_zcolor_result() lives inside its Chan block.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (result.ifs_chan.has_value()) {
            module_last_chan_ = result.ifs_chan;
        } else if (result.ifs_ports.has_value() && module_last_chan_.has_value()) {
            result.ifs_chan = *module_last_chan_;
        }
    }

    if (result.saw_valid_response) {
        apply_zcolor_result(result);
    }

    // Board activity -> UI action. Ops WE dispatch are finalized by their macro
    // ack (finalize_op_after_macro) and driven by the phase tracker, which owns
    // system_info_.action while active - so the tracker gate below keeps this
    // mapping off our own ops entirely. What it covers is everything else: a
    // slicer's T1 mid-print, a console IFS_LOAD, an autoinsert threading a
    // freshly pushed-in lane. Those set no tracker and install no ack callback;
    // the board's activity is the only Moonraker-visible signal they produce.
    // Transitions are deliberately one-directional per frame (busy only from
    // IDLE, idle only from a busy the board itself reported): a polling "ready"
    // frame must never erase the HEATING a tracked op just published.
    bool action_changed = false;
    if (!activity.empty()) {
        std::lock_guard<std::mutex> lock(mutex_);
        const AmsAction before = system_info_.action;
        module_driver_fault_ = activity == "driver_error";
        if (activity == "loading") {
            if (!phase_tracker_.active && system_info_.action == AmsAction::IDLE) {
                system_info_.action = AmsAction::LOADING;
                action_start_time_ = std::chrono::steady_clock::now();
                set_operation_detail_locked(TR_NOOP("IFS: loading"));
            }
        } else if (activity == "unloading") {
            if (!phase_tracker_.active && system_info_.action == AmsAction::IDLE) {
                system_info_.action = AmsAction::UNLOADING;
                action_start_time_ = std::chrono::steady_clock::now();
                set_operation_detail_locked(TR_NOOP("IFS: unloading"));
            }
        } else if (activity == "ready" || activity == "polling") {
            if (!phase_tracker_.active && (system_info_.action == AmsAction::LOADING ||
                                           system_info_.action == AmsAction::UNLOADING)) {
                system_info_.action = AmsAction::IDLE;
                set_operation_detail_locked("");
            }
        } else if (activity == "driver_error") {
            // The board's stepper driver faulted. Report it unless a fault with
            // richer state (the runout detector) already holds ERROR - and
            // never clear it from here; the module's IFS_RESET_DRIVER recovery
            // path owns that.
            if (system_info_.action != AmsAction::ERROR && !runout_active_) {
                system_info_.action = AmsAction::ERROR;
                set_operation_detail_locked(error_text.empty() ? TR_NOOP("IFS driver error")
                                                               : error_text);
            }
        }
        // clamped / unclamping are sub-second transitional states of a load or
        // unload already covered above; mapping them would guess a direction.
        action_changed = system_info_.action != before;
    }
    if (action_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
    return true;
}

bool AmsBackendAd5xIfs::apply_port_count_locked(int count) {
    const int ports = ad5x::clamp_port_count(count);
    const int previous = port_count_.load();
    if (ports == previous) {
        return false;
    }
    slots_.reorganize(ifs_units(ports));
    // A shrinking count drops lanes the firmware no longer drives; clear what
    // they held so a later grow starts them unobserved.
    for (int i = ports; i < previous; ++i) {
        const auto idx = static_cast<size_t>(i);
        firmware_identities_.erase(i);
        port_presence_[idx] = false;
        presence_observed_[idx] = false;
        eject_hold_[idx] = EjectHold::None;
        colors_[idx].clear();
        materials_[idx].clear();
    }
    port_count_.store(ports);
    system_info_.total_slots = ports;
    rebuild_slot_tool_mapping_locked();
    for (int i = 0; i < ports; ++i) {
        update_slot_from_state(i);
    }
    spdlog::info("{} Firmware drives {} IFS ports (was {}): {} unit(s) of {}", backend_log_tag(),
                 ports, previous, (ports + kDefaultPorts - 1) / kDefaultPorts, kDefaultPorts);
    return true;
}

void AmsBackendAd5xIfs::apply_zcolor_result(const ZColorSilentResult& result) {
    // An offline IFS keeps publishing the Ports and Chan it read before the
    // link dropped. Neither is evidence of anything now.
    if (!ifs_available_.load() && (result.ifs_ports || result.ifs_chan)) {
        ZColorSilentResult live = result;
        live.ifs_ports.reset();
        live.ifs_chan.reset();
        apply_zcolor_result(live);
        return;
    }
    // The first port reading after the IFS came back: the lanes are live
    // again once it has been applied.
    if (result.ifs_ports && ifs_ports_stale_.exchange(false)) {
        apply_zcolor_result(result);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (int i = 0; i < port_count_.load(); ++i) {
                update_slot_from_state(i);
            }
        }
        spdlog::info("{} IFS port reading landed after the outage: lanes live again",
                     backend_log_tag());
        emit_event(EVENT_STATE_CHANGED);
        return;
    }
    // The port count comes first: every reading below is indexed by it.
    if (result.port_count) {
        bool regrouped = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            regrouped = apply_port_count_locked(*result.port_count);
        }
        if (regrouped) {
            emit_event(EVENT_STATE_CHANGED);
        }
    }

    // IFS_STATUS "Chan" is the seated-channel authority and rides the same
    // response buffer as clean JSON (respond_info, not a prompt dialog). Apply
    // it BEFORE the prompt-fallback / no-content early-returns so an old-zmod
    // GET_ZCOLOR dialog can't discard the seated-slot signal. Also drives the
    // unload/load phase finalize, which on old zmod has no other clean terminal
    // signal (GET_ZCOLOR's extruder_slot is unavailable behind the prompt).
    if (result.ifs_chan.has_value()) {
        bool chan_changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int chan = *result.ifs_chan; // 1-based, 0 = none

            // IFS_STATUS "Chan" reports the LAST channel the switching mechanism
            // engaged, which includes a cold-lane eject (IFS_F11): after ejecting
            // an idle lane, Chan points at that now-EMPTY port. Observed directly
            // (#1065): `Chan:1` with `Ports:[false,..]` right
            // after ejecting cold lane 1 while lane 2 stayed seated at the head.
            // Adopting that as the seated channel moves "seated" onto an empty lane
            // and reclassifies the genuinely-seated lane as a cold eject, grinding
            // its un-cut filament (#1065). The same IFS_STATUS frame carries
            // the silk-sensor Ports presence, so reject a non-zero Chan that THIS
            // frame shows as an empty lane. Chan==0 (nothing engaged) and frames
            // without a Ports reading apply unchanged — the seated channel only
            // moves onto a lane the simultaneous presence snapshot confirms has
            // filament.
            // Presence of a 0-based lane, preferring THIS frame's IFS_STATUS Ports
            // (the simultaneous silk-sensor snapshot) over the last-known per-port
            // presence. Used to corroborate both the eject-stale-Chan rejection and
            // the cold-boot restore below.
            const auto lane_present = [&](int slot0) -> bool {
                if (!valid_slot(slot0))
                    return false;
                if (result.ifs_ports.has_value())
                    return frame_port_present(result, slot0 + 1).value_or(false);
                return port_presence_[static_cast<size_t>(slot0)];
            };

            // Eject-stale rejection (#1065) trusts ONLY this frame's Ports
            // snapshot — never the last-known port_presence_, which lags and would
            // wrongly reject a freshly-seated Chan on a frame that carried no Ports
            // reading (the plugin path applies Chan without Ports).
            // The one lane both pointers name, with the head switch reading filament, is the
            // seated lane even when its port reads empty: the tail of a spool has cleared the
            // port sensor and still sits in the toolhead, and the lane prints. It only keeps a
            // lane already seated (or remembered across a reboot): a cold-ejected lane the
            // sticky FFMInfo.channel still names must not take the seat.
            const bool tail_at_head =
                chan > 0 && chan == ffm_channel_ && head_switch_seen_ && head_switch_present_ &&
                (seated_chan_ == chan || persisted_seated_slot_ == std::optional<int>(chan - 1));
            const bool chan_lane_empty =
                !tail_at_head && valid_port(chan) &&
                (frame_port_present(result, chan) == false ||
                 eject_hold_[static_cast<size_t>(chan - 1)] == EjectHold::Running);

            // Same corroboration for FFMInfo.channel. It is sticky (only the ~5s
            // JSON poll refreshes it, only an eject clears it), so right after a
            // load into a DIFFERENT lane it still names the PREVIOUS lane. If that
            // lane reads empty in THIS frame's Ports snapshot, the pointer is
            // stale — do not adopt it as seated, or the load-complete frame flashes
            // the previously-seated lane as loaded and repaints its retained
            // override (#1065). Only trust THIS frame's Ports (never lagging
            // port_presence_), mirroring chan_lane_empty; on a Ports-less frame
            // the pointer is adopted as it stands.
            const bool ffm_lane_empty =
                !tail_at_head &&
                (valid_port(ffm_channel_) && frame_port_present(result, ffm_channel_) == false);

            // Adventurer5M.json's FFMInfo.channel is the firmware's own persistent
            // record of the lane currently at the toolhead — the SAME field its
            // _IFS_REMOVE_CURRENT_PRUTOK unload macro resolves from. It stays put
            // while idle, unlike IFS_STATUS "Chan", which tracks the LAST lane the
            // switching mechanism referenced — including a zmod COLOR-menu slot
            // SELECTION that moves no filament (#1065: editing lane 3's
            // colour makes Chan=3 while FFMInfo.channel stays 2, and adopting
            // Chan would wrongly move current_slot onto lane 3). So a
            // known FFMInfo.channel is the seated authority and a divergent Chan is
            // ignored; Chan is only consulted when FFMInfo.channel is absent (0 —
            // nothing seated yet, or the firmware forgot it across a reboot, where
            // the persisted-lane floor below takes over).
            // Head-gate (#1065): FFMInfo.channel is sticky — the firmware
            // does NOT blank it on eject/unload (same as ffmColor/ffmType). After
            // ejecting a cold lane whose FFMInfo.channel still points at it, an
            // un-gated adoption re-seats that now-empty lane and keeps offering
            // Unload ("shows loaded"). Reject the sticky channel ONLY when the
            // toolhead SWITCH sensor authoritatively reads empty — never on the
            // ifs_motion_sensor's loaded-idle false-negative — so a genuinely
            // seated lane is never dropped. On motion-only firmware (no switch
            // published) head_switch_seen_ stays false and FFMInfo.channel is
            // adopted ungated.
            const bool head_empty_authoritative = head_switch_seen_ && !head_switch_present_;
            // The standalone module's `ifs_loaded` is its own success-confirmed,
            // restart-surviving record of the lane in the nozzle. It outranks
            // active_channel (which also tracks cold ejects) and makes the
            // remembered-lane floor below unnecessary: on the module, Chan=0 with
            // a loaded head is the normal idle state, not post-reboot amnesia
            // (prestonbrown/helixscreen#1897).
            const bool module_record = module_owns_seated_lane_locked();
            if (module_record) {
                if (seated_chan_ != *module_loaded_) {
                    spdlog::debug("{} Seated lane from module ifs_loaded={} (active_channel={})",
                                  backend_log_tag(), *module_loaded_, chan);
                }
                seated_chan_ = *module_loaded_;
            } else if (ffm_channel_ > 0 && head_empty_authoritative) {
                if (seated_chan_ != 0) {
                    spdlog::debug("{} FFMInfo.channel={} rejected as seated: toolhead switch "
                                  "reads empty (sticky/stale channel, #1065 row 28); clearing "
                                  "seated_chan_ (was {})",
                                  backend_log_tag(), ffm_channel_, seated_chan_);
                }
                seated_chan_ = 0;
            } else if (ffm_channel_ > 0 && !ffm_lane_empty) {
                if (seated_chan_ != ffm_channel_ || chan != ffm_channel_) {
                    spdlog::debug("{} Seated lane from FFMInfo.channel={} (IFS_STATUS Chan={} {})",
                                  backend_log_tag(), ffm_channel_, chan,
                                  chan == ffm_channel_ ? "agrees" : "diverges — Chan ignored");
                }
                seated_chan_ = ffm_channel_;
            } else if (chan_lane_empty) {
                spdlog::debug("{} IFS_STATUS Chan={} ignored as seated: lane empty this "
                              "frame (eject-engaged stale channel); keeping seated_chan_={}",
                              backend_log_tag(), chan, seated_chan_);
            } else if (chan == 0 && !seated_resolved_since_boot_ && head_filament_ &&
                       persisted_seated_slot_.has_value() &&
                       lane_present(*persisted_seated_slot_)) {
                // Power-cycle floor (#1065): the firmware forgets the seated channel
                // across a reboot — IFS_STATUS returns Chan=0 even with a lane
                // physically at the head. The head sensor proves a
                // lane is loaded and the remembered lane is still present, so restore
                // it as the seated channel rather than dropping to "nothing seated"
                // (which would label every lane Unloadable). A real Chan>0, or a
                // load/unload, supersedes it on a later frame.
                const int restored = *persisted_seated_slot_ + 1;
                if (seated_chan_ != restored) {
                    spdlog::info("{} Cold-boot: Chan=0 with head loaded; restoring remembered "
                                 "seated lane (slot {})",
                                 backend_log_tag(), *persisted_seated_slot_);
                }
                seated_chan_ = restored;
            } else {
                // Record the physically seated port — the unload router reads this
                // directly so the seated channel is recognised even on the plugin
                // path, where the tool_map_-derived current_slot is owned by
                // save_variables and can disagree with the seated port.
                seated_chan_ = chan;
            }

            // A known present-lane FFMInfo.channel, a real seated channel (Chan>0),
            // or a confirmed-empty head resolves the seated state, so any later idle
            // Chan==0 is a genuine clear rather than post-reboot amnesia — close the
            // cold-boot restore window. A stale FFMInfo.channel pointing at an empty
            // lane (#1065) does NOT resolve on its own — it isn't real seated truth.
            if ((ffm_channel_ > 0 && !ffm_lane_empty) || (chan > 0 && !chan_lane_empty) ||
                (chan == 0 && !head_filament_)) {
                seated_resolved_since_boot_ = true;
            }

            // Remember/forget the seated lane so a future power cycle can recover it.
            // seated_chan_ now holds the corroborated seated channel (live or
            // cold-boot-restored). On a confirmed unload (Chan=0 with the head
            // empty) drop the memory so a later boot doesn't resurrect a lane that
            // is no longer loaded. Writes are deduped so idle status frames don't
            // re-post the DB key every ~1.4 s. On the module the remembered lane
            // mirrors ifs_loaded instead.
            if (module_record) {
                sync_remembered_lane_to_module_locked();
            } else if (seated_chan_ > 0) {
                const int seated_slot0 = seated_chan_ - 1;
                if (persisted_seated_slot_ != std::optional<int>(seated_slot0)) {
                    persisted_seated_slot_ = seated_slot0;
                    persist_seated_slot_locked(seated_slot0);
                }
            } else if (((chan == 0 && !head_filament_) || head_empty_authoritative) &&
                       persisted_seated_slot_.has_value()) {
                // Forget the remembered lane on a confirmed-empty head — either a
                // clean idle Chan==0 clear, or the switch authoritatively empty
                // while a sticky FFMInfo.channel was just rejected (#1065) —
                // so a later boot doesn't resurrect a lane that is no longer loaded.
                persisted_seated_slot_.reset();
                persist_seated_slot_locked(-1);
            }

            log_seated_state_locked("apply_zcolor");

            // IFS_STATUS "Ports" is the RS-485 silk-sensor presence truth and is
            // the presence authority on native ZMOD. Apply it here — before the
            // prompt-fallback / slot-line paths — so presence is correct even
            // when GET_ZCOLOR SILENT degraded to a prompt this turn. Once seen,
            // it permanently retires the Adventurer5M.json ffmColor inference
            // (ifs_status_ports_seen_), which is what resurrects emptied
            // channels from their persisted colour after a SILENT demotion
            // (#981). Plugin users keep their own per-port
            // sensors as authority (has_per_port_sensors_), so skip them.
            if (result.ifs_ports.has_value() && !has_per_port_sensors_) {
                ifs_status_ports_seen_.store(true);
                const auto& ports = *result.ifs_ports;
                const int reported = std::min(port_count(), static_cast<int>(ports.size()));
                for (int i = 0; i < reported; ++i) {
                    const auto idx = static_cast<size_t>(i);
                    if (eject_holds_reading_locked(idx, ports[idx]) ||
                        port_presence_[idx] == ports[idx]) {
                        continue;
                    }
                    const bool was_present = port_presence_[idx];
                    port_presence_[idx] = ports[idx];
                    note_presence_transition_locked(i, was_present, ports[idx]);
                    chan_changed = true;
                    // present->absent: the lane went empty (eject / runout /
                    // unload). #1071: KEEP the lane->Spoolman override so a
                    // re-inserted same spool keeps its assignment — matching the
                    // AFC and Happy Hare backends, which never clear the link on
                    // empty. Only presence drops here; update_slot_from_state
                    // below recomputes status to EMPTY and re-applies the
                    // retained override (mirrors the GET_ZCOLOR path below).
                    if (was_present && !ports[idx]) {
                        spdlog::info("{} Slot {} went empty (IFS_STATUS Ports) — "
                                     "retaining the Spoolman link (#1071)",
                                     backend_log_tag(), i);
                    }
                }
            }

            // ifs_chan takes precedence over extruder_slot for active_tool_
            // derivation (gated on !has_ifs_vars_, matching the extruder_slot
            // path below: lessWaste/bambufy own active_tool_ via save_variables).
            if (!has_ifs_vars_) {
                // Derive from the (guarded) seated channel, not the raw Chan: an
                // eject-engaged empty lane was rejected above, so active_tool_ and
                // current_slot must follow seated_chan_, not the stale reading.
                int new_active_tool =
                    (seated_chan_ > 0) ? find_first_tool_for_port(seated_chan_) : -1;
                if (active_tool_ != new_active_tool) {
                    active_tool_ = new_active_tool;
                    chan_changed = true;
                }
                // Recompute the seated slot immediately so the UI's
                // Unload/Eject gating updates without waiting for the next
                // status frame.
                int prev_slot = system_info_.current_slot;
                recompute_current_slot_locked();
                if (system_info_.current_slot != prev_slot) {
                    chan_changed = true;
                }
            }

            // Phase finalize from Chan: Chan==0 confirms an unload reached the
            // empty state; Chan>0 confirms a load seated a channel. Same
            // progressed-gate as the extruder_slot path so the early
            // post-dispatch query can't finalize before the op physically ran.
            if (phase_tracker_.active) {
                const bool progressed = phase_tracker_.is_unload ? phase_tracker_.seen_head_drop
                                                                 : phase_tracker_.seen_head_rise;
                const bool reached_end = phase_tracker_.is_unload ? (chan == 0) : (chan > 0);
                if (progressed && reached_end) {
                    spdlog::info("{} Phase: IFS_STATUS Chan={} confirms {} complete -> IDLE",
                                 backend_log_tag(), chan,
                                 phase_tracker_.is_unload ? "unload" : "load");
                    system_info_.action = AmsAction::IDLE;
                    if (phase_tracker_.is_unload) {
                        clear_head_loaded_after_unload_locked();
                    }
                    end_phase_tracking_locked();
                    set_operation_detail_locked("");
                    chan_changed = true;
                }
            }

            // Belt-and-suspenders head-loaded derivation. Run it HERE in
            // Phase 1 — after seated_chan_/port_presence_ were updated above but
            // before the slot-state refresh below — so a frame carrying BOTH the
            // IFS_STATUS Chan and the GET_ZCOLOR Extruder summary doesn't first
            // emit a slot update with a stale head_filament_ and only correct it
            // in Phase 2, which briefly shows a spurious LOADED to sync observers.
            // For a frame with no Extruder summary this is a no-op; the Phase 2
            // call covers GET_ZCOLOR-only frames.
            if (derive_head_loaded_from_summary_locked(result)) {
                chan_changed = true;
            }

            if (chan_changed) {
                for (int i = 0; i < port_count(); ++i) {
                    update_slot_from_state(i);
                }
            }
        } // release lock before emit_event (which also takes mutex_)

        if (chan_changed) {
            emit_event(EVENT_STATE_CHANGED);
        }
    }

    // Confirm SILENT works the first time it returns genuine GET_ZCOLOR content
    // (a summary or slot line, not just the IFS_STATUS JSON). After that, a
    // prompt is the user's own zmod colour menu colliding with our query, not
    // our query degrading — so it must not demote a capable device (#981).
    if (!result.is_prompt_fallback && result.saw_silent_content) {
        zcolor_silent_confirmed_.store(true);
    }

    if (result.is_prompt_fallback) {
        // Only treat the prompt as "GET_ZCOLOR SILENT unsupported" if we have
        // never seen SILENT actually work. A confirmed device keeps SILENT (and
        // its presence authority) instead of falling to the resurrection-prone
        // JSON-inference path (#981 false latch).
        if (!zcolor_silent_confirmed_.load() && zcolor_silent_supported_.exchange(false)) {
            spdlog::warn("{} zmod returned a prompt dialog for GET_ZCOLOR SILENT=1 — "
                         "old zmod, falling back to Adventurer5M.json polling",
                         backend_log_tag());
        }
        // Ports presence (if any) was already applied above (it rides the same
        // clean-JSON response). The prompt itself carries no slot lines, so
        // there is nothing more to process this turn.
        return;
    }

    if (!result.saw_valid_response) {
        // Response arrived but contained no summary or slot lines we recognise
        // (transient timing, malformed response, etc.). Don't wipe presence
        // on what might be incomplete data — wait for the next trigger.
        spdlog::debug("{} GET_ZCOLOR SILENT=1 yielded no recognisable content, "
                      "skipping apply",
                      backend_log_tag());
        return;
    }

    if (result.is_old_format) {
        spdlog::debug("{} GET_ZCOLOR SILENT=1 returned no /HEX segments "
                      "(pre-ad2802ab zmod) — presence only, colors from JSON",
                      backend_log_tag());
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < port_count(); ++i) {
            const auto idx = static_cast<size_t>(i);
            const auto& parsed = result.slots[idx];
            const bool loaded = parsed.has_value();

            // Live per-port sensors (lessWaste/bambufy) are authoritative for
            // presence — don't let zmod's view race against them. Native ZMOD
            // has no exposed per-port sensor, so we use zmod's view — unless this
            // same response carried IFS_STATUS Ports, which is the sensor-backed
            // authority and already set presence above; don't let the SILENT slot
            // lines fight it.
            // Also skip once IFS_STATUS Ports has ever been the presence authority
            // (ifs_status_ports_seen_): zmod's GET_ZCOLOR color latch survives an
            // eject, so on a Ports-capable device it would resurrect an emptied
            // lane from its retained color on a frame that happened to carry no
            // Ports reading (#1065, mirrors the JSON-poll guard below).
            if (!has_per_port_sensors_ && !result.ifs_ports.has_value() &&
                !ifs_status_ports_seen_.load() && !eject_holds_reading_locked(idx, loaded) &&
                port_presence_[idx] != loaded) {
                const bool was_present = port_presence_[idx];
                // This view keeps an ejected lane's color, so it proves no leftover.
                const bool sensor_edge = eject_hold_[idx] == EjectHold::None;
                port_presence_[idx] = loaded;
                note_presence_transition_locked(i, was_present, loaded, sensor_edge);
                changed = true;

                // present->absent: the spool was physically removed. #1071:
                // KEEP the user override (brand/spool_name/spoolman_id/color/
                // material) so a re-inserted same spool keeps its assignment —
                // matching the AFC and Happy Hare backends, which never clear the
                // link on empty. The emptied slot still renders removed because
                // presence dropped above; update_slot_from_state below recomputes
                // status to EMPTY and re-applies the retained override.
                if (was_present && !loaded) {
                    spdlog::info("{} Slot {} went empty (GET_ZCOLOR present->absent) "
                                 "— retaining the Spoolman link (#1071)",
                                 backend_log_tag(), i);
                }
            }

            if (!loaded || result.is_old_format) {
                continue;
            }
            if (!parsed->hex.empty() && colors_[idx] != parsed->hex) {
                colors_[idx] = parsed->hex;
                changed = true;
            }
            if (!parsed->material.empty() && materials_[idx] != parsed->material) {
                materials_[idx] = parsed->material;
                changed = true;
            }
        }

        // Active tool: GET_ZCOLOR's "Extruder:" line is zmod's live view of
        // which slot is in the extruder. lessWaste/bambufy users get this
        // from save_variables (<prefix>_current_tool), so leave them alone.
        // Stock-ZMOD users have no other source — without this, active_tool_
        // is permanently stuck at -1 and the UI never shows which lane is
        // loaded.
        //
        // IFS_STATUS "Chan" takes precedence: when ifs_chan is present it
        // already drove active_tool_/current_slot above (it persists at the
        // seated port, while "Extruder:" reads "None" loaded-idle), so skip the
        // extruder_slot derivation to avoid clobbering it with the stale view.
        if (!has_ifs_vars_ && !result.ifs_chan.has_value()) {
            int new_active_tool = -1;
            if (result.extruder_slot.has_value()) {
                int port = *result.extruder_slot + 1;
                new_active_tool = find_first_tool_for_port(port);
            }
            if (active_tool_ != new_active_tool) {
                active_tool_ = new_active_tool;
                recompute_current_slot_locked();
                changed = true;
            }
        }

        // Phase-tracker quick-finish: GET_ZCOLOR's extruder_slot is zmod's
        // fork-independent view of the toolhead — ABSENT after a successful
        // unload, SET after a successful load. When a tracked op has physically
        // progressed past the cut/feed (a head transition was seen) and this
        // query confirms the end state, finalize to IDLE immediately rather than
        // waiting for the 90s timeout backstop. The progressed-gate prevents the
        // early post-dispatch query (unload_filament schedules one immediately)
        // from finalizing before the op has even run. (When ifs_chan is present
        // the finalize already ran above; phase_tracker_.active is now false so
        // this is a no-op — guarded anyway for clarity.)
        if (phase_tracker_.active && result.saw_valid_response && !result.ifs_chan.has_value()) {
            const bool progressed = phase_tracker_.is_unload ? phase_tracker_.seen_head_drop
                                                             : phase_tracker_.seen_head_rise;
            const bool reached_end = phase_tracker_.is_unload ? !result.extruder_slot.has_value()
                                                              : result.extruder_slot.has_value();
            if (progressed && reached_end) {
                spdlog::info("{} Phase: zcolor confirms {} complete -> IDLE", backend_log_tag(),
                             phase_tracker_.is_unload ? "unload" : "load");
                system_info_.action = AmsAction::IDLE;
                if (phase_tracker_.is_unload) {
                    clear_head_loaded_after_unload_locked();
                }
                end_phase_tracking_locked();
                set_operation_detail_locked("");
                changed = true;
            }
        }

        // Head-loaded state from GET_ZCOLOR's "Extruder:" summary. For
        // frames that also carried IFS_STATUS Chan this already ran in Phase 1
        // (so it is a no-op here); this call covers GET_ZCOLOR-only frames. The
        // C1/C2 presence corroboration lives in the helper.
        if (derive_head_loaded_from_summary_locked(result)) {
            changed = true;
        }

        if (changed) {
            for (int i = 0; i < port_count(); ++i) {
                update_slot_from_state(i);
            }
        }
    } // release lock before emit_event (which also takes mutex_)

    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendAd5xIfs::clear_head_loaded_after_unload_locked() {
    if (head_filament_) {
        head_filament_ = false;
        system_info_.filament_loaded = false;
    }
}

bool AmsBackendAd5xIfs::derive_head_loaded_from_summary_locked(const ZColorSilentResult& result) {
    // Native Z-Mod's head switch/motion sensors don't reliably push under the
    // stock filament_*_sensor sections, so head_filament_ can be unwritten even
    // with filament at the toolhead (#1065). GET_ZCOLOR's "Extruder: N"
    // summary is zmod's live at-extruder view and the belt-and-suspenders head
    // signal. Gated on saw_extruder_summary so a frame without the summary line
    // (IFS_STATUS-only, or slot-lines-only) can't act on a coincidentally-absent
    // extruder_slot.
    if (!result.saw_extruder_summary) {
        return false;
    }

    if (result.extruder_slot.has_value()) {
        // "Extruder: N" — positive, authoritative evidence of filament at the
        // extruder. Assert loaded. This also self-heals a transient clobber from
        // the motion sensor, which (device-confirmed 2026-06-28) reads
        // filament_detected=false while idle even with filament loaded — see the
        // parse_head_sensor() conflation NOTE in the header.
        if (!head_filament_) {
            head_filament_ = true;
            system_info_.filament_loaded = true;
            return true;
        }
        return false;
    }

    // "Extruder: None" is AMBIGUOUS: it appears both after a genuine unload AND,
    // on some firmware, while filament is still seated at the head post-runout/
    // print-end (#995 — the case can_unload_from_toolhead's `head_filament_ &&
    // current_slot<0` fallback exists for). Only clear an established loaded
    // state when physical presence corroborates an empty head — i.e. the seated
    // lane's port has gone absent. Keeping it loaded while the lane is still
    // present avoids stranding unremovable filament and wrongly re-enabling Load
    // (-> cold grind), and prevents an Extruder:None frame from clobbering a real
    // head switch sensor on lessWaste/older variants whose seated lane still
    // reads present (C1/C2). A genuine unload/eject drops the lane's port, which
    // re-permits the clear; the real head switch sensor (parse_head_sensor) is
    // the primary clear path and is unaffected.
    if (!head_filament_) {
        return false;
    }
    const bool seated_port_present =
        valid_port(seated_chan_) && port_presence_[static_cast<size_t>(seated_chan_ - 1)];
    if (seated_port_present) {
        spdlog::debug("{} Extruder:None with seated lane {} still present — keeping "
                      "head-loaded (post-runout/seated; deferring to the head sensor) (#995)",
                      backend_log_tag(), seated_chan_);
        return false;
    }
    head_filament_ = false;
    system_info_.filament_loaded = false;
    return true;
}

void AmsBackendAd5xIfs::parse_adventurer_json(const std::string& content) {
    const auto file = ad5x::parse_adventurer_json(content);
    if (!file) {
        spdlog::warn("{} Failed to parse Adventurer5M.json", backend_log_tag());
        return;
    }
    if (!file->has_ffm) {
        spdlog::debug("{} No FFMInfo section in Adventurer5M.json", backend_log_tag());
        std::lock_guard<std::mutex> lock(mutex_);
        ffm_file_read_ = true;
        ffm_file_channel_.reset();
        return;
    }

    int parsed_count = 0;
    bool needs_ifs_vars_push = false;
    std::string ifs_colors_payload;
    std::string ifs_types_payload;
    std::string ifs_var_prefix_snapshot;
    std::string signature;
    bool slots_changed = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t pre_sync_count = external_sync_count_;

        // Port N in the JSON is slot N-1
        for (int port = 1; port <= port_count(); ++port) {
            const auto& entry = file->ports[static_cast<size_t>(port - 1)];
            if (!entry)
                continue;
            const std::string& hex = entry->hex;
            const std::string& type = entry->type;
            // Non-empty color means filament was loaded into this port (only used
            // as a presence signal on pre-SILENT zmod — see the gated block below).
            const bool has_filament_data = entry->has_color;

            int idx = port - 1;
            // Once the live RS-485 authority is established (a GET_ZCOLOR SILENT
            // response actually confirmed, or IFS_STATUS Ports seen), zmod's
            // persisted ffmColor/ffmType are a stale cache it never blanks on
            // eject/swap. For a slot the live source owns (present), let GET_ZCOLOR
            // be the colour/material authority; the JSON cache otherwise resurrects
            // an old type/colour between live queries ("menu shows
            // silk/orange after PLA swap into the same slot"). Pre-SILENT /
            // JSON-only zmod keeps seeding from JSON (no live source competes).
            //
            // NOTE: gates on zcolor_silent_confirmed_ (latched only after a genuine
            // SILENT reply), NOT the optimistic-by-default zcolor_silent_supported_
            // — the latter is true before any query has run, which would wrongly
            // suppress the JSON seed on a fresh backend that has no live truth yet.
            const bool live_owns =
                (zcolor_silent_confirmed_.load() || ifs_status_ports_seen_.load()) &&
                port_presence_[static_cast<size_t>(idx)];
            if (!live_owns) {
                colors_[static_cast<size_t>(idx)] = hex;
                materials_[static_cast<size_t>(idx)] = type;
            }

            // Build a per-slot signature (count + color + material) so the
            // "Loaded N slots" line below logs at INFO only when the parsed
            // set actually changed since the last read. Unchanged ~5s polls
            // are demoted to TRACE to keep the log tail clean.
            signature.append(std::to_string(idx));
            signature.push_back(':');
            signature.append(hex);
            signature.push_back('/');
            signature.append(type);
            signature.push_back(';');

            // Presence ownership depends on whether GET_ZCOLOR SILENT=1 works:
            //
            //   * Modern zmod (SILENT supported): presence is owned SOLELY by
            //     GET_ZCOLOR (apply_zcolor_result, the RS-485 silk sensor). We must
            //     NOT infer it from ffmColorN here — zmod persists the
            //     colour/material assignment across unload/eject and never blanks
            //     the colour, so "non-empty colour == present" would resurrect a
            //     previously-emptied channel on every content-changed poll (the
            //     external-unload-not-reflected / one-edit-resurrects-another bug).
            //     Every JSON change schedules a GET_ZCOLOR right after this parse,
            //     so silk-truth presence re-establishes immediately. A
            //     present->absent transition there only drops presence; the
            //     lane->Spoolman override is retained across empty (#1071).
            //
            //   * Pre-SILENT zmod (GET_ZCOLOR returns a prompt dialog →
            //     zcolor_silent_supported_ latched false): there is NO silk-truth
            //     query at all, so Adventurer5M.json is the only presence source we
            //     have. Fall back to the legacy inference (non-empty colour ==
            //     present; empty colour while IDLE == eject — presence drops, the
            //     override is retained, #1071). The resurrection bug can't bite
            //     here because no GET_ZCOLOR ever competes for ownership.
            //   * IFS_STATUS Ports seen (ifs_status_ports_seen_): the RS-485
            //     silk sensors are the presence authority and already own
            //     port_presence_. The persisted ffmColor must NEVER override
            //     them — that is the resurrection (#981): a
            //     SILENT demotion would otherwise let a stale colour repopulate
            //     an emptied channel. Refresh colours/materials only (above);
            //     never touch presence here.
            if (!has_per_port_sensors_ && !zcolor_silent_supported_.load() &&
                !ifs_status_ports_seen_.load()) {
                auto& presence = port_presence_[static_cast<size_t>(idx)];
                const bool was_present = presence;
                if (has_filament_data) {
                    presence = true;
                } else if (presence && system_info_.action == AmsAction::IDLE) {
                    // present->absent eject (pre-SILENT zmod, JSON-inferred).
                    // #1071: KEEP the lane->Spoolman override so a re-inserted
                    // same spool keeps its assignment — matching the AFC and
                    // Happy Hare backends, which never clear the link on empty.
                    // Only presence drops; update_slot_from_state below recomputes
                    // status to EMPTY and re-applies the retained override.
                    spdlog::info("{} Slot {} eject detected (empty color in "
                                 "Adventurer5M.json, pre-SILENT zmod) — retaining "
                                 "the Spoolman link (#1071)",
                                 backend_log_tag(), idx);
                    presence = false;
                    needs_ifs_vars_push = true;
                }
                // The file latches identity across an eject and our own edit
                // writes it, so a rising edge inferred from it is not
                // evidence a spool went in: bookkeeping only, no notice.
                note_presence_transition_locked(idx, was_present, presence,
                                                /*sensor_edge=*/false);
            }

            update_slot_from_state(idx);
            ++parsed_count;
        }

        // FFMInfo.channel is the firmware's own record of the seated toolhead lane
        // (1-based; 0 = none). It is the seated-lane authority (#1065) — see
        // the override in apply_zcolor_result, where it beats a dialog-tracked
        // IFS_STATUS Chan. Read it here so a file poll updates the seated lane
        // promptly (and remembers it for the post-reboot floor) without waiting for
        // the next IFS_STATUS frame.
        ffm_file_read_ = true;
        if (!file->channel) {
            ffm_file_channel_.reset();
        }
        if (file->channel) {
            const int prev_current_slot = system_info_.current_slot;
            const int fw_chan = *file->channel;
            ffm_channel_ = valid_port(fw_chan) ? fw_chan : 0;
            ffm_file_channel_ = ffm_channel_;
            // Head-gate (#1065): the file's FFMInfo.channel is sticky and
            // survives an eject, so a plain poll re-reads a stale channel. Adopt it
            // as seated ONLY when the toolhead SWITCH sensor corroborates filament
            // at the head; when the switch authoritatively reads empty, treat the
            // channel as stale and clear the seated lane instead. Motion-only
            // firmware (head_switch_seen_ == false) falls back to adopting it, since
            // the motion sensor false-negatives while loaded-idle.
            const bool head_empty_authoritative = head_switch_seen_ && !head_switch_present_;
            if (ffm_channel_ > 0 && head_empty_authoritative) {
                if (seated_chan_ != 0) {
                    spdlog::info("{} FFMInfo.channel={} rejected as seated (toolhead switch empty, "
                                 "#1065 row 28); clearing seated_chan_ (was {})",
                                 backend_log_tag(), ffm_channel_, seated_chan_);
                    seated_chan_ = 0;
                    seated_resolved_since_boot_ = true;
                    recompute_current_slot_locked();
                    if (persisted_seated_slot_.has_value()) {
                        persisted_seated_slot_.reset();
                        persist_seated_slot_locked(-1);
                    }
                }
                log_seated_state_locked("adventurer_json");
            } else if (ffm_channel_ > 0 && seated_chan_ != ffm_channel_) {
                spdlog::info("{} Seated lane from FFMInfo.channel: slot {} (was seated_chan_={})",
                             backend_log_tag(), ffm_channel_ - 1, seated_chan_);
                seated_chan_ = ffm_channel_;
                seated_resolved_since_boot_ = true;
                recompute_current_slot_locked();
                const int seated_slot0 = ffm_channel_ - 1;
                if (persisted_seated_slot_ != std::optional<int>(seated_slot0)) {
                    persisted_seated_slot_ = seated_slot0;
                    persist_seated_slot_locked(seated_slot0);
                }
                log_seated_state_locked("adventurer_json");
            }

            // The per-slot loop above ran BEFORE this block moved the seated
            // lane, so every slot's LOADED stamp is now keyed on the old
            // current_slot. Re-derive them here rather than waiting for the next
            // status frame: the stamp is what slot_is_actively_loaded() reads,
            // and a stale one paints the highlight on the lane we just left.
            if (system_info_.current_slot != prev_current_slot) {
                for (int i = 0; i < port_count(); ++i) {
                    update_slot_from_state(i);
                }
            }
        }

        // sync_override_to_firmware_locked (called via update_slot_from_state →
        // check_external_color_change) bumps external_sync_count_ on every
        // accepted external edit. If anything synced or anything ejected,
        // mirror the new colors_/materials_ snapshot into the
        // lessWaste/bambufy plugin's _IFS_VARS save_variables — those don't
        // self-sync against zmod's truth (neither
        // Hrybmo/lesswaste nor function3d/bambufy listens for CHANGE_ZCOLOR).
        // Without this push, the plugin's runout-recovery alternate-port
        // lookup, smart-purge skip decision, and color-assign dialog all run
        // against stale data and silently print the wrong color or skip the
        // wrong purge.
        needs_ifs_vars_push = needs_ifs_vars_push || (external_sync_count_ > pre_sync_count) ||
                              std::exchange(ifs_vars_push_owed_, false);
        if (needs_ifs_vars_push && has_ifs_vars_) {
            ifs_colors_payload = build_color_list_value();
            ifs_types_payload = build_type_list_value();
            ifs_var_prefix_snapshot = var_prefix_;
        }

        // Change-detection (#981): demote the "Loaded N slots" line below to
        // trace when the parsed set is identical to the previous poll, so the
        // ~5s polling loop doesn't spam the log.
        slots_changed = (signature != last_parsed_signature_);
        last_parsed_signature_ = signature;
    } // release lock before emit_event + write_ifs_var (both take mutex_)

    if (needs_ifs_vars_push && has_ifs_vars_) {
        // Suppress the noisy `// Colors : [...]` / `// Types : [...]` echo on
        // bambufy (bambufy's _IFS_VARS macro accepts SHOW=0 to skip the
        // RESPOND line; lessWaste does not). Echo on lessWaste is debounced
        // by kJsonPollInterval (5s).
        const std::string suffix = (ifs_var_prefix_snapshot == "bambufy") ? " SHOW=0" : "";
        auto colors_err = execute_gcode("_IFS_VARS colors=" + ifs_colors_payload + suffix);
        if (!colors_err.success()) {
            spdlog::warn("{} _IFS_VARS colors mirror failed: {}", backend_log_tag(),
                         colors_err.technical_msg);
        }
        auto types_err = execute_gcode("_IFS_VARS types=" + ifs_types_payload + suffix);
        if (!types_err.success()) {
            spdlog::warn("{} _IFS_VARS types mirror failed: {}", backend_log_tag(),
                         types_err.technical_msg);
        }
    }

    if (parsed_count > 0) {
        if (slots_changed) {
            spdlog::info("{} Loaded {} slots from Adventurer5M.json (native ZMOD)",
                         backend_log_tag(), parsed_count);
        } else {
            spdlog::trace("{} Loaded {} slots from Adventurer5M.json (native ZMOD, unchanged)",
                          backend_log_tag(), parsed_count);
        }
        emit_event(EVENT_STATE_CHANGED);
    } else {
        spdlog::debug("{} No slot data found in Adventurer5M.json", backend_log_tag());
    }
}

void AmsBackendAd5xIfs::begin_phase_tracking_locked(bool is_unload) {
    phase_tracker_ = IfsPhaseTracker{};
    phase_tracker_.active = true;
    phase_tracker_.is_unload = is_unload;
    // Seed the indeterminate detector: op just started, so the no-progress clock
    // starts now and the last-progress temp baseline is cleared so the first real
    // extruder frame counts as a value change (#1065).
    last_progress_temp_deci_ = 0;
    note_phase_progress_locked();
    // Seed the heat target from the last-known extruder target if we have one;
    // a RESPOND "Heating the nozzle to N degrees" line or an extruder frame
    // refines it later. With no signal the target stays 0 ("unknown") and the
    // detail string simply omits it - guessing a number here would have the UI
    // assert a target the printer never had.
    if (last_extruder_target_deci_ > 0) {
        phase_tracker_.target_deci = last_extruder_target_deci_;
    }
}

void AmsBackendAd5xIfs::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_tracker_.active) {
            end_phase_tracking_locked();
        }
        system_info_.operation_indeterminate = false;
    }
    AmsSubscriptionBackend::on_klipper_restarted();
}

void AmsBackendAd5xIfs::end_phase_tracking_locked() {
    phase_tracker_ = IfsPhaseTracker{};
    // Clear the step-tracker index so the right-side vertical tracker shows no
    // active step once the operation finalizes back to IDLE.
    system_info_.operation_phase = -1;
}

void AmsBackendAd5xIfs::set_phase_heat_target_locked(int target_deci, int temp_deci) {
    // An op seeds its target from whatever the nozzle was holding when it began. A
    // higher target that arrives before any head transition is the macro's own heat-up,
    // so a "reached" latched on the leftover target no longer counts and HEATING, with
    // its own budget, resumes.
    const bool head_moved = phase_tracker_.seen_head_drop || phase_tracker_.seen_head_rise;
    if (target_deci > phase_tracker_.target_deci && !head_moved &&
        temp_deci < target_deci - 5 /* 0.5°C in deci-degrees */) {
        phase_tracker_.reached_target_once = false;
    }
    phase_tracker_.target_deci = target_deci;
}

void AmsBackendAd5xIfs::on_extruder_temp_locked(int temp_deci, int target_deci) {
    if (!phase_tracker_.active) {
        return;
    }
    // A CHANGED extruder temperature is a genuine progress signal — reset the
    // indeterminate ("Working…") clock. Gating on a value change (not merely on a
    // frame arriving) is what lets a frozen temp subject trip the detector: when
    // the feed starves the value stops changing and the clock elapses past the
    // threshold (#1065). Healthy heating pushes ~1-4 changing frames/sec,
    // so a normal heat keeps resetting and never trips.
    if (temp_deci != last_progress_temp_deci_) {
        last_progress_temp_deci_ = temp_deci;
        note_phase_progress_locked();
    }
    if (target_deci > 0) {
        set_phase_heat_target_locked(target_deci, temp_deci);
    }
    // HEATING completes when current temp reaches within ~0.5°C of target.
    // (CFS uses 5°C/50 deci-degrees; IFS heats from cold so we use a tighter
    // 0.5°C window — the macro doesn't start cutting until it's truly at temp.)
    const int tgt = phase_tracker_.target_deci;
    if (tgt > 0 && temp_deci >= (tgt - 5 /* 0.5°C in deci-degrees */)) {
        if (!phase_tracker_.reached_target_once) {
            phase_tracker_.reached_target_once = true;
            spdlog::info("{} Phase: reached target {}°C", backend_log_tag(),
                         helix::temperature_rules::deci_to_degrees(tgt));
        }
    }
    apply_phase_action_locked();
}

void AmsBackendAd5xIfs::on_head_transition_locked(bool detected) {
    if (!phase_tracker_.active) {
        return;
    }
    // A head-sensor transition (cut/retract begun or filament reached nozzle) is
    // a genuine progress signal for the indeterminate detector (#1065).
    note_phase_progress_locked();
    if (!detected) {
        // Head sensor cleared: cut + retract underway (unload) — advance to the
        // retract phase. The toolhead unload (_IFS_REMOVE_CURRENT_PRUTOK) runs
        // with BYPASS_TEMPERATURE_CHECK and sends no preheat, so the nozzle may
        // never reach target and the heat-completion gate would never trip,
        // pinning the op in HEATING until the 300s timeout. A physical head drop
        // proves the cut/retract has begun, so treat it as heat-complete and let
        // apply_phase_action_locked advance HEATING -> UNLOADING.
        phase_tracker_.seen_head_drop = true;
        phase_tracker_.reached_target_once = true;
        // Swap-aware LOADING clock reset (#1065):
        // INSERT_PRUTOK_IFS with another lane currently seated runs an IMPLICIT
        // UNLOAD before the actual load. The implicit-unload head drop is real
        // progress for a LOAD op — the swap has begun, the new lane's feed
        // hasn't started yet. Without resetting here, the LOADING budget
        // (90s default, 180s with swap_expected) starts counting at heat-
        // complete and times out mid-swap, surfacing a false "Loading error,
        // feeding filament to nozzle (timed out)" popup. apply_phase_action_locked
        // only resets on a phase TRANSITION, but for a LOAD op the head drop
        // doesn't transition the phase (still LOADING) — so we reset here.
        // (For an UNLOAD op the head drop DOES transition CUTTING → UNLOADING,
        // so apply_phase_action_locked's reset covers it and this is a no-op.)
        if (!phase_tracker_.is_unload) {
            action_start_time_ = std::chrono::steady_clock::now();
        }
        spdlog::info("{} Phase: head sensor dropped (cut/retract started{}"
                     ")",
                     backend_log_tag(), phase_tracker_.is_unload ? "" : " — LOAD swap clock reset");
    } else {
        phase_tracker_.seen_head_rise = true;
        spdlog::info("{} Phase: head sensor rose (filament at nozzle)", backend_log_tag());
    }
    apply_phase_action_locked();
    // Fire a confirming GET_ZCOLOR ~now: the macro finishes shortly after the
    // cut/feed, and apply_zcolor_result's extruder_slot view is the early
    // terminal signal that lets us finalize to IDLE within ~1s instead of
    // waiting out the 90s timeout backstop. Safe under mutex_ —
    // schedule_zcolor_query only touches atomics + HttpExecutor (no re-lock).
    schedule_zcolor_query("phase_head_transition");
}

bool AmsBackendAd5xIfs::apply_phase_action_locked() {
    if (!phase_tracker_.active) {
        return false;
    }

    // Step index for the right-side vertical operation tracker, the phase_id
    // get_operation_step_model() emits. AmsState::sync_from_backend() copies it
    // into the ams_operation_phase subject the tracker observes, and the action
    // is that step's projection.
    const int tgt = phase_tracker_.target_deci;
    int phase_index;
    if (!phase_tracker_.reached_target_once) {
        phase_index = 0;
    } else if (!(phase_tracker_.is_unload ? phase_tracker_.seen_head_drop
                                          : phase_tracker_.seen_head_rise)) {
        phase_index = 1;
    } else {
        phase_index = 2;
    }
    const AmsAction synth =
        (phase_tracker_.is_unload ? kIfsUnloadPhases
                                  : kIfsLoadPhases)[static_cast<size_t>(phase_index)];
    system_info_.operation_phase = phase_index;

    // A fixed phrase is stored as its catalog key; the heating line carries live
    // temperatures, so it is composed from a translated format and rebuilt by
    // refresh_translated_texts() on a language switch.
    switch (synth) {
    case AmsAction::HEATING: {
        const int cur = last_extruder_temp_deci_;
        set_composed_detail_locked([tgt, cur] { return heating_detail(tgt, cur); });
        break;
    }
    case AmsAction::CUTTING:
        set_operation_detail_locked(TR_NOOP("Cutting filament"));
        break;
    case AmsAction::UNLOADING:
        set_operation_detail_locked(TR_NOOP("Retracting filament from nozzle"));
        break;
    case AmsAction::LOADING:
        set_operation_detail_locked(TR_NOOP("Feeding filament to nozzle"));
        break;
    case AmsAction::PURGING:
        set_operation_detail_locked(TR_NOOP("Purging old filament"));
        break;
    default:
        set_operation_detail_locked("");
        break;
    }

    bool changed = false;
    if (system_info_.action != synth) {
        spdlog::info("{} Phase synth: {} -> {}", backend_log_tag(),
                     ams_action_to_string(system_info_.action), ams_action_to_string(synth));
        system_info_.action = synth;
        // Reset the timeout clock on every phase transition so each post-heating
        // phase (CUTTING/UNLOADING/LOADING/PURGING) gets its own fresh 90s window
        // rather than inheriting elapsed time from the long heat-up.
        action_start_time_ = std::chrono::steady_clock::now();
        // A phase transition is a genuine progress signal for the indeterminate
        // detector (#1065).
        note_phase_progress_locked();
        changed = true;
    }
    return changed;
}

void AmsBackendAd5xIfs::note_phase_progress_locked() {
    last_phase_progress_time_ = std::chrono::steady_clock::now();
}

void AmsBackendAd5xIfs::set_operation_detail_locked(std::string detail) {
    detail_composer_ = nullptr;
    system_info_.operation_detail = std::move(detail);
}

void AmsBackendAd5xIfs::set_composed_detail_locked(std::function<std::string()> compose) {
    system_info_.operation_detail = compose();
    detail_composer_ = std::move(compose);
}

void AmsBackendAd5xIfs::refresh_translated_texts() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (detail_composer_) {
        system_info_.operation_detail = detail_composer_();
    }
}

void AmsBackendAd5xIfs::detect_load_unload_completion(bool head_detected) {
    // Phase-tracker-driven operations (load/unload WE started) advance phases
    // via on_head_transition_locked rather than completing here — the head
    // drop/rise is an intermediate signal (CUTTING→UNLOADING / LOADING→PURGING),
    // not completion. Finalization happens via the action-timeout backstop +
    // schedule_zcolor_query reconciliation. Skip the legacy snap so the phase
    // sequence isn't short-circuited.
    if (phase_tracker_.active) {
        return;
    }

    // Legacy / external / firmware-initiated path: a head transition completes
    // the operation directly, for backward compatibility.
    if (system_info_.action == AmsAction::LOADING && head_detected) {
        system_info_.action = AmsAction::IDLE;
        spdlog::info("{} Load complete (head sensor triggered)", backend_log_tag());
        PostOpCooldownManager::instance().schedule();
        schedule_zcolor_query("load_complete_head");
    } else if (system_info_.action == AmsAction::UNLOADING && !head_detected) {
        system_info_.action = AmsAction::IDLE;
        spdlog::info("{} Unload complete (head sensor cleared)", backend_log_tag());
        PostOpCooldownManager::instance().schedule();
        schedule_zcolor_query("unload_complete_head");
    }
}

void AmsBackendAd5xIfs::note_head_switch_reading_locked(bool detected) {
    // Reads the PREVIOUS latch values; handle_status calls this before it
    // overwrites head_switch_seen_ / head_switch_present_.
    const bool was_seen = head_switch_seen_;
    const bool was_present = head_switch_present_;

    if (detected) {
        head_empty_since_.reset();
        if (runout_active_) {
            clear_runout_locked("filament detected at the toolhead again");
        }
        return;
    }

    // Arm on a genuine present->absent EDGE only, and only when nothing is in
    // flight. A level test would invent a runout on a printer that booted into a
    // paused job with an empty toolhead, and arming during an operation would
    // attribute that operation's own head drop (a cut, a swap's implicit unload)
    // to a runout.
    if (!was_seen || !was_present) {
        return;
    }
    if (phase_tracker_.active || system_info_.action != AmsAction::IDLE) {
        return;
    }
    head_empty_since_ = std::chrono::steady_clock::now();
    spdlog::debug("{} Toolhead switch cleared while idle - runout candidate armed",
                  backend_log_tag());
}

void AmsBackendAd5xIfs::note_filament_op_dispatch_locked() {
    last_filament_op_dispatch_ = std::chrono::steady_clock::now();
    // Any candidate armed before this dispatch is now unattributable - the
    // operation about to run is a perfectly good explanation for an empty head.
    head_empty_since_.reset();
}

std::chrono::seconds AmsBackendAd5xIfs::runout_confirm_delay_locked() const {
    // Any of the three switchover paths — stock zMod's ANALOG_PRUTOK,
    // lessWaste's _RUNOUT_HEAD, bambufy's _RUNOUT_HEAD — pauses the print,
    // unloads the spent lane and loads a matching one. Minutes during which the
    // toolhead is legitimately empty on a paused job. Wait it out rather than
    // talking over the recovery the printer is already performing. Stock zMod
    // is always-on (no toggle), so the !has_ifs_vars_ path always qualifies;
    // plugins qualify only when variable_backup reads true.
    if (!has_ifs_vars_ || ifs_backup_variable_.value_or(false)) {
        return kRunoutConfirmDelayWithBackup;
    }
    return kRunoutConfirmDelay;
}

bool AmsBackendAd5xIfs::evaluate_runout_locked() {
    const bool paused = print_is_paused();

    if (runout_active_) {
        // The user resumed, cancelled, or started another job: whatever they did,
        // the paused-with-an-empty-head condition this fault describes is over.
        // Dropping the action back to IDLE is what makes AmsErrorBridge dismiss
        // the recovery modal (it watches the falling edge out of ERROR).
        if (!paused) {
            clear_runout_locked("print is no longer paused");
            return true;
        }
        return false;
    }

    if (!head_empty_since_.has_value()) {
        return false;
    }
    // The SWITCH pair is the authority, never head_filament_ - the motion sensor
    // also writes head_filament_ and reads false on a loaded-but-idle lane.
    if (!head_switch_seen_ || head_switch_present_) {
        head_empty_since_.reset();
        return false;
    }
    // A runout that matters stops the job. While PRINTING the same empty head is
    // the middle of a firmware tool change (A_CHANGE_FILAMENT drops the head
    // sensor partway through), which is exactly the false positive this gate
    // exists to avoid; Klipper queues a PAUSE behind the running macro, so a swap
    // cannot make the job read PAUSED with the head still empty.
    if (!paused) {
        return false;
    }
    // Nothing of ours in flight. phase_tracker_ covers load/unload;
    // action != IDLE additionally covers do_change_tool(), which sets LOADING
    // without arming the tracker.
    if (phase_tracker_.active || system_info_.action != AmsAction::IDLE) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    // eject_lane() and do_unload_filament()'s three early returns leave the
    // backend IDLE and armless, so neither test above sees them. The dispatch
    // stamp does.
    if (now - last_filament_op_dispatch_ < kRunoutOpSuppression) {
        return false;
    }
    if (now - *head_empty_since_ < runout_confirm_delay_locked()) {
        return false;
    }

    // Which lane ran out. The firmware routinely drops its active pointer on a
    // runout (#995 "Extruder: None"), so fall through every seated authority we
    // have rather than reporting -1.
    runout_slot_ = -1;
    if (system_info_.current_slot >= 0) {
        runout_slot_ = system_info_.current_slot;
    } else if (seated_chan_ > 0) {
        runout_slot_ = seated_chan_ - 1;
    } else if (ffm_channel_ > 0) {
        runout_slot_ = ffm_channel_ - 1;
    } else if (persisted_seated_slot_.has_value()) {
        runout_slot_ = *persisted_seated_slot_;
    }

    runout_active_ = true;
    // The cross-backend flag. AmsState gates its runout indicator on
    // (filament_runout && paused), and we only ever raise while paused, so the
    // gate is a no-op here rather than a second condition to satisfy.
    system_info_.filament_runout = true;
    // AmsAction::ERROR is the only edge AmsErrorBridge watches, so it is the only
    // way current_error() ever gets consulted. check_action_timeout() ignores
    // ERROR, so this cannot be re-timed out on top of itself.
    system_info_.action = AmsAction::ERROR;
    system_info_.operation_indeterminate = false;
    set_operation_detail_locked(build_runout_detail_locked());
    spdlog::warn("{} Filament runout: toolhead switch empty for {}s on a paused print "
                 "(lane {}, plugin={}, backup={})",
                 backend_log_tag(),
                 std::chrono::duration_cast<std::chrono::seconds>(now - *head_empty_since_).count(),
                 runout_slot_, has_ifs_vars_ ? var_prefix_ : std::string("none"),
                 backup_state_locked());
    return true;
}

void AmsBackendAd5xIfs::clear_runout_locked(const char* why) {
    head_empty_since_.reset();
    if (!runout_active_) {
        // Not latched, but still clear the cross-backend flag: AmsState reads it
        // on every sync and a stale true would keep the unit-card warning icon lit
        // for a fault that is over.
        system_info_.filament_runout = false;
        return;
    }
    spdlog::info("{} Filament runout cleared ({})", backend_log_tag(), why);
    runout_active_ = false;
    runout_slot_ = -1;
    system_info_.filament_runout = false;
    if (system_info_.action == AmsAction::ERROR) {
        system_info_.action = AmsAction::IDLE;
        set_operation_detail_locked("");
    }
}

bool AmsBackendAd5xIfs::backup_eligible_locked(int slot, int candidate) const {
    if (!valid_slot(slot) || !valid_slot(candidate) || slot == candidate) {
        return false;
    }
    const auto src = static_cast<size_t>(slot);
    if (materials_[src].empty() || colors_[src].empty()) {
        return false; // Nothing to match against; claim nothing.
    }
    const auto lower = [](std::string s) {
        s = helix::text_io::to_lower(s);
        return s;
    };
    const auto idx = static_cast<size_t>(candidate);
    // All three conditions, no partial credit: this is the rule the hint text
    // states, and lessWaste's own switchover is type+colour matched. Offering
    // a "close enough" lane would print the wrong colour.
    return port_presence_[idx] && lower(materials_[idx]) == lower(materials_[src]) &&
           lower(colors_[idx]) == lower(colors_[src]);
}

int AmsBackendAd5xIfs::find_backup_slot_locked(int runout_slot) const {
    for (int i = 0; i < port_count(); ++i) {
        if (backup_eligible_locked(runout_slot, i)) {
            return i;
        }
    }
    return -1;
}

helix::printer::BackupEligibility
AmsBackendAd5xIfs::endless_spool_backup_eligibility(int slot_index, int backup_slot) const {
    using helix::printer::BackupEligibility;
    std::lock_guard<std::mutex> lock(mutex_);
    // Binary on purpose. The firmware matches ffmType and ffmColor exactly, so
    // a lane it will not select is not a choice to offer with a caveat - it is
    // a choice that would silently never fire. No GradeDiffers here.
    return backup_eligible_locked(slot_index, backup_slot) ? BackupEligibility::Eligible
                                                           : BackupEligibility::Incompatible;
}

helix::printer::EndlessSpoolCapabilities AmsBackendAd5xIfs::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    EndlessSpoolCapabilities caps;
    if (!has_ifs_vars_) {
        // Stock zMod's "Infinite Spool Mode" — `ANALOG_PRUTOK`
        // (zmod_ifs.py:cmd_ANALOG_PRUTOK), wired to head_switch_sensor's
        // runout_gcode in ad5x_display_off.cfg. No enable flag — it fires
        // unconditionally on head runout and switches to a slot whose ffmType
        // AND ffmColor both match AND whose port sensor reads present. There is
        // nothing for HelixScreen to write, so FirmwareManaged + ReadOnly.
        // Confirmed from zmod 1.7.1 source and on-device.
        caps.availability = EndlessSpoolAvailability::Available;
        caps.provider = "zmod";
        caps.enabled = EndlessSpoolEnabled::On;
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::FirmwareManaged;
        return caps;
    }

    caps.availability = EndlessSpoolAvailability::Available;
    caps.provider = (var_prefix_ == "bambufy") ? "bambufy" : "lessWaste";
    // Mapped from backup_state_locked() rather than re-derived, so the tri-state
    // the runout log reports and the tri-state the UI renders are one rule.
    // nullopt stays Unknown: flattening it to Off would tell the user no swap
    // will happen when we simply never read the setting.
    switch (backup_state_locked()) {
    case kBackupOn:
        caps.enabled = EndlessSpoolEnabled::On;
        break;
    case kBackupOff:
        caps.enabled = EndlessSpoolEnabled::Off;
        break;
    default:
        caps.enabled = EndlessSpoolEnabled::Unknown;
        break;
    }
    caps.editability = EndlessSpoolEditability::ReadOnly;
    caps.restriction = EndlessSpoolRestriction::PluginReadOnly;
    return caps;
}

std::string AmsBackendAd5xIfs::build_runout_detail_locked() const {
    std::string detail =
        lv_tr("Filament ran out - nothing at the toolhead and the print is paused.");
    detail += " ";
    // The printer refuses RESUME until its toolhead switch reads filament, so
    // the way out has to be said before anything about switchover.
    detail += lv_tr("Load filament to the toolhead, then tap Resume.");
    detail += " ";

    // The "what will switch" suffix is identical across all three modes because
    // the firmware-side rule is identical: ANALOG_PRUTOK (stock zMod) and
    // _RUNOUT_HEAD (lessWaste/bambufy) both require exact material AND exact
    // colour AND port-present. Only the subject of the sentence differs.
    //
    // Each lv_tr() below is a WHOLE sentence with the variable part as `{}`.
    // A fragment with its subject glued on in C++ starts mid-clause ("is
    // installed but ...", "matches."), and no translator can place its verb:
    // German sends the verb to the end of the clause and Japanese reorders the
    // whole thing.
    const auto append_switchover_rule = [&](const std::string& who) {
        detail += fmt::format(lv_tr("{} will switch to a slot whose filament type AND color "
                                    "both match the active spool and whose own port sensor "
                                    "reads filament present."),
                              who);
        const int backup = find_backup_slot_locked(runout_slot_);
        detail += " ";
        if (backup >= 0) {
            detail += fmt::format(lv_tr("{} matches."), helix::ui::lane_label(lane_noun(), backup));
        } else {
            detail += lv_tr("No slot currently matches.");
        }
    };

    if (!has_ifs_vars_) {
        // Stock zMod "Infinite Spool Mode" (ANALOG_PRUTOK) — always on, no toggle.
        append_switchover_rule(lv_tr("Infinite Spool Mode"));
        return detail;
    }

    // i18n: do not translate — plugin names as their authors spell them.
    const std::string plugin_name = (var_prefix_ == "bambufy") ? "bambufy" : "lessWaste";
    if (!ifs_backup_variable_.has_value()) {
        detail += fmt::format(lv_tr("{} is installed, but its Endless Spool setting could not be "
                                    "read - do not count on Endless Spool."),
                              plugin_name);
        return detail;
    }
    if (!*ifs_backup_variable_) {
        detail += fmt::format(lv_tr("{} is installed but its Endless Spool setting is turned off, "
                                    "so nothing will switch on runout."),
                              plugin_name);
        return detail;
    }

    append_switchover_rule(plugin_name);
    return detail;
}

int AmsBackendAd5xIfs::find_first_tool_for_port(int port_1based) const {
    for (int t = 0; t < kToolMapSize; ++t) {
        if (tool_map_[static_cast<size_t>(t)] == port_1based) {
            return t;
        }
    }
    return -1; // No tool mapped to this port
}

void AmsBackendAd5xIfs::recompute_current_slot_locked() {
    // Native ZMOD (no lessWaste/bambufy _IFS_VARS) never populates tool_map_ — it
    // stays all-UNMAPPED, so the active_tool_ -> tool_map_ round-trip below
    // collapses to -1 and current_slot would be pinned at -1 forever, leaving
    // every slot "not loaded" (slot_is_actively_loaded) even with filament
    // demonstrably seated at the toolhead. The IFS_STATUS "Chan" (seated_chan_)
    // is the direct, sensor-backed seated authority there, and it survives a
    // timed-out GET_ZCOLOR (it only updates on a fresh successful read), so it is
    // the correct source for the loaded slot on the native path.
    if (!has_ifs_vars_) {
        system_info_.current_slot = seated_chan_ > 0 ? seated_chan_ - 1 : -1;
        return;
    }
    if (active_tool_ >= 0 && active_tool_ < kToolMapSize) {
        int port = tool_map_[static_cast<size_t>(active_tool_)];
        if (valid_port(port)) {
            system_info_.current_slot = port - 1;
            return;
        }
    }
    system_info_.current_slot = -1;
}

bool AmsBackendAd5xIfs::clear_seated_if_ejected_locked(int slot_index) {
    const int ejected_chan = slot_index + 1;
    if (seated_chan_ != ejected_chan && ffm_channel_ != ejected_chan) {
        return false;
    }
    spdlog::debug("{} Eject lane {}: clearing stale seated pointer "
                  "(seated_chan_={}, ffm_channel_={}) (#1065 row 28)",
                  backend_log_tag(), slot_index, seated_chan_, ffm_channel_);
    seated_chan_ = 0;
    ffm_channel_ = 0;
    recompute_current_slot_locked();
    log_seated_state_locked("eject");
    return true;
}

void AmsBackendAd5xIfs::log_seated_state_locked(const char* where) const {
    std::string ports;
    for (int i = 0; i < port_count(); ++i) {
        ports += (i ? "," : "");
        ports += port_presence_[static_cast<size_t>(i)] ? "1" : "0";
    }
    const bool head_empty_authoritative = head_switch_seen_ && !head_switch_present_;
    spdlog::debug("{} [seated-trace {}] ffm_channel_={} seated_chan_={} current_slot={} "
                  "head_filament_={} head_switch_seen_={} head_switch_present_={} "
                  "head_empty_authoritative={} Ports=[{}]",
                  backend_log_tag(), where, ffm_channel_, seated_chan_, system_info_.current_slot,
                  head_filament_, head_switch_seen_, head_switch_present_, head_empty_authoritative,
                  ports);
}

void AmsBackendAd5xIfs::persist_seated_slot_locked(int slot0) {
    // No store in unit tests / remote-less setups — the in-memory
    // persisted_seated_slot_ still drives this session's restore logic; only the
    // cross-restart durability is skipped. The store call is fire-and-forget; its
    // SaveCallback only logs on failure, so the held mutex_ is never re-entered.
    if (!override_store_)
        return;
    const std::string tag = backend_log_tag();
    if (slot0 >= 0) {
        override_store_->save_seated_slot_async(slot0, [tag, slot0](bool ok, std::string err) {
            if (!ok)
                spdlog::warn("{} failed to persist seated slot {}: {}", tag, slot0, err);
        });
    } else {
        override_store_->clear_seated_slot_async([tag](bool ok, std::string err) {
            if (!ok)
                spdlog::warn("{} failed to clear persisted seated slot: {}", tag, err);
        });
    }
}

bool AmsBackendAd5xIfs::module_owns_seated_lane_locked() const {
    // A lessWaste/bambufy plugin running beside the module owns the tool map
    // and its own swap path, which need not run IFS_LOAD, so ifs_loaded can lag
    // there; the plugin rig keeps following active_channel.
    return ifs_module_live_.load() && !has_ifs_vars_ && module_loaded_.has_value();
}

void AmsBackendAd5xIfs::sync_remembered_lane_to_module_locked() {
    if (!module_owns_seated_lane_locked()) {
        return;
    }
    const int loaded = *module_loaded_;
    const std::optional<int> slot0 = loaded > 0 ? std::optional<int>(loaded - 1) : std::nullopt;
    if (persisted_seated_slot_ == slot0) {
        return;
    }
    persisted_seated_slot_ = slot0;
    persist_seated_slot_locked(slot0.value_or(-1));
}

// ensure_homed_then() provided by AmsSubscriptionBackend

void AmsBackendAd5xIfs::check_action_timeout(bool zmod_change_ending) {
    // Indeterminate ("Working…") detector (#1065). While a phase-tracked
    // load/unload is in flight, if no genuine progress signal (temp-VALUE change,
    // head transition, motion, or phase change) has landed within the short
    // INDETERMINATE_THRESHOLD, the shared main-thread status feed has starved and
    // the live "Heat 225/230" number is frozen — raise the flag so the UI swaps
    // the frozen number for an indeterminate busy state instead of showing what
    // reads as a hang. Gated on phase_tracker_.active (a WE-initiated op with a
    // live step tracker) so external/firmware actions — whose progress clock we
    // don't drive — never false-fire. Distinct from the coarse ERROR budgets
    // below (minutes), which flip a genuinely stuck op to ERROR.
    if (phase_tracker_.active) {
        const auto since_progress = std::chrono::steady_clock::now() - last_phase_progress_time_;
        system_info_.operation_indeterminate =
            since_progress > std::chrono::seconds(kIndeterminateThresholdSeconds);
    } else {
        system_info_.operation_indeterminate = false;
    }

    if (zmod_change_owns_action_) {
        const auto held = std::chrono::steady_clock::now() - action_start_time_;
        if (held >= std::chrono::seconds(kSwapLoadingTimeoutSeconds)) {
            release_zmod_change_locked("END_CHANGE_FILAMENT never ran");
        } else if (zmod_change_in_job_ && !job_holds_machine_now()) {
            release_zmod_change_locked("the job ended mid-change");
        } else if (klipper_busy_now()) {
            zmod_change_saw_busy_ = true;
        } else if (zmod_change_saw_busy_ && !zmod_change_ending) {
            // The change chain is one G-code command, so Klipper going idle
            // means it stopped without reaching END_CHANGE_FILAMENT. Z-Mod's
            // print-start change runs before print_stats leaves standby, so
            // no job end ever covers it (#2086).
            release_zmod_change_locked("Klipper went idle mid-change");
        }
    }

    const AmsAction a = system_info_.action;
    // Cover every non-idle operation phase: the legacy LOADING/UNLOADING plus
    // the synthesized HEATING/CUTTING/PURGING the phase tracker drives. Without
    // this, a phased op that finishes on an intermediate phase (e.g. an
    // inactive-slot native-ZMOD unload that never produces a head transition)
    // would never reset to IDLE.
    if (a != AmsAction::LOADING && a != AmsAction::UNLOADING && a != AmsAction::HEATING &&
        a != AmsAction::CUTTING && a != AmsAction::PURGING) {
        return;
    }

    // HEATING from cold legitimately takes ~158s (longer for high-temp
    // materials), so it gets a longer dedicated budget. PURGING likewise runs
    // well past 90s and its clock is reset on motion-sensor activity (#1065). LOADING with
    // swap_expected gets the extended swap budget so the implicit unload before the load doesn't
    // blow the 90s default. Every other phase has its clock reset on transition (see
    // apply_phase_action_locked) and keeps the short 90s window.
    int limit = kActionTimeoutSeconds;
    if (a == AmsAction::HEATING) {
        limit = kHeatingTimeoutSeconds;
    } else if (a == AmsAction::PURGING) {
        limit = kPurgingTimeoutSeconds;
    } else if (a == AmsAction::LOADING && phase_tracker_.swap_expected) {
        // Belt-and-suspenders for the implicit-unload-before-load case. The
        // primary defence is the head-drop reset in on_head_transition_locked;
        // this covers firmware variants where the head sensor doesn't
        // transition reliably during a swap (a ch4→ch2 swap
        // surfaces the false timeout at 90s).
        limit = kSwapLoadingTimeoutSeconds;
    }
    auto elapsed = std::chrono::steady_clock::now() - action_start_time_;
    if (elapsed >= std::chrono::seconds(limit)) {
        spdlog::warn("{} {} timed out after {}s, surfacing ERROR", backend_log_tag(),
                     ams_action_to_string(system_info_.action),
                     std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
        // Preserve the current operation_detail as the error description so the
        // error-center bridge can show what was happening when the timeout fired.
        std::function<std::string()> what = detail_composer_;
        if (!what && !system_info_.operation_detail.empty()) {
            what = [key = system_info_.operation_detail] {
                return std::string(lv_tr(key.c_str()));
            };
        }
        system_info_.action = AmsAction::ERROR;
        // The op is resolving to ERROR — it is no longer merely "Working…".
        system_info_.operation_indeterminate = false;
        if (phase_tracker_.active) {
            end_phase_tracking_locked();
        }
        if (what) {
            set_composed_detail_locked([what] { return what() + lv_tr(" (timed out)"); });
        } else {
            set_operation_detail_locked(TR_NOOP("Filament operation timed out"));
        }
    }
}

} // namespace helix

#endif // HELIX_HAS_IFS
