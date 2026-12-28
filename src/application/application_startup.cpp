// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file application_startup.cpp
 * @brief Application startup phases after the display: widget and XML
 *        registration, translations, first-run wizard, CLI startup actions, and
 *        process, sound, monitoring and WiFi services.
 */

#include "ui_gcode_viewer.h"
#include "ui_guided_device_flow.h"
#include "ui_ipv4_revert_retry.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_next_tick.h"
#include "ui_overlay_temp_graph.h"
#include "ui_panel_ams.h"
#include "ui_panel_ams_overview.h"
#include "ui_panel_motion.h"
#include "ui_panel_print_select.h"
#include "ui_presentation_gate.h"
#include "ui_touch_calibration_overlay.h"
#include "ui_update_notify_modal.h"
#include "ui_volume_hud.h"
#include "ui_wizard.h"
#include "ui_wizard_language_chooser.h"
#include "ui_wizard_touch_calibration.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "application.h"
#include "audio_settings_manager.h"
#include "cjk_filename_glyphs.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/error_reporting.h"
#include "core/http_executor.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_manager.h"
#include "first_run_tour.h"
#include "freeze_report.h"
#include "hold_repeat_timer.h"
#include "input_device_scanner.h"
#include "logging_init.h"
#include "lvgl_log_handler.h"
#include "main_loop_heartbeat.h"
#include "memory_monitor.h"
#include "memory_profiling.h"
#include "memory_utils.h"
#include "moonraker_api.h"
#include "moonraker_manager.h"
#include "overlay_prewarm.h"
#include "overlay_retention.h"
#include "printer_capabilities_state.h"
#include "printer_state.h"
#include "refresh_period_hold.h"
#include "remote_screen_service.h"
#include "runtime_config.h"
#include "sound_manager.h"
#include "system/crash_handler.h"
#include "system/crash_history.h"
#include "system/telemetry_manager.h"
#include "system/update_checker.h"
#include "touch_calibration_wrapper.h"
#include "translation_loader.h"
#include "volume_key_reader.h"
#include "wifi_link_monitor.h"
#include "wifi_manager.h"
#include "wizard_config_paths.h"
#include "wizard_step_logic.h"
#include "xml_hot_reloader.h"
#include "xml_registration.h"
#if HELIX_ENABLE_SCREENSAVER
#include "screensaver.h"
#endif

#include "helix-xml/src/xml/lv_xml_translation.h"
#include "lvgl.h"
#include "lvgl/src/misc/lv_event_private.h" // an event descriptor's filter has no getter

#ifdef __ANDROID__
#include "system/android_jni.h"

#include <SDL.h>
#include <cstring>
#endif

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>

#include "hv/json.hpp"

using namespace helix;

bool Application::register_widgets() {
    helix::register_custom_widgets();

    // Small delay to stabilize display
    DisplayManager::delay(100);

    helix::MemoryProfiler::init(m_args.memory_report);

    auto mem = helix::get_system_memory_info();
    spdlog::debug("[Application] System memory: total={}MB, available={}MB", mem.total_kb / 1024,
                  mem.available_mb());

    spdlog::debug("[Application] Widgets registered");
    return true;
}

bool Application::register_xml_components() {
    helix::register_xml_components();
    spdlog::debug("[Application] XML components registered");

    // Guided flows must exist before any overlay builds: an action that names an unregistered
    // flow is refused rather than executed.
    helix::ui::register_builtin_guided_device_flows();

    // Start XML hot reloader if enabled. Default ON for native (non-release)
    // builds so editing XML during dev Just Works; OFF for cross-compiled
    // release targets. Env var HELIX_HOT_RELOAD={0,1} overrides either way.
    if (RuntimeConfig::hot_reload_enabled()) {
        m_hot_reloader = std::make_unique<helix::XmlHotReloader>();
        m_hot_reloader->set_after_reload_callback([](const std::string& component) {
            if (NavigationManager::is_destroyed())
                return;
            spdlog::debug("[HotReload] Post-reload rebuild triggered by '{}'", component);
            NavigationManager::instance().rebuild_active_views();
        });
        m_hot_reloader->start({"ui_xml"});
    }

    return true;
}

