// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "helix_test_fixture.h"

#include "ui_ams_edit_overlay.h"
#include "ui_ams_lane_pull_out_modal.h"
#include "ui_ams_pause_countdown.h"
#include "ui_ams_sidebar.h"
#include "ui_ams_statistics_watch.h"
#include "ui_animations_pref.h"
#include "ui_insert_notice.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_notification_history.h"
#include "ui_overlay_open_trace.h"
#include "ui_test_utils.h"
#include "ui_toast_manager.h"

#include "active_theme.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "audio_settings_manager.h"
#include "bed_mesh_state.h"
#include "board_identity.h"
#include "config.h"
#include "core/http_executor.h"
#include "core/observer_guard.h"
#include "core/static_subject_registry.h"
#include "core/temp_unit_subject.h"
#include "core/temperature_units.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "fault_surface_correlation.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "filament_slot_override_store.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "hv/hlog.h"
#include "lane_source_store.h"
#include "led/led_controller.h"
#include "logging_init.h"
#include "lvgl_log_handler.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "moonraker_liveness.h"
#include "panel_widget_manager.h"
#include "pending_startup_warnings.h"
#include "post_op_cooldown_manager.h"
#include "printer_discovery.h"
#include "printer_image_manager.h"
#include "printer_print_state.h"
#include "region_defaults.h"
#include "rpc_error_correlation.h"
#include "runtime_config.h"
#include "safety_settings_manager.h"
#include "screensaver_build_depth.h"
#include "screensaver_canvas.h"
#include "screensaver_registry.h"
#include "sensor_manager.h"
#include "settings_manager.h"
#include "sound_manager.h"
#include "spool_tag_service.h"
#include "standard_macros.h"
#include "standing_print_options.h"
#include "system/crash_error_log_sink.h"
#include "system_settings_manager.h"
#include "target_tool.h"
#include "test_helpers/ams_state_test_access.h"
#include "test_helpers/config_test_access.h"
#include "test_helpers/emergency_stop_test_access.h"
#include "test_helpers/filament_sensor_manager_test_access.h"
#include "test_helpers/layout_manager_test_access.h"
#include "test_helpers/navigation_manager_test_access.h"
#include "test_helpers/pending_object_deletes.h"
#include "test_helpers/print_control_buttons_test_access.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/test_sandbox.h"
#include "test_helpers/tips_manager_test_access.h"
#include "theme_loader.h"
#include "theme_manager.h"
#include "thermal_rate_model.h"
#include "thumbnail_cache.h"
#include "tool_heads_model.h"
#include "tool_state.h"
#include "ui/ui_widget_helpers.h"
#include "xml_registration.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>

#include "hv/json.hpp"

namespace {
// Force SDL's dummy audio driver for the WHOLE test binary, before any code can
// open a real device. SoundManager::create_backend() unconditionally constructs
// an SDLSoundBackend in HELIX_DISPLAY_SDL builds; on a developer box with a live
// PulseAudio/ALSA server, SDL_OpenAudioDevice() spins up a callback thread that
// can stall and wedge the long-running [slow] suite — the main thread then
// blocks on a futex at a non-deterministic point (looks like a random test
// hanging). CI runners have no audio device, so SDL_OpenAudioDevice() fast-fails
// and the singleton falls back; the dummy driver makes the suite behave that way
// everywhere instead of depending on the host's audio stack. This is a static
// initializer so it runs before main() — before the first SoundManager access.
// overwrite=0 lets a developer opt back into a real driver by exporting
// SDL_AUDIODRIVER themselves.
struct ForceDummyAudioDriver {
    ForceDummyAudioDriver() {
        ::setenv("SDL_AUDIODRIVER", "dummy", /*overwrite=*/0);
    }
};
const ForceDummyAudioDriver g_force_dummy_audio_driver;

// Force SDL's dummy VIDEO driver too. This is load-bearing, not preventative:
// the GL-fallback test drives GCodeGLESRenderer::init_gl() into
// SDL_CreateWindow, and SDL2 self-initializes video there. Without the dummy
// driver that call succeeds on a developer's GL desktop and the test's whole
// premise -- that GL init fails -- evaporates. It also keeps any future test
// reaching display creation (DisplayBackendSDL -> lv_sdl_window_create) from
// opening a real "HelixScreen" window on whatever desktop the run lands on, a
// behavior CI can never catch because its runners have no display server.
// Same placement and escape hatch as the audio twin above.
struct ForceDummyVideoDriver {
    ForceDummyVideoDriver() {
        ::setenv("SDL_VIDEODRIVER", "dummy", /*overwrite=*/0);
    }
};
const ForceDummyVideoDriver g_force_dummy_video_driver;

// Create libhv's default logger before main(), while this is the only thread.
// libhv creates it lazily, with no lock, on its first log call
// (hv_default_logger() in lib/libhv/base/hlog.c), and every hloop_new() logs.
// A fixture that starts a libhv server (whose loop thread builds an event loop)
// and then an event loop of its own on the main thread, as the first libhv user
// in the process, sends both threads into that first call at once: both may
// create a logger, and both run logger_create()'s timezone setup (tzset(),
// gmtime()'s shared buffer, the static gmtoff) together (ThreadSanitizer, #2177). The app creates
// it in logging::init_early().
struct CreateLibhvLogger {
    CreateLibhvLogger() : logger(hv_default_logger()) {}
    logger_t* logger;
};
const CreateLibhvLogger g_create_libhv_logger;

namespace fs = std::filesystem;

// Per-process sandbox for everything the test binary persists.
//
// Created before main() so no static initializer or first-touch Meyer's
// singleton can cache a real config path ahead of us. Torn down at exit.
//
// What this closes, measured on this repo before the change: a full
// `make test-run` DELETED and rewrote the developer's real
// $HOME/.helixscreen/settings.json.backup and helixscreen.env.backup on every
// run. Mechanism: test_external_spool.cpp and
// test_consumption_sink.cpp remove the fallback backups to stop
// Config::init() restoring stale data over their temp config, then init() —
// which unconditionally writes a rolling backup — recreates them from test
// defaults. The rolling-backup tiers (/var/lib/helixscreen, $HOME/.helixscreen)
// are resolved independently of HELIX_CONFIG_DIR and of the config path, so
// the only way to keep a test off them is to redirect the tiers themselves.
//
// NOT redirected here: HELIX_CONFIG_DIR. That var is not a sandbox switch —
// Config::init() treats it as an authoritative override that REPLACES the
// directory of whatever path the caller passed, keeping only the filename.
// Setting it process-wide silently rewrites every `config.init(<my temp
// path>)` in the suite to the same file (measured: 34 failing assertions in
// test_config.cpp + test_display_manager.cpp). Path-shaped isolation is done
// per-subsystem instead — see reset_config_singleton().
struct ConfigSandbox {
    std::string dir;

