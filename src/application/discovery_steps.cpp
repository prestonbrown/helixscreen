// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file discovery_steps.cpp
 * @brief The desktop-only reactions to a completed Moonraker discovery, run after the core
 *        steps in discovery_steps_core.cpp.
 */

#include "discovery_steps.h"

#include "ui_calibration_run_overlay.h"
#include "ui_emergency_stop.h"
#include "ui_lock_screen.h"
#include "ui_nav.h"
#include "ui_panel_bed_mesh.h"
#include "ui_panel_calibration_zoffset.h"
#include "ui_settings_about.h"
#include "ui_wizard.h"

#include "app_globals.h"
#include "chamber_light_sleep_wiring.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "filament_temperature_source.h"
#include "hardware_setup_prompter.h"
#include "hardware_validator.h"
#include "lane_pa_applier.h"
#include "nozzle_size.h"
#include "power_device_state.h"
#include "printer_calibration_state.h"
#include "printer_hardware_validation_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "remote_screen_service.h"
#include "sensor_state.h"
#include "settings_manager.h"
#include "spoolman_active_spool_sync.h"
#include "system/telemetry_manager.h"
#include "system/update_checker.h"
#include "timelapse_small_host.h"
#include "timelapse_state.h"
#include "wizard_step_logic.h"

#include <spdlog/spdlog.h>

using namespace helix;