bool Application::init_translations() {
    // Suppress LVGL translation warnings during init — incomplete translations
    // are expected and produce many "language is missing from tag" warnings
    helix::logging::set_suppress_translation_warnings(true);

    // All language switching goes through lv_translation_set_language and the
    // per-locale compact packs loaded below.

    // Load ONLY the current locale's translations; other locales load on demand
    // when the user switches language. See helix::ui::ensure_translation_loaded().
    std::string lang = m_config->get_language();
    helix::ui::ensure_translation_loaded(lang);

    // Set initial language. When no pack is loaded for a language — which is
    // the normal case for English, whose pack is skipped entirely —
    // lv_translation_get() returns the tag itself, and since our tags ARE
    // English the UI is already correct without any registered pack.
    lv_translation_set_language(lang.c_str());

    helix::init_cjk_fonts(lang);

    // Re-enable translation warnings for runtime (post-init warnings are actionable)
    helix::logging::set_suppress_translation_warnings(false);
    spdlog::info("[Application] Language set to '{}'", lang);

    return true;
}

bool Application::run_wizard() {
    bool wizard_required =
        (m_args.force_wizard || m_config->is_wizard_required()) && !m_args.skip_wizard;

    // A restart the Appearance page asked for reopens the wizard after that page. The
    // value is read and cleared here whether or not the wizard runs, so a crash cannot
    // loop on it and a later wizard run never inherits it.
    const auto resume_step = helix::wizard_take_resume_step(m_config, wizard_required);

    if (!wizard_required) {
        return false;
    }

    spdlog::info("[Application] Starting first-run wizard");

    // When re-running wizard (--wizard), clear all wizard-managed config so
    // stale hardware selections don't trigger false hardware health warnings
    if (m_args.force_wizard && m_config) {
        spdlog::info("[Application] Re-running wizard — clearing wizard configuration");

        // Clear the hardware inventory: the new run's picks decide what is in use
        m_config->set<nlohmann::json>(m_config->df() + "hardware/inventory",
                                      nlohmann::json::object());

        // Clear wizard hardware selections (heaters, fans, LEDs, sensors)
        const char* wizard_suffixes[] = {
            helix::wizard::BED_HEATER,    helix::wizard::HOTEND_HEATER, helix::wizard::BED_SENSOR,
            helix::wizard::HOTEND_SENSOR, helix::wizard::HOTEND_FAN,    helix::wizard::PART_FAN,
            helix::wizard::CHAMBER_FAN,   helix::wizard::EXHAUST_FAN,   helix::wizard::LED_STRIP,
        };
        for (const auto* suffix : wizard_suffixes) {
            m_config->set<std::string>(m_config->df() + suffix, "");
        }
        m_config->set<nlohmann::json>(m_config->df() + helix::wizard::LED_SELECTED,
                                      nlohmann::json::array());
        m_config->set<nlohmann::json>(m_config->df() + "filament_sensors/sensors",
                                      nlohmann::json::array());

        // Drop preset-mode so a wrong install-time full-seed is recoverable: clearing
        // the preset marker makes has_preset() false → the re-run is a FULL wizard
        // (identify + hardware pages reappear). Also clear the host so the user
        // re-enters the connection step. See install-time-detection design.
        m_config->clear_preset();
        m_config->set<std::string>(m_config->df() + "moonraker_host", "");

        m_config->save();
    }

    ui_wizard_register_event_callbacks();

    lv_obj_t* wizard = ui_wizard_create(m_screen);
    if (!wizard) {
        spdlog::error("[Application] Failed to create wizard");
        return false;
    }

    // Determine initial wizard step (step 0 = touch calibration, auto-skipped if not needed)
    int initial_step = helix::wizard_initial_step(m_args.wizard_step, resume_step);

    if (resume_step && m_args.wizard_step < 0) {
        spdlog::info("[Application] Wizard resumes at step {} after a restart",
                     helix::wizard::to_string(*resume_step));
    }

    // If step 0 was explicitly requested, force-show touch calibration (for visual testing)
    if (m_args.wizard_step == 0) {
        force_touch_calibration_step(true);
    }

    // Touch-calibration force must work even when the first-run wizard is
    // pending. Without this, the wizard's step-0 auto-skip (already-calibrated
    // check) wins and the request is silently ignored — the standalone
    // overlay in apply_startup_cli_actions() is unreachable while m_wizard_active is
    // true. Pin the wizard to step 0 and disable the skip so users can
    // recalibrate from a stale-affine state. Mirror the three sources the
    // standalone-overlay handler accepts: --calibrate-touch CLI, the env
    // var, and the /input/force_calibration config option.
    const char* env_force_cal = std::getenv("HELIX_TOUCH_CALIBRATE");
    bool config_force_cal = m_config && m_config->get<bool>("/input/force_calibration", false);
    if (m_args.calibrate_touch || env_force_cal != nullptr || config_force_cal) {
        force_touch_calibration_step(true);
        initial_step = 0;
        spdlog::info("[Application] Forcing wizard touch-calibration step "
                     "(calibrate_touch={}, env={}, config={})",
                     m_args.calibrate_touch, env_force_cal ? "set" : "unset", config_force_cal);
    }

    // If step 1 was explicitly requested, force-show language chooser (for visual testing)
    if (m_args.wizard_step == 1) {
        force_language_chooser_step(true);
    }

    // initial_step is a raw CLI/config int (--wizard-step) — a genuine int seam.
    // Clamp to a valid StepId range so an out-of-range debug value lands on a real
    // step (the last one) instead of a blank wizard from a bogus enum cast.
    if (initial_step < 0 || initial_step >= helix::wizard::STEP_COUNT) {
        spdlog::warn("[Application] --wizard-step {} out of range [0,{}); clamping", initial_step,
                     helix::wizard::STEP_COUNT);
        initial_step = (initial_step < 0) ? 0 : helix::wizard::STEP_COUNT - 1;
    }
    // Map it to a StepId for the registry-driven wizard.
    ui_wizard_navigate_to_step(static_cast<helix::wizard::StepId>(initial_step));

    // Move keyboard above wizard
    lv_obj_t* keyboard = KeyboardManager::instance().get_instance();
    if (keyboard) {
        lv_obj_move_to_index(keyboard, -1);
    }

    return true;
}