    ConfigSandbox() {
        std::error_code ec;
        // Prefer tmpfs. Config::save() fsyncs the temp file AND the parent
        // directory, so on a disk-backed /tmp every save() in the suite costs two
        // real disk syncs (about 10s of an 82s run). On tmpfs they are free.
        // pid keeps the parallel Catch2 shards from sharing a sandbox; a run that
        // dies leaves it for the next run's startup sweep (test_main.cpp).
        fs::path base = fs::path(helix::test::config_sandbox_base()) /
                        (helix::test::kConfigSandboxPrefix + std::to_string(::getpid()));
        fs::remove_all(base, ec);
        fs::create_directories(base / "state", ec);
        fs::create_directories(base / "backup", ec);
        dir = base.string();

        // The user filament overlay resolves to the same relative "config" dir.
        // MaterialSettingsManager writes it on every override change.
        helix::printer::detail::user_overlay_dir_ref() = dir;

        apply();
    }

    // Re-point the rolling-backup tiers at the sandbox. Called per test as well
    // as at construction: several tests legitimately move these refs and then
    // "restore" them by RECOMPUTING $HOME/.helixscreen rather than by putting
    // back what was there, which would otherwise silently un-sandbox every
    // later test in the shard.
    void apply() const {
        app_constants::update::detail::state_dir_ref() = dir + "/state";
        app_constants::update::detail::backup_fallback_dir_ref() = dir + "/backup";
        app_constants::update::detail::legacy_self_restart_sentinel_ref() =
            dir + "/helixscreen_self_restart";
    }

    ~ConfigSandbox() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};
const ConfigSandbox g_config_sandbox;

/// The default logger as the process first saw it. A case that raises the
/// level for its own output leaves the next case logging at a different
/// threshold, so a case that reads back an info line finds nothing. The
/// pointer goes back too when a case left another logger installed, which no
/// case may do while a worker thread can log (test_helpers/log_capture.h).
void restore_default_logger() {
    struct Baseline {
        std::shared_ptr<spdlog::logger> logger = spdlog::default_logger();
        spdlog::level::level_enum level = logger->level();
        std::vector<spdlog::sink_ptr> sinks = logger->sinks();
    };
    static const Baseline baseline;

    if (spdlog::default_logger() != baseline.logger) {
        spdlog::set_default_logger(baseline.logger);
    }
    if (baseline.logger->level() != baseline.level) {
        baseline.logger->set_level(baseline.level);
    }
    if (baseline.logger->sinks() != baseline.sinks) {
        baseline.logger->sinks() = baseline.sinks;
    }
}

} // namespace

namespace helix::test {

logger_s* libhv_logger_created_before_main() {
    return g_create_libhv_logger.logger;
}

const std::string& config_sandbox_dir() {
    return g_config_sandbox.dir;
}

void reset_config_singleton() {
    g_config_sandbox.apply();

    // The rolling-backup tiers are shared by the whole process. A backup one
    // case wrote would otherwise be what the next case's first-boot init()
    // restores from, so every case starts with both tiers empty.
    std::error_code backup_ec;
    std::filesystem::remove_all(config_sandbox_dir() + "/state", backup_ec);
    std::filesystem::remove_all(config_sandbox_dir() + "/backup", backup_ec);

    // A test that wrote the overlay leaves its types merged into the material
    // table; drop both so the next test sees only the shipped types.
    helix::printer::detail::user_overlay_dir_ref() = config_sandbox_dir();
    std::error_code overlay_ec;
    if (std::filesystem::remove(config_sandbox_dir() + "/user_filaments.json", overlay_ec)) {
        filament::reload_materials();
    }

    // FilamentSlotOverrideStore's offline fallback reads this file when the
    // Moonraker DB round-trip never answers, so a record an earlier backend case
    // cached would come back as the "offline" overrides of an unrelated store.
    std::filesystem::remove(config_sandbox_dir() + "/filament_slot_overrides.json", overlay_ec);

    helix::Config* cfg = helix::Config::get_instance();
    helix::ConfigTestAccess::path(*cfg) = config_sandbox_dir() + "/settings.json";
    helix::ConfigTestAccess::data(*cfg) = nlohmann::json::object();
    helix::ConfigTestAccess::active_printer_id(*cfg).clear();
    helix::ConfigTestAccess::read_only_mode(*cfg) = false;
    cfg->set_writes_shared_backups(true);

    // Drop any file a previous test's save() left behind, so a test that
    // re-init()s the singleton at this path sees a fresh install.
    std::error_code ec;
    std::filesystem::remove(helix::ConfigTestAccess::path(*cfg), ec);
}

} // namespace helix::test

