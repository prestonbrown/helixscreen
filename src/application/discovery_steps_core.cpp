// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file discovery_steps_core.cpp
 * @brief The reactions to a completed Moonraker discovery that every build runs, the ESP32
 *        firmware included.
 */

#include "ui_panel_filament.h"
#include "ui_panel_print_select.h"
#include "ui_print_start_controller.h"
#include "ui_toast_manager.h"

#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "core/error_reporting.h"
#include "core/update_queue.h"
#include "discovery_steps.h"
#include "hardware_role_registry.h"
#include "json_utils.h"
#include "light_button_config.h"
#include "material_z_offset_state.h"
#include "pa_calibration_run.h"
#include "printer_capabilities_state.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_fan_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "spool_tag_service.h"
#include "standalone_dryer.h"
#include "standard_macros.h"
#include "system/crash_handler.h"
#include "system/telemetry_manager.h"
#include "temp_graph_controller.h"
#include "thermal_rate_model.h"
#include "timelapse_state.h"
#include "tune_change_log.h"
#include "wizard_config_paths.h"
#include "z_offset_persistence.h"

#include <spdlog/spdlog.h>

namespace helix {

bool discovery_print_active(bool subject_active, const nlohmann::json& status) {
    return subject_active || PrinterPrintState::status_indicates_active_print(status);
}

ReportedPrintActivity discovery_print_activity(bool subject_active, const nlohmann::json& status) {
    if (discovery_print_active(subject_active, status)) {
        return ReportedPrintActivity::Active;
    }
    const auto* stats = helix::json_util::find_member(status, "print_stats");
    const auto* state = stats ? helix::json_util::find_member(*stats, "state") : nullptr;
    return state && state->is_string() ? ReportedPrintActivity::Idle
                                       : ReportedPrintActivity::Unknown;
}

namespace {

// Move the snapshot into the API's PrinterState (by-value param), the object ctx.hw
// reads (#799). After this the snapshot is empty: read ctx.hw.
void set_hardware_step(DiscoveryContext& ctx) {
    crash_handler::breadcrumb::note("disc", "pre_set_hw",
                                    static_cast<long>(ctx.snapshot.macros().size()));
    ctx.api.printer_state().set_hardware(std::move(ctx.snapshot));
    crash_handler::breadcrumb::note("disc", "post_set_hw", ctx.n);
    const auto& fans = ctx.hw.fans();
    get_printer_state().fan_state().init_fans(
        fans, FanRoleConfig::from_config(Config::get_instance(), fans), ctx.hw.fan_max_power());
    get_printer_state().fan_state().set_tachometers(ctx.hw.fan_tachometers());
    get_printer_state().fan_state().set_heater_fans(ctx.hw.heater_fans());
    crash_handler::breadcrumb::note("disc", "post_init_fans", static_cast<long>(fans.size()));
}

// Turn on the firmware's own z-offset persistence, at most once per printer and only
// when idle. Some firmwares store the offset themselves and re-apply it at print start
// only when their own setting says to, so with that setting off an adjustment made here
// does not survive. Whether to send, what to send, and recording that it went out all
// live behind claim_persistence_enable() in include/z_offset_persistence.h.
void zoffset_persistence_step(DiscoveryContext& ctx) {
    const std::string enable_gcode = zoffset::persistence_enable_gcode(ctx.hw);
    if (enable_gcode.empty() || !zoffset::claim_persistence_enable(Config::get_instance(), ctx.hw,
                                                                   &ctx.status, ctx.print_active)) {
        return;
    }
    spdlog::info("[ZOffset] Enabling firmware z-offset persistence ({})",
                 zoffset::persistence_provider_name(ctx.hw));
    // Fire-and-forget: callbacks are LOG-ONLY and capture nothing that
    // can dangle, so the background response thread is lifetime-safe.
    ctx.api.execute_gcode(
        enable_gcode, []() { spdlog::info("[ZOffset] Firmware z-offset persistence enabled"); },
        [](const MoonrakerError& err) {
            spdlog::warn("[ZOffset] Failed to enable z-offset persistence: {}", err.message);
            // The claim was recorded before the send so a second
            // discovery could not inject the same gcode. It did not
            // land, so hand the one shot back or this printer is
            // never told for the life of the install. Marshalled:
            // this runs on the response thread and Config is not
            // synchronised.
            ui::queue_update("zoffset_release_claim",
                             []() { zoffset::release_persistence_enable(Config::get_instance()); });
        },
        0, /*silent=*/true, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

// Re-read which per-material Z offset row this printer has; the status replay
// that follows fills its table.
void material_zoffset_step(DiscoveryContext& ctx) {
    // Reset in Print Tune undoes what the user changed during this print.
    tune::ChangeTracker::instance().attach();
    material_zoffset::MaterialZOffsetState::instance().on_discovery(ctx.hw);
}

// Re-read which standalone dryers this printer has; the status replay that follows
// fills their readings.
void standalone_dryers_step(DiscoveryContext& ctx) {
    auto& dryers = standalone_dryer::StandaloneDryerRegistry::instance();
    // The api outlives this printer's session: the registry drops the sender in
    // reset_printer_scope() before the api is destroyed.
    IMoonrakerAPI* api = &ctx.api;
    dryers.set_gcode_sender([api](const std::string& script) {
        api->execute_gcode(
            script, nullptr,
            [script](const MoonrakerError& err) {
                const std::string message = err.message;
                ui::queue_update("standalone_dryer_error", [script, message]() {
                    spdlog::warn("[StandaloneDryer] '{}' failed: {}", script, message);
                    NOTIFY_ERROR("{}: {}", lv_tr("Dryer command failed"), message);
                });
            },
            0, false, nullptr, /*caller_surfaces_errors=*/false);
        return true;
    });
    dryers.on_discovery(ctx.hw);
}

// Talk to the printer's spool tag source; the status replay that follows says whether it
// has one this build reads.
void spool_tags_step(DiscoveryContext& ctx) {
    spool_tags::attach_printer(ctx.api);
}

// Undo what an interrupted pressure-advance run left on the printer. A run this
// app drives can change printer state that only its own restore puts back (the
// stock FlashForge sweep disables the X/Y drivers), and a crash or a lost link
// skips that restore. What to look for, how to tell a stale change from a live
// run, and what to send live behind pacal::check_interrupted_run().
void pa_run_recovery_step(DiscoveryContext& ctx) {
    if (ctx.print_active) {
        return;
    }
    pacal::check_interrupted_run(
        ctx.hw, []() -> IMoonrakerAPI* { return get_moonraker_api(); },
        []() {
            ToastManager::instance().show(
                ToastSeverity::WARNING,
                lv_tr("A pressure advance run was interrupted. The X/Y drivers were released and "
                      "the motion limits and pressure advance reset; home the printer before "
                      "moving it."),
                8000);
        });
}

// Seed temperature graphs from Moonraker's cached history. Fired after init_fans so
// heater/sensor subjects exist.
void temp_graph_seed_step(DiscoveryContext& ctx) {
    TempGraphController::seed_from_moonraker(ctx.client);
}

// Dispatch initial subscription status AFTER init_fans so fan/sensor subjects exist when
// the status data is processed. The initial status is passed from the discovery sequence
// rather than dispatched separately to guarantee ordering. Flagged as a cached snapshot:
// it was captured on the background thread when the subscribe response landed and has
// been carried through the rest of discovery, so it can be seconds stale by the time it
// lands here. Live WebSocket frames have been updating the same state the whole time, so
// this replay must not walk a liveness signal (klippy state) backwards, nor any field a
// live frame has written since the capture: the client drops those, keyed on the
// generation read when the snapshot was captured.
void status_dispatch_step(DiscoveryContext& ctx) {
    if (!ctx.status.empty()) {
        // The replay is stripped of fields live frames wrote; a key's absence means
        // removal only in the snapshot as captured.
        AmsState::instance().drop_unstated_switchers(ctx.status);
        ctx.client.replay_status_snapshot(ctx.status, ctx.status_generation);
    }
}

void software_versions_step(DiscoveryContext& ctx) {
    get_printer_state().set_klipper_version(ctx.hw.software_version());
    get_printer_state().set_moonraker_version(ctx.hw.moonraker_version());
    if (!ctx.hw.os_version().empty()) {
        get_printer_state().set_os_version(ctx.hw.os_version());
    }
}

// Auto-detect printer type if not already set (e.g., fresh install with preset). MUST run
// BEFORE HardwareValidator::validate: otherwise the validator checks the scaffolded
// defaults (fans/part="fan", fans/hotend="heater_fan hotend_fan") against the discovered
// hardware and flags them as missing, even though the preset about to be applied would
// map those slots to the correct device-specific names. Runs even while the wizard is
// active so the preset lands BEFORE the wizard hits its connection / printer-identify
// steps: that is the only path for preset_mode to become true on a fresh install of a
// known printer. auto_detect_and_save self-guards on PRINTER_TYPE already being set, so a
// user's manual pick in the identify step won't be overwritten by a later discovery.
// Reads ctx.hw: the snapshot was moved away, and detection on it would see "0 sensors,
// 0 fans, hostname ''" (#802).
void auto_detect_printer_step(DiscoveryContext& ctx) {
    PrinterDetector::auto_detect_and_save(ctx.hw, Config::get_instance());
}

// The objects-only stage resolved the macro slots without the config or the command
// list, which say whether the printer cleans its nozzle with a command of its own.
// After auto_detect_printer: the shipped sequences are keyed on the type.
void standard_macros_step(DiscoveryContext& ctx) {
    StandardMacros::instance().init(ctx.hw, get_saved_printer_type());
}

// Auto-heal + persist heater roles (batched single save, symmetry with fan roles above).
// Ensures the validator sees resolved heater names so it does not emit a toast every boot
// for a stale saved role that has a confident replacement.
void heal_heater_roles_step(DiscoveryContext& ctx) {
    heal_heater_roles(Config::get_instance(), ctx.hw.heaters());
}

// Fetch safety limits and build volume from Klipper config (stepper ranges,
// min_extrude_temp, max_temp, etc.). Runs for ALL discovery completions (normal startup
// AND post-wizard) so callers need not duplicate it.
void safety_limits_step(DiscoveryContext& ctx) {
    IMoonrakerAPI* api_ptr = &ctx.api;
    api_ptr->update_safety_limits_from_printer(
        [api_ptr]() {
            // A copy: the panel reads it later, on the main thread.
            const SafetyLimits limits = api_ptr->get_safety_limits();

            ui::queue_update("discovery_steps::safety_limits_step", [limits]() {
                get_global_filament_panel().set_limits(limits);
                spdlog::debug("[Application] Safety limits propagated to panels");
            });

            // Archetype-based thermal rate defaults from the build volume, and the
            // hardware profile, once the build volume is in. Both read the main
            // thread's discovery, and the API queued its build volume ahead of this.
            ui::queue_update("discovery_steps::safety_limits_step", []() {
                PrinterState& ps = get_printer_state();
                ThermalRateManager::instance().apply_archetype_defaults(
                    ps.get_discovery().build_volume().x_max, ps.profile_state().printer_type());
                TelemetryManager::instance().record_hardware_profile();
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[Application] Failed to fetch safety limits: {}", err.message);
            // Record hardware profile anyway, just without build volume
            ui::queue_update("discovery_steps::safety_limits_step_failed",
                             []() { TelemetryManager::instance().record_hardware_profile(); });
        });
}

// The plugin's self-report, applied to PrinterState. An empty info is an absent plugin.
void apply_helix_plugin_info(const helix::HelixPluginInfo& info) {
    get_printer_state().set_helix_plugin_link_dir(info.symlink_dir);
    get_printer_state().set_helix_plugin_version(info.version);
    get_printer_state().set_helix_plugin_features(info.features,
                                                  helix::FeatureAnnounce::NewConnection);
    // A plugin set to enabled: False serves nothing: it reads as not installed.
    get_printer_state().set_helix_plugin_disabled(info.present && !info.available);
    get_printer_state().set_helix_plugin_installed(info.available);
}

// Detects the helix_print plugin during discovery (not UI-initiated) so plugin status is
// known early for UI gating.
void helix_plugin_check_step(DiscoveryContext& ctx) {
    ctx.api.job().check_helix_plugin(
        apply_helix_plugin_info,
        // IJobAPI::check_helix_plugin answers an absent plugin through on_result; an error
        // here reads the same way.
        [](const MoonrakerError&) { apply_helix_plugin_info(helix::HelixPluginInfo{}); });
}

// Fetch job queue now that WebSocket is actually connected.
void job_queue_fetch_step(DiscoveryContext& ctx) {
    if (ctx.job_queue_state) {
        ctx.job_queue_state->fetch();
    }
}

// Replay a tool-map restore an earlier session persisted but did not deliver. Decided on
// this discovery's own status: the print subjects have not been updated from it yet, and
// a restore sent under a running print re-routes it.
void pending_remap_recovery_step(DiscoveryContext& ctx) {
    ::print_start_controller_for(get_printer_state(), &ctx.api)
        .recover_pending_remap(discovery_print_activity(ctx.print_active, ctx.status));
}

// Put back a timelapse mode a Hyperlapse-for-this-print switch changed and an earlier
// session did not restore, decided on this discovery's own status like the remap above.
void timelapse_mode_restore_step(DiscoveryContext& ctx) {
    TimelapseState::instance().settle_mode_restore(
        discovery_print_activity(ctx.print_active, ctx.status));
}

void settle_light_buttons_step(DiscoveryContext&) {
    settle_light_buttons();
}

// Last, so whatever persists a decision based on the capability subjects waits until every
// step above has written them.
void hardware_discovered_step(DiscoveryContext& ctx) {
    ctx.api.printer_state().capabilities_state().set_hardware_discovered(true);
}

constexpr DiscoveryStep kCoreSteps[] = {
    {"set_hardware", false, set_hardware_step, nullptr},
    {"zoffset_persistence", false, zoffset_persistence_step, nullptr},
    {"material_zoffset", false, material_zoffset_step, nullptr},
    {"standalone_dryers", false, standalone_dryers_step, nullptr},
    {"spool_tags", false, spool_tags_step, nullptr},
    {"pa_run_recovery", false, pa_run_recovery_step, nullptr},
    {"temp_graph_seed", false, temp_graph_seed_step, nullptr},
    {"status_dispatch", false, status_dispatch_step, "post_status_dispatch"},
    {"software_versions", false, software_versions_step, nullptr},
    {"auto_detect_printer", true, auto_detect_printer_step, nullptr},
    {"standard_macros", false, standard_macros_step, nullptr},
    {"heal_heater_roles", true, heal_heater_roles_step, nullptr},
    {"safety_limits", false, safety_limits_step, nullptr},
    {"helix_plugin_check", false, helix_plugin_check_step, nullptr},
    {"job_queue_fetch", false, job_queue_fetch_step, nullptr},
    {"pending_remap_recovery", false, pending_remap_recovery_step, nullptr},
    {"timelapse_mode_restore", false, timelapse_mode_restore_step, nullptr},
    {"settle_light_buttons", false, settle_light_buttons_step, nullptr},
    {"hardware_discovered", false, hardware_discovered_step, nullptr},
};

} // namespace

DiscoveryStepRange discovery_core_steps() {
    return {std::begin(kCoreSteps), std::end(kCoreSteps)};
}

void run_discovery_steps(DiscoveryStepRange steps, DiscoveryContext& ctx) {
    for (const DiscoveryStep& step : steps) {
        if (!step.only_when_hw_changed || ctx.hw_changed) {
            step.run(ctx);
        }
        if (step.breadcrumb) {
            crash_handler::breadcrumb::note("disc", step.breadcrumb, ctx.n);
        }
    }
}

} // namespace helix