namespace {

/// An emergency stop is never taken from the finger on it: the E-stop buttons,
/// the confirmation dialog's, and the Stop and Abort buttons of calibrations,
/// several of which send M112.
bool is_estop_control(lv_obj_t* pressed) {
    if (ModalStack::instance().top_component_name() == "estop_confirmation_dialog") {
        return true;
    }
    const char* name = lv_obj_get_name(pressed);
    if (!name) {
        return false;
    }
    for (const char* estop : {"nav_btn_estop", "estop_tile_button", "advanced_estop_btn",
                              "player_estop_fab", "abort_estop_btn", "btn_emergency_stop",
                              "btn_abort", "btn_cal_routine_stop", "tool_cal_stop_btn"}) {
        if (std::strcmp(name, estop) == 0) {
            return true;
        }
    }
    return false;
}

/// Whether holding still on @p pressed means something of its own, so the hold to
/// recalibrate leaves the press alone: a repeating jog, a keyboard or stepper that
/// repeats, or a slider or arc (ending its press would send the value).
bool widget_owns_hold(lv_obj_t* pressed, uint32_t press_start) {
    if (!pressed) {
        return false;
    }
    if (helix::HoldRepeatTimer::held_since(press_start) || is_estop_control(pressed)) {
        return true;
    }
    if (lv_obj_has_class(pressed, &lv_slider_class) || lv_obj_has_class(pressed, &lv_arc_class) ||
        lv_obj_has_class(pressed, &lv_buttonmatrix_class)) {
        return true;
    }
    for (uint32_t i = 0; i < lv_obj_get_event_count(pressed); ++i) {
        const uint32_t filter = lv_obj_get_event_dsc(pressed, i)->filter;
        if ((filter & ~static_cast<uint32_t>(LV_EVENT_PREPROCESS)) ==
            LV_EVENT_LONG_PRESSED_REPEAT) {
            return true;
        }
    }
    return false;
}

/// What the hold to recalibrate opens on the screen as it is now.
enum class HoldTarget {
    Nothing,
    Overlay,       ///< The Settings touch calibration overlay
    WizardStep,    ///< The setup wizard's own touch calibration step
    CancelSession, ///< End a targeted wizard session (no touch step), then the overlay
};

HoldTarget touch_hold_target(bool has_screen) {
    DisplayManager* dm = DisplayManager::instance();
    // The same condition that shows the entry in Settings.
    if (!has_screen || !dm || !dm->supports_touch_calibration() ||
        dm->is_touch_calibration_active() ||
        helix::ui::get_touch_calibration_overlay().is_visible()) {
        return HoldTarget::Nothing;
    }
    // Calibration would open past a PIN, or underneath the busy or abort cover.
    const helix::ui::AppCovers covers = helix::ui::current_app_covers();
    if (covers.lock_screen || covers.external_cover || covers.busy || covers.aborting) {
        return HoldTarget::Nothing;
    }
    // Opening closes every dialog.
    if (helix::ui::dialogs_hold_off_touch_calibration()) {
        return HoldTarget::Nothing;
    }
    if (!is_wizard_active()) {
        return HoldTarget::Overlay;
    }
    // The overlay never opens over the wizard: closing it would hide the wizard.
    if (ui_wizard_is_navigating()) {
        return HoldTarget::Nothing;
    }
    if (ui_wizard_active_step_subset().empty()) {
        return HoldTarget::WizardStep;
    }
    return get_wizard_cancel_callback() ? HoldTarget::CancelSession : HoldTarget::Nothing;
}

/// Clear what would cover the calibration: the first-run tour's dim layer, open
/// dialogs (they sit above every overlay) and the on-screen keyboard.
void uncover_for_touch_calibration() {
    helix::tour::FirstRunTour::instance().abandon();
    Modal::hide_all();
    KeyboardManager::instance().hide();
}

} // namespace