namespace {

// The theme as the first theme init established it. Where none has run in the
// process, recorded stays false and restore_theme() puts no theme back, only
// the flags a fresh process starts with.
struct ThemeBaseline {
    helix::ThemeData theme;
    bool palette_dark = true; // ThemeManager's own default before any init
    bool dark = false;        // the theme manager's C API default
    bool glass = false;
    // The palette manager's two palettes, which a case can replace outright
    // (ThemeManager::set_palettes) without touching the theme or the mode.
    ThemePalette light_palette;
    ThemePalette dark_palette;
    bool recorded = false;
};

ThemeBaseline& theme_baseline() {
    static ThemeBaseline baseline;
    return baseline;
}

// Where ScopedNoThemeBaseline keeps the noted baseline for the length of its life.
ThemeBaseline& held_theme_baseline() {
    static ThemeBaseline held;
    return held;
}

bool same_theme(const helix::ThemeData& a, const helix::ThemeData& b) {
    for (size_t i = 0; i < 16; ++i) {
        if (a.dark.at(i) != b.dark.at(i) || a.light.at(i) != b.light.at(i)) {
            return false;
        }
    }
    const auto& pa = a.properties;
    const auto& pb = b.properties;
    return a.name == b.name && a.filename == b.filename &&
           std::tie(pa.border_radius_size, pa.border_width, pa.border_opacity, pa.shadow_intensity,
                    pa.shadow_opa, pa.shadow_offset_y, pa.handle_style, pa.handle_color,
                    pa.widget_spacing, pa.card_style, pa.button_style, pa.progress_style,
                    pa.background_style, pa.card_corners, pa.small_text, pa.button_radius_size,
                    a.dark.temps, a.light.temps) ==
               std::tie(pb.border_radius_size, pb.border_width, pb.border_opacity,
                        pb.shadow_intensity, pb.shadow_opa, pb.shadow_offset_y, pb.handle_style,
                        pb.handle_color, pb.widget_spacing, pb.card_style, pb.button_style,
                        pb.progress_style, pb.background_style, pb.card_corners, pb.small_text,
                        pb.button_radius_size, b.dark.temps, b.light.temps);
}

// Every field a theme sets. glass and dark are the manager's own flags,
// restored through set_glass() and set_dark_mode().
bool same_palette(const ThemePalette& a, const ThemePalette& b) {
    const lv_color_t ThemePalette::*const colors[] = {
        &ThemePalette::screen_bg,   &ThemePalette::overlay_bg,  &ThemePalette::card_bg,
        &ThemePalette::elevated_bg, &ThemePalette::border,      &ThemePalette::text,
        &ThemePalette::text_muted,  &ThemePalette::text_subtle, &ThemePalette::primary,
        &ThemePalette::secondary,   &ThemePalette::tertiary,    &ThemePalette::info,
        &ThemePalette::success,     &ThemePalette::warning,     &ThemePalette::danger,
        &ThemePalette::focus};
    for (const auto color : colors) {
        if (!lv_color_eq(a.*color, b.*color)) {
            return false;
        }
    }
    return std::tie(a.border_radius, a.button_radius, a.border_width, a.border_opacity,
                    a.shadow_width, a.shadow_opa, a.shadow_offset_y, a.button_style,
                    a.progress_style, a.background_style, a.card_corners) ==
           std::tie(b.border_radius, b.button_radius, b.border_width, b.border_opacity,
                    b.shadow_width, b.shadow_opa, b.shadow_offset_y, b.button_style,
                    b.progress_style, b.background_style, b.card_corners);
}

} // namespace

namespace helix::test {

void note_theme_baseline() {
    ThemeBaseline& baseline = theme_baseline();
    if (baseline.recorded) {
        return;
    }
    baseline.theme = helix::active_theme();
    baseline.palette_dark = ThemeManager::instance().is_dark_mode();
    baseline.dark = theme_manager_is_dark_mode();
    baseline.glass = ThemeManager::instance().is_glass();
    baseline.light_palette = ThemeManager::instance().light_palette();
    baseline.dark_palette = ThemeManager::instance().dark_palette();
    baseline.recorded = true;
}

void restore_theme() {
    const ThemeBaseline& baseline = theme_baseline();
    // The flags first: ending a preview re-applies the palette it interrupted.
    if (helix::theme_preview_active()) {
        helix::theme_end_preview();
    }
    auto& palettes = ThemeManager::instance();
    if (palettes.is_previewing()) {
        palettes.cancel_preview();
    }

    // Where no theme init ran in this process there is no theme to put back:
    // the one held here by default is what no process started with, and a
    // theme a case applied since is the one to leave standing. The flags below
    // still go back to a fresh process's.
    if (baseline.recorded) {
        if (!same_theme(helix::active_theme(), baseline.theme) ||
            theme_manager_is_dark_mode() != baseline.dark) {
            // The one door that moves both records of the mode, the C API's and
            // the palette manager's, and registers the theme's colors again.
            theme_manager_apply_theme(baseline.theme, baseline.dark);
        }
        if (!same_palette(palettes.light_palette(), baseline.light_palette) ||
            !same_palette(palettes.dark_palette(), baseline.dark_palette)) {
            palettes.set_palettes(baseline.light_palette, baseline.dark_palette);
        }
    }
    if (palettes.is_dark_mode() != baseline.palette_dark) {
        palettes.set_dark_mode(baseline.palette_dark);
    }
    palettes.set_glass(baseline.glass);
}

ScopedNoThemeBaseline::ScopedNoThemeBaseline() {
    held_theme_baseline() = theme_baseline();
    // What the baseline is where no theme init has run: nothing noted, and the
    // flags a fresh process starts with.
    theme_baseline() = ThemeBaseline{};
}

ScopedNoThemeBaseline::~ScopedNoThemeBaseline() {
    // A theme init inside the stretch notes what stands there as its baseline.
    theme_baseline() = held_theme_baseline();
    restore_theme();
}

} // namespace helix::test

HelixTestFixture::HelixTestFixture()
    : observer_epoch_at_entry_(ObserverGuard::invalidation_epoch()) {
    // Tests opt into strict L081 detection: any bg-thread tok.expired() check
    // while alive aborts the run instead of just warning. Production stays
    // at warn. See include/async_lifetime_guard.h.
    helix::internal::set_strict_bg_check(true);
    // Tests also opt into strict overlay-registration detection: any
    // push_overlay() on a widget that was never registered (so on_deactivate()
    // would never fire on dismiss) aborts instead of just warning. Production
    // stays at warn. See NavigationManager::set_overlay_registration_strict.
    NavigationManager::set_overlay_registration_strict(true);
    // And into fatal UI contract checks: a required widget missing from its
    // XML, or show() pushing a root someone else holds the close callback for.
    helix::ui::set_strict_ui_checks(true);
    reset_all();
}

HelixTestFixture::~HelixTestFixture() {
    // Before reset_all(): its teardown resets long-lived guards, which must see the epoch
    // they were created under.
    ObserverGuard::restore_invalidation_epoch(observer_epoch_at_entry_);
    // For a case that had no LVGL fixture; LVGLTestFixture's destructor has
    // already done it for one that had.
    helix::test::restore_theme();
    reset_all();
}