namespace helix {

namespace {

// The app started successfully: clear the self-update sentinel and listen for Moonraker
// finishing an update of HelixScreen.
void update_checker_connected_step(DiscoveryContext& ctx) {
    UpdateChecker::instance().on_connected(ctx.client);
}

// Fetch print hours now that connection is live, and refresh on job changes.
void about_print_hours_step(DiscoveryContext& ctx) {
    settings::get_about_settings_overlay().attach_print_hours(ctx.client);
}

// Which commands the printer registers decides how a nozzle size is changed.
void nozzle_command_probe_step(DiscoveryContext& ctx) {
    nozzle_size::probe_size_command(ctx.client);
}

void timelapse_events_step(DiscoveryContext& ctx) {
    TimelapseState::instance().attach(ctx.client);
}

// A printer too small to render a video gets moonraker-timelapse's auto-render turned off once.
void timelapse_small_host_step(DiscoveryContext& ctx) {
    timelapse::small_host_autorender().apply_to_printer(ctx.print_active);
}

void power_sensor_subscribe_step(DiscoveryContext& ctx) {
    PowerDeviceState::instance().subscribe(ctx.api);
    SensorState::instance().subscribe(ctx.api);
}

// Pay off a hardware snapshot the wizard deferred because Klipper was down during setup
// (#1160). Everything discovered now was present all along, so accepting it BEFORE
// validate() keeps this first successful discovery clean instead of reporting every fan,
// filament sensor and LED as newly appeared. The marker itself is cleared only once the
// user answers the offer in the prompt step, so a session killed before answering still
// gets asked next boot.
void acknowledge_deferred_hardware_step(DiscoveryContext& ctx) {
    ctx.hardware_setup_deferred = wizard_hardware_setup_deferred(Config::get_instance());
    if (ctx.hardware_setup_deferred && !Config::get_instance()->is_wizard_required() &&
        !is_wizard_active()) {
        size_t accepted =
            HardwareValidator::acknowledge_discovered_hardware(Config::get_instance(), ctx.hw);
        spdlog::info("[Application] Deferred wizard hardware snapshot written "
                     "({} object(s) accepted)",
                     accepted);
    }
}

// Hardware validation: record this discovery into the hardware inventory and classify
// it. Uses the post-preset config so preset-mapped fan/heater names are judged against
// discovery, not the pre-preset scaffolded defaults. Runs on every discovery; the notice
// repeats nothing on a reconnect, since what is new is new once and what is not found
// is told once per boot.
void validate_hardware_step(DiscoveryContext& ctx) {
    HardwareValidator validator;
    auto validation_result = validator.validate(Config::get_instance(), ctx.hw);
    get_printer_state().hardware_validation_state().set_hardware_validation_result(
        validation_result);
    if (!Config::get_instance()->is_wizard_required() && !is_wizard_active()) {
        validator.notify_user(validation_result);
    }
}

void hardware_prompts_step(DiscoveryContext& ctx) {
    ctx.prompter->run_discovery_prompts(ctx.hw, ctx.hw_changed, ctx.print_active,
                                        ctx.hardware_setup_deferred);
}

// record_session always runs (it counts sessions, including reconnects). The settings and
// memory snapshots capture a fingerprint of the current config + heap state, and would
// just re-record identical data on a reconnect with unchanged hardware.
// hardware_profile is deferred until the build volume is fetched.
void telemetry_step(DiscoveryContext& ctx) {
    TelemetryManager::instance().record_session();
    if (ctx.hw_changed) {
        TelemetryManager::instance().record_settings_snapshot();
        TelemetryManager::instance().record_memory_snapshot("session_start");
    }
}

// Mirror Moonraker's active Spoolman spool onto the external slot and the active tool,
// now and whenever it changes.
void spoolman_sync_step(DiscoveryContext& ctx) {
    spoolman_sync::attach(ctx.client, ctx.api.spoolman());
    // The lane's own pressure advance applies where a lane starts feeding, with or without
    // Spoolman.
    helix::lane_pa::applier().attach();
}

// Start automatic update checks (15s initial delay, then every 24h).
void auto_update_check_step(DiscoveryContext&) {
    UpdateChecker::instance().start_auto_check();
}

// Bring moonraker.conf's update channel back in line with the app's. Every connect
// runs it, so an install whose stanza drifted heals without a channel change.
void moonraker_update_channel_step(DiscoveryContext&) {
    UpdateChecker::instance().sync_moonraker_channel();
}

/// Watches manual_probe.is_active for a calibration to open Z Offset for.
struct ManualProbeWatch {
    IMoonrakerAPI* api = nullptr;
    lv_obj_t* screen = nullptr;
    /// Kept across connects: one calibration opens the page once, however often
    /// discovery runs while it goes on.
    int was_active = 0;
    ObserverGuard observer;
    ObserverGuard idle_observer;
};

ManualProbeWatch& manual_probe_watch() {
    static ManualProbeWatch watch;
    return watch;
}

/// A routine that probes several points drops is_active between them while its moves
/// keep idle_timeout "Printing". It is over once neither is busy: idle_timeout alone
/// also reads "Ready" while a point waits for the user.
void end_probe_routine_if_over() {
    auto& calibration = get_printer_state().calibration_state();
    if (lv_subject_get_int(calibration.get_manual_probe_active_subject()) == 0 &&
        lv_subject_get_int(calibration.get_idle_timeout_printing_subject()) == 0) {
        get_global_zoffset_cal_panel().forget_dismissed_probe();
    }
}

/// Whether something of the app's own is calibrating, so a manual probe is its own.
bool app_calibration_running() {
    const auto* run = lazy_global_if_exists<ui::CalibrationRunOverlay>();
    auto* mesh = lazy_global_if_exists<BedMeshPanel>();
    return EmergencyStopOverlay::instance().machine_busy() || (run && run->run_pending()) ||
           (mesh && mesh->calibration_running());
}

/// Opens Z Offset Calibration for a manual probe that has just become active: at
/// connect, or started from Mainsail, a console or a macro while the app runs.
/// Klipper's status does not say which command is probing.
void open_for_manual_probe(ManualProbeWatch& watch) {
    auto& ps = get_printer_state();
    auto& panel = get_global_zoffset_cal_panel();
    if (ps.profile_state().z_offset_cal_refused() || !panel.accept_suits_any_probe()) {
        // Accepting there ends in an offset the printer drops or mixes up between
        // heads; the firmware's own calibration can be what is probing.
        spdlog::info("[Application] Manual probe active, not opening Z-Offset Calibration: "
                     "its Accept is wrong for this printer");
        return;
    }
    const bool open = panel.get_root() && helix::nav::is_in_stack(panel.get_root());
    if (open || panel.external_probe_dismissed() || app_calibration_running() ||
        is_wizard_active() || ui::LockScreenOverlay::instance().is_visible() ||
        job_holds_machine(ps.print_state().get_print_lifecycle())) {
        spdlog::debug("[Application] Manual probe active, leaving the screen as it is");
        return;
    }
    spdlog::info("[Application] Manual probe active, opening Z-Offset Calibration");
    panel.set_api(watch.api);
    panel.show(watch.screen);
}

// The first value seen is a manual probe already running at connect. Deferred, as
// status updates from the subscription response are queued and may not have landed.
void manual_probe_autoopen_step(DiscoveryContext& ctx) {
    auto& ps = get_printer_state();
    auto& watch = manual_probe_watch();
    watch.api = &ctx.api;
    watch.screen = ctx.screen;
    watch.observer = ui::observe<int>(
        ps.calibration_state().get_manual_probe_active_subject(), &watch,
        [](ManualProbeWatch* self, int active) {
            const bool started = active == 1 && self->was_active == 0;
            self->was_active = active;
            end_probe_routine_if_over();
            if (started) {
                open_for_manual_probe(*self);
            }
        },
        ps.get_subjects_lifetime());
    std::shared_ptr<bool> idle_lifetime;
    lv_subject_t* idle = ps.calibration_state().get_idle_timeout_printing_subject(idle_lifetime);
    watch.idle_observer = ui::observe<int>(
        idle, &watch, [](ManualProbeWatch*, int) { end_probe_routine_if_over(); }, idle_lifetime);
}

// Per-filament operation temperatures are static firmware data kept in files, not
// status, so the one read belongs at connect time. No-ops on a printer whose firmware
// keeps none.
void filament_temperatures_step(DiscoveryContext& ctx) {
    filament_temps::capture_on_connect(ctx.api.transfers(), ctx.hw);
}

// Re-decide the screen server's mode for this printer (its Moonraker may be on another
// host) and keep Moonraker's webcam list in step, refreshing the LAN address an
// absolute entry carries.
void remote_screen_webcam_step(DiscoveryContext&) {
    RemoteScreenService::instance().apply_settings();
}

// Point the firmware's display sleep reports at this session's printer, now that its
// firmware is known, and send a wake owed to it from before the reconnect (#2344).
void chamber_light_sleep_step(DiscoveryContext& ctx) {
    bind_chamber_light_sleep(ctx.api.printer_state(),
                             Config::get_instance()->get_active_printer_id());
}

constexpr DiscoveryStep kTailSteps[] = {
    {"update_checker_connected", false, update_checker_connected_step, nullptr},
    {"about_print_hours", false, about_print_hours_step, nullptr},
    {"nozzle_command_probe", false, nozzle_command_probe_step, nullptr},
    {"timelapse_events", false, timelapse_events_step, nullptr},
    {"timelapse_small_host", false, timelapse_small_host_step, nullptr},
    {"power_sensor_subscribe", false, power_sensor_subscribe_step, "post_subscribe"},
    {"acknowledge_deferred_hardware", false, acknowledge_deferred_hardware_step, nullptr},
    {"validate_hardware", false, validate_hardware_step, "post_validate"},
    {"hardware_prompts", false, hardware_prompts_step, nullptr},
    {"telemetry", false, telemetry_step, "post_telemetry"},
    {"spoolman_sync", false, spoolman_sync_step, nullptr},
    {"auto_update_check", false, auto_update_check_step, nullptr},
    {"moonraker_update_channel", false, moonraker_update_channel_step, nullptr},
    {"filament_temperatures", false, filament_temperatures_step, nullptr},
    {"remote_screen_webcam", false, remote_screen_webcam_step, nullptr},
    {"manual_probe_autoopen", false, manual_probe_autoopen_step, nullptr},
    {"chamber_light_sleep", false, chamber_light_sleep_step, nullptr},
};

} // namespace

DiscoveryStepRange discovery_tail_steps() {
    return {std::begin(kTailSteps), std::end(kTailSteps)};
}

} // namespace helix