void Application::show_touch_calibration(bool close_when_idle) {
    helix::ui::get_touch_calibration_overlay().show(
        m_screen,
        [this](bool success) {
            if (success && m_config && m_config->get<bool>("/input/force_calibration", false)) {
                m_config->set<bool>("/input/force_calibration", false);
                m_config->save();
                spdlog::info("[Application] Cleared force_calibration config flag after success");
            }
        },
        close_when_idle);
}

void Application::install_touch_hold_recalibrate() {
    helix::set_calibration_hold_handler([this](lv_obj_t* pressed, uint32_t press_start) {
        const HoldTarget target = touch_hold_target(m_screen != nullptr);
        if (target == HoldTarget::Nothing || widget_owns_hold(pressed, press_start)) {
            return false;
        }
        spdlog::info("[Application] Screen held: opening touch calibration");
        // This runs inside the input read; the screen changes on the next tick.
        helix::ui::run_next_tick([this, target]() {
            if (touch_hold_target(m_screen != nullptr) != target) {
                return;
            }
            uncover_for_touch_calibration();
            if (target == HoldTarget::Overlay) {
                show_touch_calibration(/*close_when_idle=*/true);
            } else if (target == HoldTarget::WizardStep) {
                // Shown even with a calibration saved; commits as at a first start.
                if (ui_wizard_request_step(helix::wizard::StepId::TouchCalibration)) {
                    force_touch_calibration_step(true);
                }
            } else if (ui_wizard_cancel_session()) {
                helix::ui::run_next_tick([this]() {
                    if (touch_hold_target(m_screen != nullptr) == HoldTarget::Overlay) {
                        uncover_for_touch_calibration();
                        show_touch_calibration(/*close_when_idle=*/true);
                    }
                });
            }
        });
        return true;
    });
}

// Applies one-shot startup actions requested on the command line: force touch
// calibration (--calibrate-touch / env / config), the --release-notes update
// modal, and --select-file navigation. (Historically also launched panels/overlays
// via -p, now removed — that job belongs to helixctl; see docs/devel/HELIXCTL.md.)
void Application::apply_startup_cli_actions() {
    // Force touch calibration: --calibrate-touch flag, env var, OR config force_calibration option
    bool force_touch_cal = m_args.calibrate_touch;
    if (!force_touch_cal) {
        force_touch_cal = (std::getenv("HELIX_TOUCH_CALIBRATE") != nullptr);
    }
    if (!force_touch_cal && m_config) {
        force_touch_cal = m_config->get<bool>("/input/force_calibration", false);
    }

    if (force_touch_cal) {
        show_touch_calibration();
        spdlog::info("[Application] Opened touch calibration overlay (force={})", force_touch_cal);
    }

    // Handle --release-notes flag: fetch latest release notes and show in modal
    if (m_args.release_notes) {
        auto& checker = UpdateChecker::instance();
        spdlog::info("[Application] Fetching latest release notes via CLI...");
        // check_for_updates callback runs on the LVGL thread (dispatched by report_result)
        checker.check_for_updates([](UpdateChecker::Status status,
                                     std::optional<UpdateChecker::ReleaseInfo> info) {
            auto& checker = UpdateChecker::instance();
            // Show release notes regardless of version comparison (even if "up to date")
            if (!info) {
                spdlog::warn("[Application] --release-notes: no release info available (status={})",
                             static_cast<int>(status));
                return;
            }

            // Populate subjects with real release data
            // (report_result already set version_text for UpdateAvailable,
            //  but we override for UpToDate/other statuses too)
            char version_text[128];
            snprintf(version_text, sizeof(version_text), "v%s (latest release)",
                     info->version.c_str());
            lv_subject_set_string(checker.version_text_subject(), version_text);
            lv_subject_set_string(checker.release_notes_subject(), info->release_notes.c_str());
            lv_subject_set_int(checker.changelog_visible_subject(), 1);
            helix::ui::show_update_notification();
            spdlog::info("[Application] Showing release notes for v{}", info->version);
        });
    }

    // Handle --select-file flag
    RuntimeConfig* runtime_config = get_runtime_config();
    if (runtime_config->select_file != nullptr) {
        helix::nav::set_active(PanelId::PrintSelect);
        auto* print_panel =
            get_print_select_panel(get_printer_state(), m_session.moonraker()->api());
        if (print_panel) {
            print_panel->set_pending_file_selection(runtime_config->select_file);
        }
    }
}