void HelixTestFixture::reset_printer_state() {
    // Clear every plain (non-subject) data member on the GLOBAL PrinterState.
    //
    // PrinterState is a Meyers singleton (get_printer_state()) that lives for the
    // whole process, and its thirteen domain components pair init_subjects() with
    // deinit_subjects() — which manage the SUBJECTS only. The plain members
    // sitting next to them have no lifetime hook at all: the excluded/defined
    // object sets, the discovery result, the capability-override map, the cached
    // status JSON, the klippy freshness watermark. Nothing ever clears them, so a
    // test that writes one poisons every later test in the same binary.
    //
    // It leaks silently, which is why this belongs here and not in the tests:
    // the next test reads a plausible value it never set, and the assertion that
    // actually trips is usually in some third test that looks unrelated. A test
    // author cannot be expected to know which of thirteen components they just
    // dirtied, so the fixture that every test already inherits does it for them.
    // (test_exclude_object_interaction.cpp had grown a hand-rolled version of
    // exactly this in its harness destructor; that is the pattern this replaces.)
    //
    // Deliberately clear_data() and not PrinterStateTestAccess::reset(): reset()
    // also tears the subjects down, which from a ctor/dtor that runs for EVERY
    // fixture would walk straight into the observer-lifetime traps documented
    // below (the PrintStatusWidget formatter, PrintControlButtons). clear_data()
    // touches no observer lists and is safe whether or not subjects exist.
    helix::PrinterStateTestAccess::clear_data(get_printer_state());

    // The print lifecycle lives in subjects, so clear_data() leaves it alone,
    // and a test that drove the global printer into a job leaves the next test
    // reading a print in progress (Clear Spool refused, pause paths armed).
    // print_active is checked on its own: tests set it directly, with the job
    // state still standby, and discovery reads it as a running print.
    // Returned to standby through the production path, which notifies only
    // when a value actually moves. Standby alone keeps the finished job's
    // progress and layer, as it does on a printer, so the next test's first
    // layer report would match the stale value and notify nobody; the per-print
    // reset a new job runs clears them.
    {
        auto& ps = get_printer_state();
        auto& print = ps.print_state();
        if (ps.are_subjects_initialized() &&
            (print.get_print_lifecycle() != PrintState::Idle || print.is_in_print_start() ||
             print.get_print_job_state() != helix::PrintJobState::STANDBY ||
             lv_subject_get_int(print.get_print_active_subject()) != 0 ||
             lv_subject_get_int(print.get_print_layer_current_subject()) != 0 ||
             lv_subject_get_int(print.get_print_progress_subject()) != 0)) {
            print.reset_print_start_state(); // deferred: drained below
            ps.update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
            helix::ui::UpdateQueue::instance().drain();
            print.reset_for_new_print();
            // A case that wrote the lifecycle subject itself moved no job
            // state, so the standby frame finds nothing to change and the
            // lifecycle keeps the value the case wrote.
            if (print.get_print_lifecycle() != PrintState::Idle) {
                lv_subject_set_int(print.get_print_lifecycle_subject(),
                                   static_cast<int>(PrintState::Idle));
            }
        }
    }
}

void HelixTestFixture::restart_printer_state_observers() {
    // AmsState's re-entry rebinds the PrinterState observers it holds and keeps its
    // subjects and their XML names; a first init publishes the names.
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(!helix::AmsStateTestAccess::initialized(ams));

    // PrintControlButtons is a process singleton observing the global PrinterState,
    // and its init_subjects() is a no-op once up, so the observers a PrinterState
    // re-init dropped would never come back. Torn down and brought up fresh: the app
    // initializes it before Print Status exists, and the panel binds its subjects
    // unconditionally.
    helix::ui::PrintControlButtonsTestAccess::reset();
    helix::ui::PrintControlButtons::instance().init_subjects();
}

void HelixTestFixture::keep_logger_for_exit() {
    static const auto* kept = new std::shared_ptr<spdlog::logger>(spdlog::default_logger());
    (void)kept;
}