void Application::init_process_services() {
    // Initialize UpdateChecker before panel subjects (subjects must exist for XML binding)
    // On Android the checker still runs (so "Check for Updates" works), but
    // "Install Update" opens the store or release page the APK came from.
    UpdateChecker::instance().init();

    // Initialize UpgradeBanner — creates the persistent top-banner widget on
    // lv_layer_top and observes UpdateChecker state. Ships hidden because the
    // /upgrade_nudge/intensity setting defaults to 'off'; flipped to
    // 'aggressive' for the 1.0 rollout (no code change needed).
    m_upgrade_banner.init();

    // Initialize CrashReporter (independent of telemetry)
    // Write mock crash file first if --mock-crash flag is set (requires --test)
    const std::string user_config_dir = helix::get_user_config_dir();
    if (get_runtime_config()->mock_crash) {
        crash_handler::write_mock_crash_file(user_config_dir + "/crash.txt");
        spdlog::info("[Application] Wrote mock crash file for testing");
    }
    helix::CrashHistory::instance().init(user_config_dir);
    m_crash_reporter.init(user_config_dir);
    // Before any backend exists: one built earlier sees none of its saved state.
    AmsBackend::init_persistent_state(user_config_dir);

    // Initialize TelemetryManager (opt-in, default OFF)
    // Note: record_session() is called after m_session.init_panel_subjects() so that
    // SettingsManager subjects are ready and the enabled state can be synced.
    // The identity lives in the state root, out of the install root an update
    // replaces and out of the Klipper config tree web UIs and backups expose.
    // Test mode keeps it in its own config dir, as it does the settings backups.
    TelemetryManager::instance().init(user_config_dir, get_runtime_config()->is_test_mode()
                                                           ? std::string{}
                                                           : app_get_state_root());
#if HELIX_ENABLE_SCREENSAVER
    TelemetryManager::instance().set_screensaver_usage(&ScreensaverManager::instance().usage());
#endif

    // First heap snapshot, before panel construction and XML load. Later
    // snapshots are diffed against this to narrow down which startup phase
    // burns allocator arena on small-RAM devices.
    TelemetryManager::instance().record_memory_snapshot("post_telemetry_init");
}

void Application::init_sound_services() {
    // Initialize SoundManager (audio feedback)
    // Backend detection (PWM, ALSA, SDL) is checked by PrinterCapabilitiesState
    // to show sound settings even without a Klipper beeper output_pin.
    SoundManager::instance().initialize();
    if (SoundManager::plays_startup_sound(get_runtime_config()->is_test_mode())) {
        SoundManager::instance().play("startup", SoundPriority::EVENT);
    }

    // Backend is now picked: seed the backend subjects so the Sound overlay's
    // device-row and Test Tracker bindings resolve correctly. Subjects init
    // before SoundManager, so the values are stale until this refresh.
    AudioSettingsManager::instance().refresh_backend_subjects();

    // Show sound settings immediately if a local backend exists,
    // without waiting for hardware discovery / Klipper connection.
    if (SoundManager::instance().has_backend()) {
        get_printer_state().capabilities_state().set_sound_backend_available(true);
    }
}

void Application::init_volume_keys() {
#if defined(__linux__) && !defined(__ANDROID__)
    // SDL delivers its own volume keys (application_sdl_shortcuts.cpp); reading the
    // evdev nodes as well would step twice per press.
    DisplayBackend* backend = m_display ? m_display->backend() : nullptr;
    if (!backend || backend->type() == DisplayBackendType::SDL) {
        return;
    }
    helix::ui::VolumeHud::instance().set_wake_check(
        [this] { return m_display && m_display->note_wake_key("volume key"); });
    m_volume_keys = std::make_unique<helix::input::VolumeKeyReader>(
        [](int direction, int value) {
            helix::ui::VolumeHud::instance().key_event(direction, value);
        },
        [] {
            std::vector<std::string> paths;
            for (const auto& device : helix::input::find_volume_key_devices()) {
                paths.push_back(device.path);
            }
            return paths;
        },
        [backend](lv_indev_t* indev, int fd) { backend->add_input_wake_source(indev, fd); });
    m_volume_keys->start();
    // Its input device was made after the refresh pacing was applied to the others.
    helix::apply_refresh_timing(m_display->refresh_timing());
#endif
}