void HelixTestFixture::reset_all(bool case_start) {
    // A board override a test set must not leak into the next case in the shard.
    helix::board::set_current_override(std::nullopt);
    // A restart one case requested would quiet the next case's lost-connection notice.
    helix::moonraker_liveness::clear_restart_request();

    // LVGL + UpdateQueue must be up before we touch any subject-backed state.
    // lv_init_safe() is idempotent and also re-arms the UpdateQueue if a prior
    // fixture's destructor shut it down. Safe to call from non-LVGL tests.
    lv_init_safe();

    // A display with no flush callback latches disp->flushing on its first
    // refresh and never clears it; lv_refr.c then busy-waits on that flag for
    // the rest of the process. Several test translation units create the
    // process's default display that way in a static initialiser, so this has
    // to be re-asserted from a place every test passes through rather than at
    // any one creation site.
    ensure_displays_never_block_on_flush();

    // DisplayManager makes its keyboard group LVGL's default and never deletes it,
    // so one built by a test outlives that test. Every object created after it
    // joins the group and its first member takes focus.
    if (lv_group_t* group = lv_group_get_default()) {
        // A deleted member leaves its group, so none dangle.
        lv_group_delete(group);
    }

    // BEFORE the drain, not after: EmergencyStopOverlay is a process-wide
    // singleton holding raw init() pointers to a PrinterState that in tests is a
    // stack local or fixture member. By the time a fixture destructor reaches
    // here the test body's locals are already gone, so draining first would run
    // a queued update_recovery_dialog_content() straight into the freed object.
    // Nulled, its `if (printer_state_ && ...)` guard makes that callback a no-op.
    EmergencyStopOverlay& estop = EmergencyStopOverlay::instance();
    EmergencyStopOverlayTestAccess::reset_dependencies(estop);
    // The target tool and the per-head model hold the PrinterState a surface
    // attached them to, and the target's pick: neither may reach the next case.
    helix::ui::ToolHeadsModel::instance().deinit_subjects();
    helix::ui::TargetTool::instance().deinit_subjects();

    // The same singleton also carries two wall-clock deadlines — the suppression
    // window and the user-restart window — and the reason a window is holding
    // back. Production arms those for 10-30s while a test advances lv_tick by
    // tens of milliseconds, so one armed window outlives every test that follows
    // it in this binary and gates whether a recovery dialog may appear at all.
    // The latched reason goes with them: left set, it surfaces a dialog inside a
    // later test. Cleared centrally for the reason reset_dependencies() is — a
    // test that arms one cannot be relied on to unwind it past a failed
    // assertion, which unwinds straight past any trailing cleanup.
    EmergencyStopOverlayTestAccess::reset_suppression(estop);
    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, false);
    EmergencyStopOverlayTestAccess::reset_pending_recovery_reason(estop);

    // Drain any callbacks queued by a prior test before we touch state they read.
    helix::ui::UpdateQueue::instance().drain();

    // A preheat macro a case sent and never saw answered is still in flight;
    // a later case that sends it must not be refused for that.
    helix::MaterialPreheatTestAccess::forget_macros_in_flight();

    // The app initializes these subjects at startup and keeps them live for the whole
    // session (SubjectInitializer, in this order), so code under test binds them
    // without asking. A case that runs with one of them down has each such binding
    // refused by LVGL, and the observer it wanted never fires (#2125).
    // init_subjects() is a no-op for an owner already up. The owners that observe
    // PrinterState restart further down, once the settings they read are up.
    get_printer_state().init_subjects(true);
    // A case that brings ToolState back up without its XML names
    // (init_subjects(false)) leaves tool_count, names_mounted_nozzle and the
    // rest unbound, so every later case that resolves them by name finds
    // nothing. It comes back up as the app has it.
    auto& tools = helix::ToolState::instance();
    if (tools.subjects_initialized() &&
        lv_xml_get_subject(nullptr, "tool_count") != tools.get_tool_count_subject()) {
        tools.deinit_subjects();
    }
    tools.init_subjects(true);

    reset_printer_state();

    // SystemSettingsManager language back to "en" (matches config default).
    // init_subjects() is idempotent — first call creates the subjects, later
    // calls are no-ops. Required because set_language() writes to an LVGL subject.
    //
    // Force Config singleton creation — SystemSettingsManager::init_subjects() below
    // dereferences Config::get_instance() to read defaults — and return it to a
    // clean, sandboxed state. Doing this here (rather than only in the isolation
    // listener) also covers each SECTION leaf and undoes any init(<temp dir>) a
    // derived fixture did, which is what the scattered clear_path() calls in
    // individual tests were working around.
    helix::test::reset_config_singleton();
    // The thumbnail cache is process-wide and takes its directory once, at first
    // use. The first case start brings it up on the sandbox directory helix-tests
    // pins, so a case that points HELIX_CACHE_DIR at a directory of its own and
    // reaches the cache first cannot leave it writing into a path gone after it.
    // Its renders are keyed by file name and judged fresh to the second, so one
    // left by an earlier case would stand in for this case's file of the same name.
    get_thumbnail_cache().clear_cache();
    // The heating rates are process-wide and price every pre-print phase and
    // its fallback timeout, so a rate one test set would stretch or shorten
    // the next test's deadlines.
    ThermalRateManager::instance().reset();
    // A backend's start reads this cache to pick its firmware's command dialect.
    helix::MacroParamCache::instance().clear();
    // StandardMacros holds each slot's user-configured macro, and reset() keeps
    // it on purpose, so a Load macro one test assigned outlives the config
    // reset above and routes every later filament op to the macro tier.
    // Re-read the slots from the now-empty config.
    StandardMacros::instance().reset();
    StandardMacros::instance().load_from_config();
    helix::SystemSettingsManager::instance().init_subjects();
    helix::SystemSettingsManager::instance().set_language("en");

    // The rest of the owners the app brings up before any panel exists
    // (SubjectInitializer, PrinterSession::init_core_subjects()), here because they
    // read the config reset above. LedController's API arrives with discovery.
    //
    // App globals (wizard_active, home_edit_mode, the platform gates) are the first
    // of them at startup, and the ones an LVGLUITestFixture's teardown leaves
    // deinitialized: without this, every case after a UI case in the process that
    // binds one has the observer refused by LVGL. show_beta_features is seeded from
    // the config, so they wait for the reset above.
    helix::reset_app_globals_subject_values_for_test();
    helix::SettingsManager::instance().init_subjects();
    helix::spool_tags::init_subjects();
    helix::PrinterImageManager::instance().init_subjects();
    StandardMacros::instance().init_subjects();
    helix::BedMeshState::instance().init_subjects();
    for (auto* manager : helix::sensors::sensor_managers()) {
        manager->init_subjects();
    }
    if (!helix::led::LedController::instance().is_initialized()) {
        helix::led::LedController::instance().init(nullptr, nullptr);
    }
    // AmsState's hundreds of lane subjects would otherwise carry one case's values
    // into the next. Once per case: a full cycle costs more than the re-entry below.
    if (case_start) {
        helix::AmsState::instance().deinit_subjects();
    }
    // The pause countdown the AMS and print screens bind, and the toast's memory of
    // what it has seen, which starts each case empty.
    helix::ui::ams_pause_countdown_init_subjects();
#if HELIX_HAS_AMS_STATISTICS
    helix::ui::ams_statistics_watch_start();