#ifdef __ANDROID__
namespace {

/// HelixActivity's own account of its window. False when the bridge is unavailable.
bool android_activity_on_screen() {
    auto* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    jclass cls = env ? helix::android::helix_activity_class(env) : nullptr;
    jmethodID method = cls ? env->GetStaticMethodID(cls, "isOnScreen", "()Z") : nullptr;
    const bool shown = method && env->CallStaticBooleanMethod(cls, method) == JNI_TRUE;
    if (env && env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return shown;
}

std::string android_activity_state() {
    auto* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    jclass cls = env ? helix::android::helix_activity_class(env) : nullptr;
    jmethodID method =
        cls ? env->GetStaticMethodID(cls, "describeWindowState", "()Ljava/lang/String;") : nullptr;
    auto text = method ? static_cast<jstring>(env->CallStaticObjectMethod(cls, method)) : nullptr;
    if (env && env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }
    std::string state;
    if (text) {
        if (const char* chars = env->GetStringUTFChars(text, nullptr)) {
            state = chars;
            env->ReleaseStringUTFChars(text, chars);
        }
        env->DeleteLocalRef(text);
    }
    return state;
}

} // namespace
#endif

namespace {

/// Lines of the log ring a freeze report keeps: the last minutes before the freeze.
constexpr int kFreezeLogLines = 300;

/// The report survives the restart that ends a freeze; the log ring does not.
void save_freeze(helix::freeze_report::Freeze freeze, bool loop_in_background) {
#ifdef __ANDROID__
    freeze.host_state = android_activity_state();
#endif
    if (loop_in_background) {
        freeze.host_state += " loop-thinks=background";
    }
    if (const auto stat = helix::read_proc_stat()) {
        freeze.process_thread.state = stat->state;
    }
    freeze.process_thread.wchan = helix::read_main_thread_wchan().value_or("");
    spdlog::error("[Freeze] {} for {}ms; {}", freeze.what, freeze.stalled_ms, freeze.host_state);
    // Logged as well, so the live log shows the stack while the app is still stuck.
    for (size_t i = 0; i < freeze.stack.size(); ++i) {
        spdlog::error("[Freeze] #{} {}", i, freeze.stack[i]);
    }
    freeze.log_tail = helix::logging::tail_ring_buffer(kFreezeLogLines);
    helix::freeze_report::save(freeze);
}

} // namespace

#ifdef __ANDROID__
// The SDL software backend's frame counter; it declares it in no header.
extern "C" uint32_t lv_sdl_sw_update_times(lv_display_t* display, uint64_t* upload_ns,
                                           uint64_t* copy_ns, uint64_t* present_ns);

void Application::watch_presented_frames(uint32_t now_ms) {
    uint64_t upload = 0, copy = 0, present = 0;
    const uint32_t serial =
        lv_sdl_sw_update_times(lv_display_get_default(), &upload, &copy, &present);
    if (serial == m_present_serial) {
        return;
    }
    m_present_serial = serial;
    // SDL_RenderPresent() returns nothing: the thread's error string is where a failed
    // eglSwapBuffers or eglMakeCurrent shows. It stays set until cleared.
    const std::string error = SDL_GetError();
    const bool failed = error.find("eglSwapBuffers") != std::string::npos ||
                        error.find("eglMakeCurrent") != std::string::npos ||
                        error.find("not been made current") != std::string::npos;
    if (failed) {
        SDL_ClearError();
    }
    const uint32_t failing_ms = m_present_watch.failing_ms(now_ms);
    if (m_present_watch.frame(failed, now_ms)) {
        helix::freeze_report::Freeze freeze;
        freeze.what = "frames not reaching the screen: " + error;
        freeze.stalled_ms = failing_ms;
        save_freeze(std::move(freeze), app_backgrounded());
    }
}

void Application::restart_presented_frame_watch() {
    // SDL restores the GL context as the app returns, and an attempt that failed on the
    // way leaves its error set after the context is good again.
    SDL_ClearError();
    m_present_watch.reset();
}
#endif

bool Application::host_shows_app() {
#ifdef __ANDROID__
    return android_activity_on_screen();
#else
    return !app_backgrounded();
#endif
}

void Application::report_main_loop_stall(uint32_t stalled_ms) {
    // Android parks the SDL event pump, and with it the main loop, for as long
    // as the activity is stopped: that stall is the platform, not a hang.
    if (!host_shows_app()) {
        // Info, not debug: this lands right under the monitor's "has not ticked"
        // error in a debug bundle and says that line is not a hang.
        spdlog::info("[Application] Main loop stalled {}ms in the background; not a hang",
                     stalled_ms);
        return;
    }
    // Runs on the monitor thread. record_error() is documented as safe from
    // background threads, and deliberately so here: the UI thread is the thing
    // that is wedged, so anything routed through UpdateQueue would never be
    // delivered.
    helix::HangMemoryContext memory;
    const auto sys = helix::get_system_memory_info();
    if (sys.total_kb > 0) {
        memory.mem_available_mb = static_cast<int64_t>(sys.available_mb());
    }
    memory.pressure = helix::MemoryMonitor::instance().pressure_level();
    // /proc/self is the main thread's, so its stat line and wchan describe the stalled
    // thread, not this one. The stat line is read once: fault count and state both
    // come from that record.
    helix::HangThreadState thread;
    if (const auto stat = helix::read_proc_stat()) {
        memory.major_faults = stat->major_faults;
        thread.state = stat->state;
    }
#ifdef __ANDROID__
    // The loop runs on SDL's thread there; /proc/self describes Android's UI thread.
    const int tid = helix::MainLoopHeartbeat::thread_id();
    const std::string task = fmt::format("/proc/self/task/{}/", tid);
    const auto loop_stat = helix::read_proc_stat((task + "stat").c_str());
    thread.state = loop_stat ? loop_stat->state : "";
    thread.wchan = helix::read_main_thread_wchan((task + "wchan").c_str()).value_or("");
#else
    const int tid = getpid(); // the loop runs on the process's first thread
    thread.wchan = helix::read_main_thread_wchan().value_or("");
#endif
    // Warn, not debug: a debug bundle carries it and shows what the event says about the wait.
    spdlog::warn("[Application] main loop stalled {}ms: state={} wchan={}", stalled_ms,
                 thread.state.empty() ? "unknown" : thread.state,
                 thread.wchan.empty() ? "none" : thread.wchan);
    helix::freeze_report::Freeze freeze;
    freeze.what = "main loop stopped";
    freeze.stalled_ms = stalled_ms;
    freeze.loop_thread = {thread.state, thread.wchan};
    // Saved before the stuck thread is signaled, and again with its stack.
    save_freeze(freeze, app_backgrounded());
    freeze.stack = helix::freeze_report::capture_stack(tid);
    if (!freeze.stack.empty()) {
        save_freeze(std::move(freeze), app_backgrounded());
    }
    TelemetryManager::instance().record_main_loop_hang(stalled_ms, memory, thread);
    crash_handler::breadcrumb::note("main_loop", "hang");
}

void Application::init_monitoring_services() {
    // Phase 14d: Built-in screen server, if the user shares the screen (#1825)
    helix::RemoteScreenService::instance().init(&m_display->remote_screen());
    helix::RemoteScreenService::instance().watch_print_state();

    // Phase 15: Start memory monitoring (logs at TRACE level, -vvv)
    helix::MemoryMonitor::instance().start(5000);
    helix::MemoryMonitor::instance().set_warning_callback(
        [](const helix::MemoryWarningEvent& event) {
            TelemetryManager::instance().record_memory_warning(event);
        });

    // Main-loop hang detection. A deadlocked UI thread leaves the process
    // alive and the screen lit, so the watchdog (which only supervises exit)
    // cannot see it and the user just gets a panel that ignores touch.
    //
    // Detection only: this reports and does not kill. The abort lives behind
    // one guarded call site below.
    {
        uint32_t hang_ms = helix::MainLoopHangDetector::kDefaultThresholdMs;
#ifdef __ANDROID__
        // Someone looking at a frozen tablet force-stops it well inside a minute, and
        // only time with the window on screen counts here.
        hang_ms = 20000;
#endif
        if (const char* env = std::getenv("HELIX_HANG_THRESHOLD_SEC")) {
            char* end = nullptr;
            const long secs = std::strtol(env, &end, 10);
            if (end != env && secs >= 0 && secs <= 3600) {
                hang_ms = static_cast<uint32_t>(secs) * 1000u;
                spdlog::info("[Application] Main-loop hang threshold overridden to {}s{}", secs,
                             secs == 0 ? " (disabled)" : "");
            } else {
                spdlog::warn("[Application] Ignoring bad HELIX_HANG_THRESHOLD_SEC='{}' "
                             "(want 0-3600)",
                             env);
            }
        }
        helix::MemoryMonitor::instance().set_hang_threshold_ms(hang_ms);
    }
    helix::MemoryMonitor::instance().set_hang_callback(
        [](uint32_t stalled_ms) { Application::report_main_loop_stall(stalled_ms); });

#ifdef __ANDROID__
    helix::MemoryMonitor::instance().set_app_shown_query(&Application::host_shows_app);
#endif

    // LVGL's decoded-image cache follows the pressure level from DisplayManager's own
    // poll (DisplayManager::on_memory_pressure): emptied and held empty from a warning.

    // Drop all live G-code viewer state on critical pressure. ParsedGCodeFile
    // + GPU geometry can easily run hundreds of MB; on devices that nominally
    // have plenty of RAM but accumulate process RSS (telemetry: pi32 held
    // 632MB through and post-print), this is the largest single reclamation
    // available. Each viewer's clear callback (installed by the owning panel)
    // also flips the panel's mode subject back to thumbnail so the user sees
    // the slicer preview rather than a blank rectangle.
    helix::MemoryMonitor::instance().add_pressure_responder([](helix::MemoryPressureLevel level) {
        if (level >= helix::MemoryPressureLevel::critical) {
            helix::ui::queue_update("Application::run", []() {
                crash_handler::breadcrumb::note("gcode_viewer", "pressure_clear");
                helix::ui::gcode_viewer_clear_all_active();
            });
        }
    });

    // Closed overlays keep their trees within a RAM budget, so a reopen skips
    // the build; warning pressure gives them all back.
    helix::ui::OverlayRetention::instance().enable();

    // The screens opened most, built in quiet moments after boot so their first
    // open skips the build. Each step is one screen.
    auto& prewarm = helix::ui::OverlayPrewarm::instance();
    prewarm.add("Filament manage view", [] {
        auto* backend = AmsState::instance().get_backend();
        if (!backend) {
            return;
        }
        const AmsSystemInfo info = backend->get_system_info();
        if (info.unit_count() == 0) {
            return;
        }
        // on_closed() leaves the new tree as a close would: setup() starts the sidebar,
        // which follows every status update until the panel closes. A tree already built
        // may be on screen in a side band, so it is left alone.
        if (helix::ui::ams_view_for(info) == helix::ui::AmsView::Overview) {
            const auto* built = helix::lazy_global_if_exists<AmsOverviewPanel>();
            if (!built || !built->get_panel()) {
                get_global_ams_overview_panel().on_closed();
            }
        } else {
            const auto* built = get_existing_ams_panel();
            if (!built || !built->get_panel()) {
                get_global_ams_panel().on_closed();
            }
        }
    });
    prewarm.add("Motion", [] { get_global_motion_panel().prebuild(lv_screen_active()); });
    prewarm.add("Temperature Graph",
                [] { get_global_temp_graph_overlay().prebuild(lv_screen_active()); });
    prewarm.start();

    // Return the heap those responders freed to the OS, once per rise to
    // warning or critical. Freed heap stays in glibc's arenas otherwise, so RSS
    // barely moves and the box gains nothing. Registered after the two above so
    // its UI-queue hop runs behind theirs; the trim itself walks every arena
    // under its lock, so it runs on a worker.
    if (helix::heap_trim_supported()) {
        helix::MemoryMonitor::instance().add_pressure_responder(
            // Shared, not captured by value: the monitor copies its responder
            // list for every dispatch. Responders run only on the monitor
            // thread, so the state needs no lock.
            [state =
                 std::make_shared<helix::HeapReleaseState>()](helix::MemoryPressureLevel level) {
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                if (!helix::should_release_heap_on_pressure(*state, level, now_ms))
                    return;
                helix::ui::queue_update("Application::heap_release", []() {
                    crash_handler::breadcrumb::note("heap", "pressure_trim");
                    helix::http::HttpExecutor::fast().submit([] { helix::release_free_heap(); });
                });
            });
    }
}

void Application::check_wifi_availability() {
    // Bring WiFi up at startup instead of waiting for a UI screen to construct
    // the manager. get_wifi_manager() creates the silent global instance, whose
    // constructor builds the backend (null when there is no hardware) and
    // start_async()es it — which is also where credentials are re-applied on
    // firmwares whose wpa_supplicant discards them.
    //
    // Bringup is not gated on is_wifi_expected(): it defaults to false and is absent
    // from settings.json on a Snapmaker U1, which would then never start WiFi at boot.
    auto wifi = get_wifi_manager();

    // An IPv4 change the user never kept is undone at boot.
    helix::settings::start_ipv4_startup_revert();

    // Link telemetry runs from boot, not only while a WiFi screen is open.
    helix::WifiLinkMonitor::instance().start();

    // wifi_expected keeps its original meaning: the user configured WiFi, so
    // tell them if the hardware has since disappeared.
    if (!m_config || !m_config->is_wifi_expected()) {
        return;
    }

    if (wifi && !wifi->has_hardware()) {
        NOTIFY_ERROR_MODAL(lv_tr("WiFi Unavailable"),
                           lv_tr("WiFi was configured but hardware is not available. "
                                 "Check system configuration."));
    }
}