#endif
    restart_printer_state_observers();
    // XML binds an empty subject attribute to this; a fixture that tore the XML
    // subjects down would leave every such binding refused.
    helix::register_xml_noop_subject();
    // Every formatter reads the display unit; a test that shows °F must not
    // leave the rest of the binary reading it.
    helix::units::set_display_temp_unit(helix::units::TempUnit::Celsius);
    helix::units::publish_temp_unit();
    helix::set_saved_date_format(std::nullopt);

    // A same-spool notice asked in one test would otherwise hold its lane's
    // quiet window open into the next, and that test's insert would ask nothing.
    helix::ui::reset_insert_offers_for_test();

    // A whole suite opens more overlay names than the open trace has records for.
    helix::nav::reset_overlay_open_trace_for_test();

    // Global RuntimeConfig's --real-*/--no-ams/--disconnected opt-out flags back
    // to their off-by-default state. Every test that exercises RuntimeConfig
    // today constructs its own local `RuntimeConfig config;` (test_app_session.cpp,
    // test_subject_initializer.cpp) rather than touching this global, so nothing
    // currently relies on these persisting across tests — but the global is what
    // MoonrakerClientMock::connect() reads to gate its --real-ams "mmu" status seed
    // (test_mode && (use_real_ams || disable_mock_ams) && has_mmu()), and
    // use_real_ams/disable_mock_ams default to false while has_mmu()'s backing
    // field (mmu_enabled_) defaults to true. Nothing in the suite sets
    // use_real_ams/disable_mock_ams globally today, so this is a no-op in
    // practice — it exists to stop the first --no-ams behaviour test that DOES
    // set it globally from leaking a queued UpdateQueue callback into every
    // later test that connects a mock client with MMU hardware. test_mode itself
    // is still intentionally left alone: a test that sets it expects it to hold
    // for the duration of its own TEST_CASE, and resetting it here would fight
    // that. Restoring it is the setter's job: a test that sets it holds a
    // ScopedRuntimeConfig (tests/test_helpers/scoped_runtime_config.h), since a
    // leaked test_mode fails unrelated tool_state/tool_switcher cases (#1287).
    get_runtime_config()->use_real_wifi = false;
    get_runtime_config()->use_real_ethernet = false;
    get_runtime_config()->use_real_moonraker = false;
    get_runtime_config()->use_real_files = false;
    get_runtime_config()->use_real_ams = false;
    get_runtime_config()->disable_mock_ams = false;
    get_runtime_config()->use_real_sensors = false;
    get_runtime_config()->simulate_disconnect = false;

    // Delete any tracked modal widgets and clear the modal stack.
    ModalStack::instance().clear();

    // Toasts, notifications and their test hooks are process-wide. A test that
    // initialized the toast system would otherwise have every later test build
    // real toast widgets, a notification row one test raised would read back in
    // the next, and a hook capturing a finished test's locals would still run.
    ToastManager::instance().deinit_subjects();
    // The deinit hands the toast stack to a deferred delete, and no LVGL tick
    // runs before the next case: left parked, its hidden toasts' close buttons
    // are the first a lookup on the top layer finds.
    helix::test::run_pending_object_deletes();
    helix::ui::clear_test_hooks();
    helix::PendingStartupWarnings::instance().clear();
    NotificationHistory::instance().clear();

    // Lane source records are process-wide and are written by backends, so a
    // lane one test populated would read back in the next as a reading nobody
    // took.
    helix::ams::reset_lane_sources();

    // The Remove filament watch and its toasts' offers are process-wide, and hold
    // a case's Load It Back; one a failing case left running would act in the next.
    helix::ui::AmsLanePullOutModal::reset_offers_for_test();

    // The screen-start ledger is process-wide, so a start one test noted would
    // be claimed as this screen's by the next. A claim at the end of time
    // expires every entry.
    helix::screen_start_ledger().claim("", helix::ScreenStartLedger::Clock::time_point::max());
    helix::screen_start_ledger().set_announce(false);

    // PrintStatusWidget's DetailedFormatter needs no teardown here: its
    // PrinterState observers carry that state's SubjectLifetime, so their guards
    // learn the subjects were deinited rather than walking freed observer nodes.

    // AmsState is a process singleton whose `ams_slot_count` gate subject is
    // registered in the global XML scope and driven >0 when an AMS test runs
    // slot discovery (AmsState::init_subjects(true) + an update). It never falls
    // back to 0 on its own, so it leaks a stale "AMS present" signal into later
    // tests — notably PanelWidgetConfig::build_default_grid(), whose "no AMS"
    // path assumes the subject is 0/absent (test_default_layout bed_temperature
    // failed only in the full single-process suite). The subject pointer is the
    // singleton's own member (stable for the process lifetime), so resetting the
    // value to 0 here is safe and restores the clean-slate default. No-op when
    // no AMS test has registered the subject yet.
    if (lv_subject_t* ams = lv_xml_get_subject(nullptr, "ams_slot_count")) {
        lv_subject_set_int(ams, 0);
    }

    // AmsState::active_step_operation_ is a plain std::atomic<StepOperationType>
    // (LOAD_SWAP by default) with no subject behind it, so resetting it is safe
    // even for the many tests that never touch LVGL. A test that leaves it on
    // something else (test_toolchange_narration_e2e.cpp sets UNLOAD partway
    // through one case and does not restore it) silently changes the sequence
    // length any LATER test's tc_step_sequence()-based index resolves against -
    // a bare TEST_CASE reading operation_phase off a freshly constructed
    // backend has no fixture of its own to catch this, so without this reset it
    // inherits whatever the previous test left behind. set_active_step_operation()
    // only exchanges the atomic and clears a plain int high-water mark - no
    // subject writes - so it is safe to call unconditionally here.
    helix::AmsState::instance().set_active_step_operation(helix::StepOperationType::LOAD_SWAP);

    // A backend a test installs on the AmsState singleton outlives it, and a
    // later test that expects no filament system reads its slots: the active
    // spool widget draws the mock's loaded lane instead of "No Spool".
    if (helix::AmsState::instance().get_backend() != nullptr) {
        helix::AmsState::instance().set_backend(nullptr);
    }
    helix::AmsStateTestAccess::reset_action(helix::AmsState::instance());
    helix::AmsStateTestAccess::clear_narration(helix::AmsState::instance());
    // A displaced tool map one test leaves pending would be the next test's
    // print-start snapshot and seed routing.
    helix::AmsState::instance().clear_pending_tool_map_restore();

    // ToolState is a singleton: the tools one case installs would be every later
    // case's (a toolhead chip on Print Status, a multi-tool dropdown).
    if (helix::ToolState::instance().subjects_initialized()) {
        helix::ToolState::instance().init_tools(helix::PrinterDiscovery{});
    }

    // DisplaySettingsManager's animations_enabled is a process-global subject
    // that defaults to the platform value (true on desktop). A fixture-less
    // TEST_CASE that calls SettingsManager::init_subjects() (e.g. QIDI box lane
    // eject in test_ams_backend_qidi.cpp) cascades into
    // DisplaySettingsManager::init_subjects() and latches it true, which then
    // leaks into every later test. With animations ON, Modal exit animates over
    // kModalExitDurationMs (150ms) and only removes the entry from the raw
    // stack_ vector when the animation completes — but modal tests typically
    // pump only ~10ms of LVGL time before asserting ModalStack::stack_empty(),
    // so the entry lingers and the assertion fails
    // (test_ams_edit_overlay_views.cpp). Forcing animations off here makes modal
    // teardown synchronous and removes a whole class of modal-timing flakiness.
    // Set the subject directly (not set_animations_enabled(), which also writes
    // Config) to avoid Config side effects.
    //
    // init_subjects() first, for the same reason SystemSettingsManager gets it
    // above: it is idempotent, and without it this force silently does nothing
    // whenever a previous test left the manager torn down. deinit_subjects()
    // withdraws the name from the XML registry, so the lookup finds nothing, the
    // force is skipped, and the NEXT fixture's init restores the platform
    // default (animations ON on desktop). Modal exits then animate over
    // kModalExitDurationMs instead of completing synchronously, and any modal
    // test that pumps less than 150ms starts reading the OUTGOING dialog —
    // lv_obj_find_by_name() returns the stale subtree because it is still parented
    // to the screen (test_fault_path_modal.cpp read a previous fault's text).
    //
    // The name is re-pointed at the manager's own subject rather than looked up:
    // a fixture that publishes its own subject under this global name and
    // withdraws it on teardown (test_label_text_layout.cpp does) leaves the
    // name unregistered, and init_subjects() is a no-op for a manager that is
    // already up, so nothing else would ever publish it again. Every later
    // animations_pref_subject() then reads null.
    auto& display_settings = helix::DisplaySettingsManager::instance();
    display_settings.init_subjects();
    lv_subject_t* anim = display_settings.subject_animations_enabled();
    lv_xml_register_subject(nullptr, helix::ui::kAnimationsSubjectName, anim);
    lv_subject_set_int(anim, 0);

    // Page-scroll gutters are opt-in off-device. A test that enabled them leaves the
    // subject on, and NavigationManager then injects gutter children into every
    // later scrollable it shows, so row counts in unrelated pages read one too high.
    lv_subject_set_int(display_settings.subject_page_scroll_buttons(), 0);

#if HELIX_ENABLE_SCREENSAVER
    // The manager stays initialised across tests, so a screensaver choice one test
    // made would otherwise be read back as the "fresh install" default by the next.
    // Set on the subject, not through set_screensaver_type(), which writes Config.
    lv_subject_set_int(
        display_settings.subject_screensaver_type(),
        static_cast<int>(helix::ui::default_screensaver_type(helix::ui::kSaverBuildDepth)));
#endif

    // Same restore for the other two settings sub-managers a test can tear down.
    //
    // SettingsManager::init_subjects() is the only production entry point
    // (ui_panel_settings.cpp:313) and it delegates to these; but it early-returns
    // on its own subjects_initialized_ flag, which a sub-manager's
    // deinit_subjects() does NOT clear. SubjectManager::deinit_all() withdraws
    // each subject's name from the XML scope on the way out, so once a test tears
    // one of these down the names stay withdrawn for the REST of the binary:
    // every later SettingsManager::init_subjects() short-circuits and never
    // re-registers them. A test that then builds settings_display_overlay.xml
    // or settings_safety_overlay.xml gets "No subject was found" and silently
    // unbound toggles — a failure that reads as a broken binding, not as leakage
    // from a test that ran twenty test cases earlier.
    //
    // Teardown happens both inside test bodies (test_audio_settings_manager.cpp,
    // test_settings_managers.cpp) and inside derived fixtures'
    // destructors (AbortManagerTestFixture in test_abort_manager.cpp). The base
    // destructor runs after the derived one, so restoring here covers both.
    //
    // Deliberately unconditional and after reset_config_singleton(): the
    // re-init re-reads a cleared Config, so a value the previous test set (a
    // volume of 100, min_toast_severity 2 and its notifications cache) returns
    // to the compiled-in default rather than following the manager forward.
    // Neither init_subjects() reaches SoundManager — AudioSettingsManager seeds
    // settings_audio_device_available and settings_music_available to 0 and
    // leaves the real values to refresh_backend_subjects(), which only
    // Application calls.
    helix::AudioSettingsManager::instance().init_subjects();
    // init_subjects() is a no-op while the subjects are alive, so a value a test
    // set without tearing the manager down (sounds_enabled) is reloaded here.
    helix::AudioSettingsManager::instance().reload_from_config();
    helix::SafetySettingsManager::instance().init_subjects();

    // fault_surface_correlation entries live for 3s of wall clock, which spans
    // dozens of tests in a fast suite. A record left by an error-routing test
    // would silence AmsErrorBridge's fallback toast in an unrelated later one.
    helix::fault_surface_correlation::clear_for_test();

    // The app arms the language refresh once per session. Left armed by one case,
    // a lane-numbering default a later case's backend sets re-syncs AmsState from
    // that backend mid-test, overwriting an action the case set by hand.
    StaticSubjectRegistry::instance().deinit_one("LanguageRefresh");

    // A sidebar load left waiting on a busy filament system by one case must not
    // dispatch into the next case's backend.
    helix::ui::drop_busy_load_wait();

    // rpc_error_correlation records expire on wall clock too: a caller-handled
    // message left by one test suppresses the same message's router toast in
    // the next.
    helix::rpc_error_correlation::clear_for_test();

    // The LVGL warning dedupe is a process-wide cache that wipes itself at 256
    // bodies; a case asserting "first occurrence logs at its usual level" would
    // otherwise depend on how many distinct warnings earlier cases emitted.
    helix::logging::reset_lvgl_log_dedupe();

    // Once initialized, LayoutManager decides ui_is_portrait and the layout tier
    // for every refresh, so a case that initialized it would make a later case's
    // display resize invisible to the theme.
    LayoutManagerTestAccess::reset(helix::LayoutManager::instance());

    // Its subjects publish global XML names, and a second AmsEditOverlay built
    // on the stack (which cases do to reach its private members) takes those
    // names over and withdraws them when it dies. The singleton still counts
    // them as registered, so it is dropped to re-register on next use.
    if (helix::lazy_global_if_exists<helix::ui::AmsEditOverlay>() &&
        !lv_xml_get_subject(nullptr, "ams_edit_save_state")) {
        helix::detail::lazy_global_slot<helix::ui::AmsEditOverlay>().reset();
    }

    TipsManagerTestAccess::reset_if_created();

    restore_default_logger();

    // The debug-bundle log tail reads this ring, so whatever earlier cases
    // logged (a store path, an SSID) would otherwise show up in a later bundle.
    helix::logging::clear_ring_buffer();

    // SettingsManager::init_subjects() is one-shot, so a setting a test changed
    // (jog speeds, jog distances) would otherwise outlive the Config reset above.
    helix::SettingsManager::instance().reload_from_config();

    // MoonrakerManager::init() hands SoundManager a pointer to its client, and
    // nothing takes it back when a test destroys the manager. A set client lets
    // set_hardware() install the M300 backend, which flips has_speaker() on for
    // every later capability test. Shutdown first so an M300 backend is joined
    // while the client is still named; host_recovery=false keeps the clear from
    // probing a host backend back in.
    helix::SoundManager::instance().shutdown();
    helix::SoundManager::instance().set_moonraker_client(nullptr, /*host_recovery=*/false);

    // The executors start with the binary (the isolation listener warms both
    // lanes), and submit() on a stopped lane drops the work, so a case that
    // stops one would leave every later transfer or REST test waiting on a
    // callback that never comes. start() is idempotent.
    helix::http::HttpExecutor::start_all();

    // A backend torn down at the end of a test can leave a fetch queued on the
    // process-wide executors. Waiting here, bounded, keeps that worker from
    // counting against the next test's inflight() reads.
    for (auto [name, exec] : {std::pair{"fast", &helix::http::HttpExecutor::fast()},
                              std::pair{"slow", &helix::http::HttpExecutor::slow()},
                              std::pair{"kernel", &helix::http::HttpExecutor::kernel()}}) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (exec->inflight() != 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (exec->inflight() != 0) {
            spdlog::warn("[reset_all] HttpExecutor::{} still has {} item(s) in flight after 1s; "
                         "a test left work queued",
                         name, exec->inflight());
        }
    }

    // The crash handler's recent-error ring is process-wide, so errors logged by
    // earlier tests would show up in a forked child's crash file.
    helix::CrashErrorLogSink::instance().clear_for_test();

    // The panel widget config cache (cached_panel_widget_config) is a process-wide map keyed by
    // panel_id. Once a test calls get_widget_config("home") — directly or
    // indirectly (HomePanel::on_home_grid_long_press hits it at line 934 of
    // ui_panel_home.cpp) — the cached PanelWidgetConfig carries the active
    // printer's layout with loaded_=true, so later load() calls are no-ops.
    // When a subsequent test stands up fresh printers and switches to one
    // WITHOUT first calling clear_all_panel_configs(), get_widget_config()
    // returns the stale entry and assertions against the new layout fail
    // (test_panel_widget_manager.cpp:673 — "clear_all_panel_configs reloads
    // after printer switch" — passed in isolation, failed in the unsharded
    // suite after the home-grid lock-guard test primed the cache). Marking
    // every entry dirty here makes the next get_widget_config() reload from
    // Config::df() regardless of which printer a prior test left active.
    helix::PanelWidgetManager::instance().clear_all_panel_configs();

    // The sensor managers are process singletons whose sensor lists have no
    // lifetime hook: a case that runs the discovery sequence fills every one of
    // them with its printer's sensors, and only a printer switch forgets them.
    // Left behind, they speak for the next case's printer. One temperature
    // sensor makes a thermistor tile auto-select it and render a live reading
    // and display name where a clean process renders its placeholders, wider
    // content that clips the tightest layout the content-fits sweep measures.
    // A scanning probe prices every bed mesh at the one minute a scan takes.
    //
    // forget_printer() and not a TestAccess reset(): reset() also calls
    // deinit_subjects(), which frees observer nodes on the managers' subjects.
    // Running that for EVERY fixture walks into the same observer-lifetime trap
    // that keeps PrinterStateTestAccess::reset() out of this function.
    // forget_printer() clears the sensor lists and never deinitializes the
    // managers' own subjects. SensorState's list comes from Moonraker's
    // server.sensors, not discovery, so its forget_printer() keeps it.
    for (auto* manager : helix::sensors::sensor_managers()) {
        manager->forget_printer();
    }
    // forget_printer() publishes through the UpdateQueue; nothing may stay queued past the fixture.
    helix::ui::UpdateQueue::instance().drain();

    // FilamentSensorManager's sensor list has the same lack of a lifetime hook,
    // and discover({}) keeps missing sensors for a reconnect, so it cannot
    // clear it. A motion sensor left enabled turns the clog meter on for every
    // later test that syncs a snapshot with no backend detector.
    helix::FilamentSensorManagerTestAccess::clear_sensors(helix::FilamentSensorManager::instance());

    // A pending post-op cooldown holds a CleanupHold, which every later case would
    // read as SIGTERM's graceful path. After the drains, so no queued schedule()
    // re-arms it. Cases that schedule cooldowns init() the manager themselves.
    PostOpCooldownManager::instance().shutdown();

    // A case that closed its last overlay on a stack with no main panel under
    // it leaves the main panel "covered": go_back_now() clears that only when
    // one panel remains, and the next case reads a panel switch as one from
    // under an overlay. The latch for the activation that close meant to
    // restore is left with it. NavigationManager has no public reset API
    // (shutdown() is a one-way teardown for app exit), so both go back through
    // its test access; an overlay still open keeps both until it closes.
    {
        auto& nav = NavigationManager::instance();
        if (!nav.has_open_overlays()) {
            NavigationManagerTestAccess::set_main_panel_covered(nav, false);
            NavigationManagerTestAccess::set_restore_pending(nav, false);
        }
    }
    //
    // The theme is not reset here: restore_theme() puts it back to the
    // baseline, from the LVGL fixture's destructor while its queue and screen
    // still exist, and from this one for a case that had neither.
}
