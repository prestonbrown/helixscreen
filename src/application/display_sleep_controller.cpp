// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display_sleep_controller.h"

#include "ui_lock_screen.h"
#include "ui_nav_manager.h"

#include "app_globals.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "display/lv_display_private.h" // flush_cb access
#include "display_awake_hold.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "lock_manager.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "screen_hide_hold.h"
#include "system/telemetry_manager.h"

#if HELIX_ENABLE_SCREENSAVER
#include "screensaver.h"
#endif

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#ifdef __ANDROID__
#include "system/android_jni.h"

#include <SDL_system.h>
#include <jni.h>

// JNI bridge to HelixActivity's window flags (#1245)
//
// Mirrors android_set_navbar_always_visible() in display_settings_manager.cpp —
// same guard shape, same ExceptionClear() on every failure path, and the same
// shared helix_activity_class() for class resolution. It lives HERE rather than
// being exported from display_settings_manager.h because DisplaySleepController is the
// only caller: which mechanism cuts the panel is display-output policy, not a
// persisted setting.
// Putting an Android-only declaration in the settings header to reach it would
// file the API under the wrong owner. There is exactly one copy of each helper.
//
// Note we do NOT use SDL_EnableScreenSaver()/SDL_DisableScreenSaver(), which
// reach the same window flag via COMMAND_SET_KEEP_SCREEN_ON: they early-return
// when SDL's cached suspend_screensaver already matches, so a re-assert after
// Android recreates the window is silently dropped. HelixActivity keeps the
// desired state in a static and re-applies it from onResume(), which is the
// behaviour we actually need.

/// Ask HelixActivity to add/clear FLAG_KEEP_SCREEN_ON (applied on the UI thread).
static void android_set_keep_screen_on(bool keep_on) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env)
        return;

    // Cached global ref owned by helix_activity_class() — never released here.
    jclass cls = helix::android::helix_activity_class(env);
    if (!cls)
        return;

    jmethodID method = env->GetStaticMethodID(cls, "setKeepScreenOn", "(Z)V");
    if (!method) {
        env->ExceptionClear();
        return;
    }

    env->CallStaticVoidMethod(cls, method, static_cast<jboolean>(keep_on));
    if (env->ExceptionCheck())
        env->ExceptionClear();
}

/// Read HelixActivity's count of resumes and focus gains. Returns 0 when the bridge is
/// unavailable; both the sleep-entry capture and the idle poll go through this
/// same function, so a bridge that is uniformly broken reads 0 == 0 and simply
/// never self-wakes. A bridge that breaks *between* the two reads costs one
/// spurious wake, which is the harmless direction (the panel is already lit).
static int android_get_wake_seq() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env)
        return 0;

    jclass cls = helix::android::helix_activity_class(env);
    if (!cls)
        return 0;

    jmethodID method = env->GetStaticMethodID(cls, "getWakeSeq", "()I");
    if (!method) {
        env->ExceptionClear();
        return 0;
    }

    jint seq = env->CallStaticIntMethod(cls, method);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return 0;
    }
    return static_cast<int>(seq);
}

static constexpr uint32_t kNeverSleepsRecheckMs = 10000;

/// True when Android will never turn the panel off on its own: kiosk mode, "Stay
/// awake" while plugged in, or a "never" screen timeout (HelixActivity.hostNeverSleeps()).
/// Read at every sleep entry so a settings change takes effect without a restart, and
/// every kNeverSleepsRecheckMs while asleep, since an unplug changes it.
static bool android_host_never_sleeps() {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env)
        return false;

    jclass cls = helix::android::helix_activity_class(env);
    if (!cls)
        return false;

    jmethodID method = env->GetStaticMethodID(cls, "hostNeverSleeps", "()Z");
    if (!method) {
        env->ExceptionClear();
        return false;
    }

    const jboolean never_sleeps = env->CallStaticBooleanMethod(cls, method);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
    }
    return never_sleeps == JNI_TRUE;
}

/// Ask HelixActivity to set the window brightness override to its minimum (true)
/// or BRIGHTNESS_OVERRIDE_NONE (false); applied on the UI thread.
static void android_set_window_dim(bool dim) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env)
        return;

    jclass cls = helix::android::helix_activity_class(env);
    if (!cls)
        return;

    jmethodID method = env->GetStaticMethodID(cls, "setWindowDim", "(Z)V");
    if (!method) {
        env->ExceptionClear();
        return;
    }

    env->CallStaticVoidMethod(cls, method, static_cast<jboolean>(dim));
    if (env->ExceptionCheck())
        env->ExceptionClear();
}
#endif // __ANDROID__

#ifdef HELIX_PLATFORM_IOS
#include "application.h"

#include <SDL.h>
#endif

#ifdef HELIX_SANDBOXED_APP_BUILD
/// A counter the OS advances each time it hands the screen back to the app.
static int host_wake_seq() {
#ifdef __ANDROID__
    return android_get_wake_seq();
#else
    // Locking the screen backgrounds an iOS app and unlocking brings it back.
    return Application::foreground_seq();
#endif
}
#endif

namespace helix {

DisplaySleepController::DisplaySleepController(DisplaySleepHost host) : m_host(std::move(host)) {}

// A controller that slept without LVGL teardown abandoning its state still owns a
// full-screen black overlay on the top layer and a hold that hides the active screen.
DisplaySleepController::~DisplaySleepController() {
    if (lv_is_initialized()) {
        stop_fade_timer();
        destroy_sleep_overlay();
        show_screen_after_dark_panel();
    }
}

void DisplaySleepController::configure(const DisplaySleepConfig& config) {
    m_use_hardware_blank = config.use_hardware_blank;
    m_use_power_off = config.use_power_off;
    m_sleep_backlight_off = config.sleep_backlight_off;
    m_dim_timeout_sec = config.dim_timeout_sec;
    m_dim_brightness_percent = config.dim_brightness_percent;
    m_fade_enabled = config.fade_enabled;
}

// Sleep entry

void DisplaySleepController::enter_sleep(int timeout_sec) {
    DisplayBackend* backend = m_host.backend.get();
    if (m_fade_phase == FadePhase::Out) {
        return;
    }
#if HELIX_ENABLE_SCREENSAVER
    // Stop screensaver before entering full sleep
    if (m_screensaver_active) {
        ScreensaverManager::instance().stop();
        m_screensaver_active = false;
    }
#endif
    m_display_sleeping = true;
#ifdef HELIX_SANDBOXED_APP_BUILD
    // Read before anything darkens the screen, so a return during the entry still wakes it.
    m_wake_seq_at_sleep = host_wake_seq();
#endif

    // A tablet Android keeps awake (kiosk, "Stay awake") would never be darkened by host sleep.
    bool host_never_sleeps = false;
#ifdef __ANDROID__
    host_never_sleeps = android_host_never_sleeps();
#endif
    SleepMechanism mechanism = helix::select_sleep_mechanism(
        helix::platform_host_owns_panel(), m_use_hardware_blank,
        m_use_power_off && backend != nullptr, timeout_sec, host_never_sleeps);

    const SleepFadeMode fade_mode = fade_mode_for(mechanism);
    if (fade_mode != SleepFadeMode::Instant) {
        begin_fade_out(fade_mode, mechanism, timeout_sec);
        return;
    }
    // Instant: a fade that was still running (animations switched off meanwhile) ends here.
    stop_fade_timer();
    m_fade_phase = FadePhase::Idle;
    finish_sleep_entry(mechanism, timeout_sec);
}

void DisplaySleepController::finish_sleep_entry(SleepMechanism mechanism, int timeout_sec) {
    DisplayBackend* backend = m_host.backend.get();
    BacklightBackend* backlight = m_host.backlight.get();
    switch (mechanism) {
    case SleepMechanism::HardwareBlank:
        if (backend) {
            backend->blank_display();
        }
        hide_screen_for_dark_panel();
        break;

    case SleepMechanism::PanelPowerOff:
        // Real panel power-off (fbdev FB_BLANK_POWERDOWN / DRM DPMS off) for
        // HDMI/fbdev devices with no hardware backlight blank (#1049). The panel
        // is actually powered down, so no software overlay is needed. wake()
        // restores power BEFORE lv_refr_now() to honor the #303 wake-race.
        if (backend->power_off()) {
            // Neutralize the flush so the next page-flip can't re-assert DPMS-on
            // and relight the panel on the home screen. Stopping the screensaver
            // above, or any later Klipper-driven invalidation, renders a frame
            // whose DRM commit turns the connector back ON.
            suppress_flush_for_sleep();
        } else {
            // The capability probe disagreed with reality; degrade to the overlay
            // rather than leaving a lit panel with no visual sleep at all.
            mechanism = SleepMechanism::SoftwareOverlay;
            create_sleep_overlay();
        }
        break;

    case SleepMechanism::HostSleep:
        // Android (#1245): no backlight sysfs and no backend blank/power-off, so
        // the only way to genuinely darken the panel is to stop asserting
        // FLAG_KEEP_SCREEN_ON and let Android's own display timeout run. No
        // overlay: a lit black rect would keep the panel on and block the device
        // from ever sleeping, and the app is paused along with the panel.
        set_keep_screen_on(false);
        hide_screen_for_dark_panel();
        break;

    case SleepMechanism::SoftwareOverlay:
        // Software overlay path: do NOT call FBIOBLANK. The overlay alone is
        // sufficient, and FBIOBLANK can race on wake: the framebuffer isn't ready
        // before LVGL renders, leaving a black screen even after the overlay is
        // removed (#303).
        create_sleep_overlay();
        // Android lands here only when it never sleeps the panel itself (kiosk,
        // "Stay awake"): the overlay is black and touch still wakes it, and the
        // minimum window brightness makes the backlight as dark as Android allows.
        // FLAG_KEEP_SCREEN_ON stays asserted so the panel keeps receiving touches.
        if (helix::platform_is_android()) {
            set_window_dim(true);
        }
        break;
    }
    m_last_sleep_mechanism = mechanism;

    if (backlight && backlight->is_available() && m_sleep_backlight_off) {
        backlight->set_brightness(0);
    }
    spdlog::info("[DisplaySleep] Display sleeping ({}{}) after {}s",
                 helix::sleep_mechanism_name(mechanism),
                 m_sleep_backlight_off ? "" : ", backlight kept on", timeout_sec);

    // Notify subscribers (camera stream, etc.) to suspend background work
    for (auto& cb : m_callbacks) {
        cb(true);
    }
}

// Fade into sleep and out on wake

uint32_t DisplaySleepController::fade_now() const {
    return m_fade_clock ? m_fade_clock() : lv_tick_get();
}

int DisplaySleepController::current_brightness_percent() const {
    if (const BacklightBackend* backlight = m_host.backlight.get()) {
        const int percent = backlight->get_brightness();
        if (percent >= 0) {
            return percent;
        }
    }
    return DisplaySettingsManager::instance().user_brightness();
}

SleepFadeMode DisplaySleepController::fade_mode_for(SleepMechanism mechanism) const {
    const BacklightBackend* backlight = m_host.backlight.get();
    const DisplayBackend* backend = m_host.backend.get();
    SleepFadeInputs in;
    in.animations_enabled =
        m_fade_enabled && DisplaySettingsManager::instance().get_animations_enabled();
    in.host_owns_sleep = mechanism == SleepMechanism::HostSleep;
    in.backlight_has_levels =
        backlight && backlight->is_available() && backlight->supports_smooth_fade();
    in.backlight_off_in_sleep = m_sleep_backlight_off;
    in.full_redraw_cheap = backend && backend->full_redraw_is_cheap();
    return select_sleep_fade(in);
}

void DisplaySleepController::start_fade_timer() {
    if (m_fade_timer) {
        return;
    }
    m_fade_timer = lv_timer_create(
        [](lv_timer_t* timer) {
            static_cast<DisplaySleepController*>(lv_timer_get_user_data(timer))->fade_step();
        },
        kSleepFadeStepMs, this);
}

void DisplaySleepController::stop_fade_timer() {
    if (m_fade_timer) {
        helix::ui::lv_timer_cancel_safe(m_fade_timer);
        m_fade_timer = nullptr;
    }
}

void DisplaySleepController::apply_fade_level(double level) {
    if (m_fade_mode == SleepFadeMode::BacklightLevels) {
        const int percent = std::clamp(static_cast<int>(std::lround(level)), 0, 100);
        if (percent == m_fade_last_percent) {
            return;
        }
        m_fade_last_percent = percent;
        if (BacklightBackend* backlight = m_host.backlight.get()) {
            backlight->set_brightness(percent);
        }
        spdlog::trace("[DisplaySleep] fade level {}%", percent);
    } else if (m_fade_mode == SleepFadeMode::Overlay && m_sleep_overlay) {
        const auto opa = static_cast<lv_opa_t>(
            std::clamp(static_cast<int>(std::lround((100.0 - level) * 2.55)), 0, 255));
        if (opa == m_fade_last_opa) {
            return;
        }
        m_fade_last_opa = opa;
        lv_obj_set_style_bg_opa(m_sleep_overlay, opa, 0);
        spdlog::trace("[DisplaySleep] fade overlay opacity {}", static_cast<int>(opa));
    }
}

void DisplaySleepController::begin_fade_out(SleepFadeMode mode, SleepMechanism mechanism,
                                            int timeout_sec) {
    const uint32_t now = fade_now();
    const bool from_fade_in = m_fade_phase == FadePhase::In && m_fade_mode == mode;
    if (m_fade_phase == FadePhase::In && !from_fade_in) {
        stop_fade_timer();
        destroy_sleep_overlay();
    }
    double from = mode == SleepFadeMode::BacklightLevels ? current_brightness_percent() : 100.0;
    if (from_fade_in) {
        from = m_fade.level(now);
    }
    if (mode == SleepFadeMode::BacklightLevels && from <= 0) {
        stop_fade_timer();
        m_fade_phase = FadePhase::Idle;
        finish_sleep_entry(mechanism, timeout_sec);
        return;
    }

    m_fade_mode = mode;
    m_fade_pending_mechanism = mechanism;
    m_fade_pending_timeout_sec = timeout_sec;
    if (from_fade_in) {
        m_fade.retarget(0, kSleepFadeOutMs, false, now, m_fade_target_percent);
    } else {
        m_fade.start(from, 0, kSleepFadeOutMs, false, now);
        m_fade_target_percent = static_cast<int>(std::lround(from));
    }
    m_fade_phase = FadePhase::Out;
    if (mode == SleepFadeMode::Overlay) {
        const auto opa = static_cast<lv_opa_t>(std::lround((100.0 - from) * 2.55));
        create_sleep_overlay(/*hold_screen=*/false, opa);
    }
    m_fade_last_percent = -1;
    start_fade_timer();
    spdlog::info("[DisplaySleep] Fading out ({}) from {:.0f}%", sleep_fade_mode_name(mode), from);
}

int DisplaySleepController::backlight_fade_target(int user_percent) const {
    const BacklightBackend* backlight = m_host.backlight.get();
    return backlight ? std::min(user_percent, backlight->max_brightness()) : user_percent;
}

void DisplaySleepController::reverse_fade_out() {
    const uint32_t now = fade_now();
    const bool levels = m_fade_mode == SleepFadeMode::BacklightLevels;
    const int target =
        levels ? backlight_fade_target(DisplaySettingsManager::instance().user_brightness()) : 100;
    m_fade_phase = FadePhase::In;
    m_fade_target_percent = target;
    m_fade.retarget(target, kSleepFadeInMs, true, now, target);
    start_fade_timer();
}

void DisplaySleepController::begin_fade_in(SleepFadeMode mode, int user_percent) {
    const bool levels = mode == SleepFadeMode::BacklightLevels;
    m_fade_mode = mode;
    m_fade_phase = FadePhase::In;
    m_fade_target_percent = levels ? backlight_fade_target(user_percent) : 100;
    m_fade_last_percent = 0;
    m_fade_last_opa = LV_OPA_COVER;
    m_fade.start(0, m_fade_target_percent, kSleepFadeInMs, true, fade_now());
    start_fade_timer();
    spdlog::info("[DisplaySleep] Fading in ({})", sleep_fade_mode_name(mode));
}

void DisplaySleepController::fade_step() {
    if (m_fade_phase == FadePhase::Idle) {
        stop_fade_timer();
        return;
    }
    const uint32_t now = fade_now();
    apply_fade_level(m_fade.level(now));
    if (m_fade.finished(now)) {
        finish_fade();
    }
}

void DisplaySleepController::finish_fade() {
    apply_fade_level(m_fade.target());
    stop_fade_timer();
    const FadePhase phase = m_fade_phase;
    m_fade_phase = FadePhase::Idle;
    if (phase == FadePhase::Out) {
        finish_sleep_entry(m_fade_pending_mechanism, m_fade_pending_timeout_sec);
    } else if (m_fade_mode == SleepFadeMode::Overlay) {
        destroy_sleep_overlay();
    }
}

// Host keep-screen-on (Android, #1245)

void DisplaySleepController::set_keep_screen_on(bool keep_on) {
#ifdef __ANDROID__
    if (m_keep_screen_on == keep_on) {
        return; // transition-guarded: don't cross JNI to re-say the same thing
    }
    m_keep_screen_on = keep_on;
    android_set_keep_screen_on(keep_on);
    spdlog::info("[DisplaySleep] Android keep-screen-on: {}", keep_on);
#elif defined(HELIX_PLATFORM_IOS)
    if (m_keep_screen_on == keep_on) {
        return;
    }
    m_keep_screen_on = keep_on;
    // SDL's screensaver switch is UIKit's idle timer: disabled, Auto-Lock never
    // runs; enabled, the device locks on its own schedule.
    if (keep_on) {
        SDL_DisableScreenSaver();
    } else {
        SDL_EnableScreenSaver();
    }
    spdlog::info("[DisplaySleep] iOS idle timer {}", keep_on ? "disabled" : "enabled");
#else
    // Nothing else runs a display timeout behind our back — we own the panel on
    // every non-Android target, so the flag has no meaning and stays asserted.
    (void)keep_on;
#endif
}

void DisplaySleepController::set_window_dim(bool dim) {
#ifdef __ANDROID__
    if (m_window_dimmed == dim) {
        return;
    }
    m_window_dimmed = dim;
    android_set_window_dim(dim);
    spdlog::info("[DisplaySleep] Android window brightness override: {}", dim ? "minimum" : "none");
#else
    (void)dim;
#endif
}

void DisplaySleepController::follow_host_never_sleeps(bool host_never_sleeps) {
    const SleepMechanism next =
        helix::android_sleep_after_host_change(m_last_sleep_mechanism, host_never_sleeps);
    if (next == m_last_sleep_mechanism) {
        return;
    }
    if (next == SleepMechanism::HostSleep) {
        // The overlay and the dim stay up; Android's own timeout now powers the panel off.
        set_keep_screen_on(false);
    } else {
        // Android keeps the panel on from here, so darken it ourselves and let touch wake it.
        // Host sleep already hides the screen, so the overlay takes no hold of its own.
        create_sleep_overlay(/*hold_screen=*/false);
        set_window_dim(true);
        set_keep_screen_on(true);
    }
    spdlog::info("[DisplaySleep] Android {} the panel awake: sleeping by {} now",
                 host_never_sleeps ? "keeps" : "no longer keeps",
                 helix::sleep_mechanism_name(next));
    m_last_sleep_mechanism = next;
}

// Software sleep overlay

void DisplaySleepController::create_sleep_overlay(bool hold_screen, lv_opa_t opa) {
    if (!m_sleep_overlay) {
        m_sleep_overlay = lv_obj_create(lv_layer_top());
        lv_obj_set_size(m_sleep_overlay, lv_pct(100), lv_pct(100));
        lv_obj_set_style_bg_color(m_sleep_overlay, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(m_sleep_overlay, opa, 0);
        lv_obj_set_style_border_width(m_sleep_overlay, 0, 0);
        lv_obj_set_style_pad_all(m_sleep_overlay, 0, 0);
        lv_obj_set_clickable(m_sleep_overlay, false);
        m_fade_last_opa = opa;
        spdlog::debug("[DisplaySleep] Software sleep overlay created");
    }
    if (hold_screen && !m_overlay_holds_screen) {
        helix::active_screen_hide_hold().acquire(lv_screen_active());
        m_overlay_holds_screen = true;
    }
}

void DisplaySleepController::release_overlay_hold() {
    if (m_overlay_holds_screen) {
        m_overlay_holds_screen = false;
        helix::active_screen_hide_hold().release();
    }
}

void DisplaySleepController::destroy_sleep_overlay() {
    if (!m_sleep_overlay) {
        return;
    }
    lv_obj_delete(m_sleep_overlay);
    m_sleep_overlay = nullptr;
    release_overlay_hold();
    spdlog::debug("[DisplaySleep] Software sleep overlay destroyed");
}

// A panel the controller or the OS has darkened still receives every frame LVGL draws.
// Hiding the active screen drops those invalidations and skips the drawing.
void DisplaySleepController::hide_screen_for_dark_panel() {
    if (m_screen_hidden_for_dark_panel) {
        return;
    }
    helix::active_screen_hide_hold().acquire(lv_screen_active());
    m_screen_hidden_for_dark_panel = true;
}

void DisplaySleepController::show_screen_after_dark_panel() {
    if (!m_screen_hidden_for_dark_panel) {
        return;
    }
    m_screen_hidden_for_dark_panel = false;
    helix::active_screen_hide_hold().release();
}

// Power-off flush suppression (#1049)

namespace {
// No-op flush used while the panel is powered off: it must still signal "ready"
// or LVGL stalls waiting for the flush to complete, but it commits nothing to the
// framebuffer — so no DRM page-flip happens to re-assert DPMS-on.
void sleep_noop_flush_cb(lv_display_t* disp, const lv_area_t* /*area*/, uint8_t* /*px*/) {
    lv_display_flush_ready(disp);
}
} // namespace

void DisplaySleepController::suppress_flush_for_sleep() {
    lv_display_t* display = m_host.display;
    if (m_flush_suppressed_for_sleep || !display) {
        return;
    }
    // Stop invalidations from scheduling renders AND swap the flush callback for a
    // no-op. Pausing the refresh timer alone is insufficient: any invalidation
    // fires LV_EVENT_REFR_REQUEST, which resumes the timer (see the identical note
    // in Application's splash suppression). With the flush neutralized, even a
    // render that slips through commits nothing, so the powered-off panel can't be
    // relit by a stray page-flip (#1049).
    lv_display_enable_invalidation(display, false);
    m_saved_flush_cb_for_sleep = display->flush_cb;
    lv_display_set_flush_cb(display, sleep_noop_flush_cb);
    m_flush_suppressed_for_sleep = true;
    // Nothing on the screen is drawn now, so it is hidden: widgets that wait on
    // their own draw (the G-code viewer's stall watchdog) read it as not visible.
    helix::active_screen_hide_hold().acquire(lv_screen_active());
    spdlog::debug("[DisplaySleep] Flush suppressed while panel powered off");
}

void DisplaySleepController::hold_flush_for_power_off() {
    suppress_flush_for_sleep();
    m_flush_held_for_power_off = true;
}

void DisplaySleepController::restore_flush_after_sleep() {
    if (!m_flush_suppressed_for_sleep || m_flush_held_for_power_off) {
        return;
    }
    m_flush_suppressed_for_sleep = false;
    if (m_host.display) {
        m_host.restore_flush_cb(m_saved_flush_cb_for_sleep);
        lv_display_enable_invalidation(m_host.display, true);
    }
    m_saved_flush_cb_for_sleep = nullptr;
    helix::active_screen_hide_hold().release();
    spdlog::debug("[DisplaySleep] Flush restored on wake");
}

// Idle tick

void DisplaySleepController::report_screen_use() {
#if HELIX_ENABLE_SCREENSAVER
    const bool preview = m_screensaver_is_preview;
#else
    constexpr bool preview = false;
#endif
    const bool in_use = !m_display_sleeping && (!m_display_dimmed || preview);
    if (in_use == m_in_use) {
        return;
    }
    m_in_use = in_use;
    for (auto& cb : m_in_use_callbacks) {
        cb(in_use);
    }
}

void DisplaySleepController::tick() {
    tick_decide_and_act();
    report_screen_use();
    const int sleep_code =
        helix::display_sleep_code(m_display_sleeping, m_display_dimmed, m_last_sleep_mechanism);
    helix::telemetry_context::display_sleep.publish(sleep_code);
#if HELIX_ENABLE_SCREENSAVER
    helix::telemetry_context::screensaver_active.store(m_screensaver_active,
                                                       std::memory_order_relaxed);
#endif
    // Dimmed, asleep or under a screensaver (which dims): nobody is looking.
    TelemetryManager::instance().notify_screen_idle(sleep_code != 0);
}

void DisplaySleepController::tick_decide_and_act() {
    BacklightBackend* backlight = m_host.backlight.get();
#if HELIX_ENABLE_SCREENSAVER
    ScreensaverManager::instance().on_idle_check_tick();
    // HELIX_SCREENSAVER_NOW: owe a screensaver from the first tick; decide_idle() starts it
    // once startup's activity has passed. A registered saver name picks that saver; any other
    // value the configured one, or flying toasters.
    static bool screensaver_force_checked = false;
    if (!screensaver_force_checked) {
        screensaver_force_checked = true;
        if (const char* env = std::getenv("HELIX_SCREENSAVER_NOW")) {
            const ScreensaverType force_type =
                helix::ui::resolve_screensaver_now(env, ScreensaverManager::configured_type());
            spdlog::info("[DisplaySleep] HELIX_SCREENSAVER_NOW={}, forcing screensaver type {}",
                         env, static_cast<int>(force_type));
            m_forced_saver_type = static_cast<int>(force_type);
        }
    }
#endif

    // A job taking the machine wakes the display once, whatever sleep-while-printing says:
    // a print started from Mainsail, Fluidd or a slicer shows itself on the screen. The
    // edge is the lifecycle leaving a state without a job, so later frames of the same
    // print, pause and resume, and a reconnect that re-reports a job this screen already
    // knew of (the lifecycle holds its value through a dropped connection) never wake it.
    // The wake restarts the idle clock; after it the usual rules below apply.
    const auto lifecycle = get_printer_state().print_state().get_print_lifecycle();
    const bool print_started =
        job_holds_machine(lifecycle) && !job_holds_machine(m_last_print_lifecycle);
    m_last_print_lifecycle = lifecycle;
    if (print_started) {
        spdlog::debug("[DisplaySleep] Print started ({}) while {}",
                      helix::print_state_name(lifecycle),
                      m_display_sleeping ? "sleeping; waking display"
                      : m_display_dimmed ? "dimmed; waking display"
                                         : "awake; idle clock restarted");
        lv_display_trigger_activity(lv_display_get_default());
    }

    // A job or a waiting view holds the screen up only while the screen can still see the
    // job: Moonraker up and Klipper ready, which is what nav_buttons_enabled means. After a
    // long outage of either, the last-known print may have ended long ago.
    const bool job_visible =
        lv_subject_get_int(get_printer_state().network_state().get_nav_buttons_enabled_subject()) ==
        1;
    const bool holds_apply = m_disconnected_hold_lapse.holds_apply(job_visible, lv_tick_get());
    {
        namespace tc = helix::telemetry_context;
        tc::job_holding_machine.store(job_holds_machine(lifecycle), std::memory_order_relaxed);
        tc::awake_hold_held.store(helix::display_awake_hold().is_held(), std::memory_order_relaxed);
        tc::awake_holds_lapsed.store(!holds_apply, std::memory_order_relaxed);
    }
    if (holds_apply != m_holds_applied) {
        m_holds_applied = holds_apply;
        if (holds_apply) {
            spdlog::info("[DisplaySleep] Moonraker and Klipper are back; awake holds apply again");
        } else {
            spdlog::info("[DisplaySleep] Moonraker or Klipper down for {}s; awake holds lapse "
                         "(job held: {}, awake hold: {})",
                         helix::kDisconnectedHoldLapseMs / 1000, job_holds_machine(lifecycle),
                         helix::display_awake_hold().is_held());
        }
    }

    // If sleep-while-printing is disabled, inhibit *entering* sleep/dim during
    // active prints. We still need to honor wake-from-sleep touches: the
    // display may have entered sleep BEFORE the print started, and bailing out
    // here would strand the user on a blank screen for the duration of the
    // print.
    bool inhibit_sleep_entry = false;
    if (holds_apply && !DisplaySettingsManager::instance().get_sleep_while_printing()) {
        // Lifecycle: a user who turned off sleep-while-printing wants the
        // screen up through the pre-print homing too, which is when they are
        // most likely to be watching.
        if (job_holds_machine(lifecycle)) {
            // Reset LVGL activity timer so we don't immediately sleep when print ends
            lv_display_trigger_activity(lv_display_get_default());
            inhibit_sleep_entry = true;
        }
    }
    // A view waiting on the user mid-operation holds the screen up regardless.
    if (holds_apply && helix::display_awake_hold().is_held()) {
        lv_display_trigger_activity(lv_display_get_default());
        inhibit_sleep_entry = true;
    }

    int sleep_timeout_sec = DisplaySettingsManager::instance().get_display_sleep_sec();

    // Get LVGL inactivity time (milliseconds since last touch/input)
    uint32_t inactive_ms = lv_display_get_inactive_time(nullptr);

    // Periodic debug logging (every 30 seconds when inactive > 10s)
    static uint32_t last_log_time = 0;
    uint32_t now = DisplayManager::get_ticks();
    if (inactive_ms > 10000 && (now - last_log_time) >= 30000) {
        spdlog::trace(
            "[DisplaySleep] Sleep check: inactive={}s, dim_timeout={}s, sleep_timeout={}s, "
            "dimmed={}, sleeping={}, backlight={}",
            inactive_ms / 1000, m_dim_timeout_sec, sleep_timeout_sec, m_display_dimmed,
            m_display_sleeping, backlight ? "yes" : "no");
        last_log_time = now;
    }

#ifdef __ANDROID__
    // "Stay awake while plugged in" changes with the cable, so a sleep under way follows it.
    if (m_display_sleeping && m_fade_phase == FadePhase::Idle &&
        now - m_never_sleeps_checked_ms >= kNeverSleepsRecheckMs) {
        m_never_sleeps_checked_ms = now;
        follow_host_never_sleeps(android_host_never_sleeps());
    }
#endif

    // The user coming back to the app wakes it, however it sleeps (#1245, #2370): the
    // panel powered on again, a return from the home screen, the notification shade
    // closed. None of these is a touch, and the activity on_enter_foreground() reports is
    // older than kIdleActivityWindowMs by now on a slow tablet, so the check below cannot
    // be relied on. This function only runs while foregrounded (the run loop
    // short-circuits on m_backgrounded).
    //
    // The awake case is the matching invariant: the host must never be left free
    // to sleep, nor the window dimmed, while we consider the display awake, whatever
    // path cleared m_display_sleeping. Both setters are transition-guarded, so an
    // awake tick costs two member compares.
    bool returned_to_app = false;
    if (!m_display_sleeping) {
        set_keep_screen_on(true);
        set_window_dim(false);
    }
#ifdef HELIX_SANDBOXED_APP_BUILD
    else {
        returned_to_app = host_wake_seq() != m_wake_seq_at_sleep;
    }
#endif

    helix::IdleInputs in;
    in.state = m_display_sleeping ? helix::IdleState::Sleeping
               : m_display_dimmed ? helix::IdleState::Dimmed
                                  : helix::IdleState::Awake;
    in.inactive_ms = inactive_ms;
    in.dim_timeout_sec = m_dim_timeout_sec;
    in.sleep_timeout_sec = sleep_timeout_sec;
    in.inhibit_entry = inhibit_sleep_entry;
    in.can_dim = backlight && backlight->supports_dimming();
    in.wake_requested = m_wake_requested;
    in.host_resumed = returned_to_app;
    in.remote_viewer = m_host.remote_viewer_active && m_host.remote_viewer_active();
    in.remote_viewer_arrived = in.remote_viewer && !m_remote_viewer_seen;
    in.print_started = print_started;
    m_remote_viewer_seen = in.remote_viewer;
#if HELIX_ENABLE_SCREENSAVER
    in.has_screensaver = ScreensaverManager::configured_type() != ScreensaverType::OFF;
    in.saver_running = m_screensaver_active;
    in.is_preview = m_screensaver_is_preview;
    in.preview_elapsed_ms = DisplayManager::get_ticks() - m_preview_start_tick_ms;
    in.saver_forced = m_forced_saver_type != static_cast<int>(ScreensaverType::OFF);
#endif

    // Wake on a request from sleep_aware_read_cb (embedded) or on LVGL activity (SDL, where
    // the wrapper is not installed because it breaks mouse device identification).
    // Two-stage idle (#1049): Dim lowers the backlight and/or starts the screensaver,
    // Sleep blanks or powers off. Both timeouts run from the same idle clock.
    const helix::IdleDecision decision = helix::decide_idle(in);
    if (decision.sleep_held != m_remote_sleep_held) {
        m_remote_sleep_held = decision.sleep_held;
        if (decision.sleep_held) {
            // Holding at dim needs something to dim with, or a display already dimmed.
            const bool can_hold_dim =
                in.state == helix::IdleState::Dimmed || in.can_dim || in.has_screensaver;
            spdlog::info("[DisplaySleep] Remote screen viewer present: holding {} instead of "
                         "sleeping after {}s",
                         can_hold_dim ? "at dim" : "awake", inactive_ms / 1000);
        } else {
            spdlog::info("[DisplaySleep] Remote screen sleep hold released ({})",
                         in.remote_viewer ? "display active again" : "viewer gone");
        }
    }

    switch (decision.action) {
    case helix::IdleAction::None:
        break;
    case helix::IdleAction::Wake:
        if (in.remote_viewer_arrived && in.state == helix::IdleState::Sleeping) {
            spdlog::info("[DisplaySleep] Remote screen viewer opened the screen; waking display");
        }
        m_wake_requested = false;
        m_wake_from_input = !print_started;
        wake();
        m_wake_from_input = false;
        break;
    case helix::IdleAction::Sleep:
        enter_sleep(sleep_timeout_sec);
        break;
    case helix::IdleAction::StartSaver:
#if HELIX_ENABLE_SCREENSAVER
        m_display_dimmed = true;
        // Suspend the active panel lifecycle so widget timers (clock, etc.) do not
        // invalidate the UI underneath the screensaver.
        NavigationManager::instance().suspend_active();
        m_lifecycle_suspended = true;
        ScreensaverManager::instance().start(in.saver_forced
                                                 ? static_cast<ScreensaverType>(m_forced_saver_type)
                                                 : ScreensaverManager::configured_type());
        m_forced_saver_type = static_cast<int>(ScreensaverType::OFF);
        m_screensaver_active = true;
        if (backlight) {
            // The screensaver needs enough brightness to be seen, but a higher dim
            // setting wins.
            backlight->set_brightness(std::max(m_dim_brightness_percent, 50));
        }
        if (in.saver_forced) {
            spdlog::info("[DisplaySleep] Screensaver started for HELIX_SCREENSAVER_NOW");
        } else if (decision.sleep_held) {
            spdlog::info("[DisplaySleep] Screensaver started in place of sleep (remote viewer)");
        } else {
            spdlog::info("[DisplaySleep] Screensaver started after {}s inactivity",
                         m_dim_timeout_sec);
        }
#endif
        break;
    case helix::IdleAction::Dim:
        m_display_dimmed = true;
        if (backlight) {
            backlight->set_brightness(m_dim_brightness_percent);
        }
        if (decision.sleep_held) {
            spdlog::info("[DisplaySleep] Display dimmed to {}% in place of sleep (remote viewer)",
                         m_dim_brightness_percent);
        } else {
            spdlog::info("[DisplaySleep] Display dimmed to {}% after {}s inactivity",
                         m_dim_brightness_percent, m_dim_timeout_sec);
        }
        break;
    }
}

void DisplaySleepController::restore_display_output(bool keep_overlay) {
    DisplayBackend* backend = m_host.backend.get();

    // A fade in starts from black: the overlay covers the screen before anything is
    // unblanked, so the first frame shows no picture.
    if (keep_overlay) {
        create_sleep_overlay(/*hold_screen=*/false, LV_OPA_COVER);
        lv_obj_set_style_bg_opa(m_sleep_overlay, LV_OPA_COVER, 0);
        m_fade_last_opa = LV_OPA_COVER;
    }

    // Re-assert the host's keep-screen-on request first (#1245). Unconditional and
    // transition-guarded: if enter_sleep() handed the panel to Android we take it
    // back here, and on every other path (including all non-Android targets) this
    // is a no-op because the flag was never released.
    set_keep_screen_on(true);
    set_window_dim(false);

    // Rendering comes back first, and unconditionally. enter_sleep() engages the
    // suppression on its own, so undoing it must not depend on which panel mechanism is
    // still available now: a backend that has gone away since would fall to the branch
    // below that only removes the overlay, leaving the no-op flush installed. LVGL then
    // keeps painting into it and the panel holds its last frame for good, while every
    // later wake reports success. No-op when suppression was never engaged.
    restore_flush_after_sleep();

    // Undo whatever enter_sleep() did to the panel output, mirroring its branches.
    // This must run BEFORE the post-wake lv_refr_now() (#303 wake-race).
    if (m_use_hardware_blank) {
        // Hardware path: unblank framebuffer (FBIOBLANK was used during sleep).
        if (backend) {
            backend->unblank_display();
        }
    } else if (m_use_power_off && backend) {
        // Power-off path: re-enable rendering, then power the panel back on. The
        // flush must be restored BEFORE the post-wake lv_refr_now() (in
        // wake()) so that synchronous render actually reaches the panel.
        // A software overlay may also exist if a prior power_off() failed and fell
        // back — remove it defensively. restore_flush_after_sleep() is a no-op if
        // suppression was never engaged (overlay fallback).
        restore_flush_after_sleep();
        backend->power_on();
    }
    // Overlay mechanism, or a fallback or fade overlay beside another one: it goes, unless
    // a fade in is about to lift it. Its hold on the screen ends either way.
    if (keep_overlay) {
        release_overlay_hold();
    } else {
        destroy_sleep_overlay();
    }
    show_screen_after_dark_panel();

    // Only after the power-on above: the panel this wake brings back was powered off.
    if (m_stop_power_off_on_wake) {
        m_stop_power_off_on_wake = false;
        m_use_power_off = false;
    }
}

void DisplaySleepController::wake() {
    if (m_host.shutting_down) {
        return; // Shutdown in progress — avoid touching LVGL objects
    }

    if (!m_display_sleeping && !m_display_dimmed) {
        // An owed first frame restores the panel itself; restoring the flush here
        // would page-flip a stale frame onto a panel that is still powered off.
        if (m_wake_frame_owed) {
            return;
        }
        // Reaching here means the display is meant to be awake, so a flush still
        // suppressed is a frozen panel that no later wake would clear.
        restore_flush_after_sleep();
        return; // Already fully awake
    }

    bool was_sleeping = m_display_sleeping;
    bool was_dimmed = m_display_dimmed;
    m_display_sleeping = false;
    m_display_dimmed = false;

#if HELIX_ENABLE_SCREENSAVER
    bool was_preview = m_screensaver_is_preview;
    m_screensaver_is_preview = false;
    m_preview_start_tick_ms = 0;
    if (m_screensaver_active) {
        ScreensaverManager::instance().stop(m_wake_from_input ? helix::SaverRunEnd::TOUCH
                                                              : helix::SaverRunEnd::OTHER);
        m_screensaver_active = false;
    }
    // Told now, with the screen awake, rather than over the saver that replaced it.
    ScreensaverManager::instance().announce_too_heavy();
    // Resume only a suspend this manager requested. enter_sleep() stops the
    // screensaver without resuming, so gating on m_screensaver_active alone
    // would leave the view deactivated after a sleep that followed a dim — but
    // Application's background/foreground pair owns a second suspend of the
    // same latch, and a wake while backgrounded must not steal it.
    if (m_lifecycle_suspended) {
        m_lifecycle_suspended = false;
        NavigationManager::instance().resume_active();
    }
#else
    constexpr bool was_preview = false;
#endif

    // Ends any press LVGL has already started on every pointer, so the wake touch cannot
    // click, long-press or scroll whatever it landed on.
    m_host.cancel_pointer_presses();

    // A swallowed wake touch never reaches LVGL's activity clock, so without this the
    // display would wake and dim or sleep again on the next tick.
    lv_display_trigger_activity(lv_display_get_default());

    // A wake that lands while the fade out is still running finds the panel lit: the fade
    // turns around from its current level and no panel output needs restoring.
    const bool fade_out_pending = was_sleeping && m_fade_phase == FadePhase::Out;
    if (was_sleeping && !fade_out_pending) {
        m_wake_fade_mode = fade_mode_for(m_last_sleep_mechanism);
    }

    const bool in_batch = helix::ui::UpdateQueue::instance().is_draining();
    // A release of the widget hold is refused inside a subject notification, so a frame
    // painted from in here would show held values and leave the hold on.
    const bool in_notification = lv_subject_notifying();
    if (fade_out_pending) {
        reverse_fade_out();
        spdlog::info("[DisplaySleep] Display woken during the fade out; fading back in");
    } else if (was_sleeping && (in_batch || in_notification)) {
        // The rest of this batch and status are not applied in here, so the first frame
        // waits for the loop; the panel stays dark until then.
        m_wake_frame_owed = true;
        spdlog::info("[DisplaySleep] Display woken from sleep inside a {}; first frame owed",
                     in_batch ? "batch" : "subject notification");
    } else {
        if (was_sleeping) {
            render_first_wake_frame();
        }
        const int brightness = restore_user_brightness(was_sleeping);
        spdlog::info("[DisplaySleep] Display woken from {}, brightness restored to {}%",
                     was_sleeping ? "sleep" : "dim", brightness);
    }

    // Auto-lock: show lock screen when waking from sleep or screensaver/dim.
    // Screensaver previews are user-initiated from settings — they didn't go
    // idle, so engaging auto-lock on preview dismiss would be surprising.
    if (helix::wake_should_auto_lock(was_sleeping, was_dimmed, was_preview,
                                     helix::LockManager::instance().auto_lock_enabled(),
                                     helix::LockManager::instance().has_pin())) {
        spdlog::info("[DisplaySleep] Auto-lock engaged on wake");
        helix::LockManager::instance().lock();
        helix::ui::LockScreenOverlay::instance().show();
    }

    // Notify subscribers (camera stream, etc.) to resume background work. A sleep that never
    // finished its fade out never told them it began.
    if (!fade_out_pending) {
        for (auto& cb : m_callbacks) {
            cb(false);
        }
    }
    report_screen_use();
}

void DisplaySleepController::render_first_wake_frame() {
    // Held status and queued observer work land before anything is painted, so the
    // first frame shows current values.
    if (m_host.settle_for_wake_frame) {
        m_host.settle_for_wake_frame();
    }

    // Restore the panel output (unblank / power-on / remove overlay) BEFORE
    // the synchronous render below so the framebuffer is ready when LVGL
    // paints — honoring the #303 black-screen-on-wake race.
    restore_display_output(m_wake_fade_mode == SleepFadeMode::Overlay);

    // Force immediate full render after wake. lv_obj_invalidate() alone only
    // marks dirty regions — the actual render happens on the next timer tick,
    // which can race with framebuffer state changes and leave a black screen
    // on some hardware (#303). lv_refr_now() renders synchronously.
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(nullptr);
}

int DisplaySleepController::restore_user_brightness(bool fade) {
    const int brightness = DisplaySettingsManager::instance().user_brightness();
    BacklightBackend* backlight = m_host.backlight.get();
    const SleepFadeMode mode = fade ? m_wake_fade_mode : SleepFadeMode::Instant;
    m_wake_fade_mode = SleepFadeMode::Instant;
    if (mode == SleepFadeMode::BacklightLevels) {
        begin_fade_in(mode, brightness);
        return brightness;
    }
    if (backlight) {
        backlight->set_brightness(brightness);
    }
    // The backlight is already up behind the black overlay, which lifts over the fade.
    if (mode == SleepFadeMode::Overlay) {
        begin_fade_in(mode, brightness);
    }
    return brightness;
}

void DisplaySleepController::finish_owed_wake_frame() {
    if (!m_wake_frame_owed) {
        return;
    }
    m_wake_frame_owed = false;
    if (m_host.shutting_down || m_display_sleeping) {
        return;
    }
    render_first_wake_frame();
    const int brightness = restore_user_brightness(/*fade=*/true);
    spdlog::info("[DisplaySleep] Display woken from sleep, brightness restored to {}%", brightness);
}

bool DisplaySleepController::request_wake_for_press() {
    // The caller hides this press from LVGL, so it never reaches LVGL's activity clock;
    // m_wake_requested is how the next idle tick learns of it.
    if (!m_display_sleeping && !m_display_dimmed) {
        return false;
    }
    m_wake_requested = true;
    return true;
}

bool DisplaySleepController::note_press(int x, int y) {
    if (!request_wake_for_press()) {
        return false;
    }
    spdlog::debug("[DisplaySleep] Wake touch at ({},{}) while {}: swallowed until release", x, y,
                  m_display_sleeping ? "sleeping" : "dimmed");
    return true;
}

bool DisplaySleepController::note_key_press(const char* key) {
    if (!request_wake_for_press()) {
        return false;
    }
    spdlog::info("[DisplaySleep] Wake by {} while {}: swallowed until release", key,
                 m_display_sleeping ? "sleeping" : "dimmed");
    return true;
}

void DisplaySleepController::note_pointer_lost(bool power_off_explicit) {
    if (!pointer_loss_ends_power_off(m_display_sleeping, m_last_sleep_mechanism)) {
        return;
    }
    // The next tick wakes, as for a touch: the panel powers on and the touch device can
    // come back for DisplayManager's pointer reopen.
    m_wake_requested = true;
    if (m_stop_power_off_on_wake) {
        return;
    }
    m_stop_power_off_on_wake = true;
    if (power_off_explicit) {
        spdlog::warn("[DisplaySleep] Touch device lost while the panel was powered off: its "
                     "touch controller drops when the panel powers off. Waking, and "
                     "overriding /display/panel_power_off for this session; set it to 0 in "
                     "settings.json to stop powering the panel off");
    } else {
        spdlog::warn("[DisplaySleep] Touch device lost while the panel was powered off; "
                     "waking, and panel power-off is disabled for this session. Set "
                     "/display/panel_power_off to 0 in settings.json to make it permanent");
    }
}

#if HELIX_ENABLE_SCREENSAVER
void DisplaySleepController::preview_screensaver(int type) {
    if (m_host.shutting_down || m_screensaver_active) {
        return;
    }
    auto ss_type = static_cast<ScreensaverType>(type);
    if (ss_type == ScreensaverType::OFF) {
        return;
    }

    spdlog::info("[DisplaySleep] Previewing screensaver type {}", type);
    // Suspend active panel so widget timers stop updating the background
    NavigationManager::instance().suspend_active();
    m_lifecycle_suspended = true;
    ScreensaverManager::instance().start(ss_type, /*preview=*/true);
    // Mark display as dimmed so wake() runs on touch; is_preview
    // flag suppresses auto-lock on dismiss.
    m_display_dimmed = true;
    m_screensaver_active = true;
    m_screensaver_is_preview = true;
    m_preview_start_tick_ms = DisplayManager::get_ticks();
}
#endif

void DisplaySleepController::ensure_on() {
    // Force display awake at startup regardless of previous state
    stop_fade_timer();
    m_fade_phase = FadePhase::Idle;
    restore_flush_after_sleep(); // defensive: never start up with flush suppressed
    set_keep_screen_on(true);    // #1245: never inherit a released host sleep lock
    m_display_sleeping = false;
    m_display_dimmed = false;

    const int brightness = DisplaySettingsManager::instance().user_brightness();

    // Apply to hardware - this ensures display is visible
    if (BacklightBackend* backlight = m_host.backlight.get()) {
        backlight->set_brightness(brightness);
    }
    report_screen_use();
    spdlog::debug("[DisplaySleep] Startup: forcing display ON at {}% brightness", brightness);
}

void DisplaySleepController::set_dim_timeout(int seconds) {
    m_dim_timeout_sec = seconds;
    spdlog::debug("[DisplaySleep] Dim timeout set to {}s", seconds);
}

void DisplaySleepController::restore_on_shutdown() {
    DisplayBackend* backend = m_host.backend.get();

    stop_fade_timer();
    m_fade_phase = FadePhase::Idle;
    destroy_sleep_overlay();
    show_screen_after_dark_panel();
    set_window_dim(false);

    // Re-enable rendering before the framebuffer clear / final brightness below,
    // otherwise the clear is committed through the no-op flush and never reaches
    // the panel (#1049). No-op if flush was never suppressed.
    restore_flush_after_sleep();

    // If we powered the panel down (#1049), bring it back on so the next app
    // doesn't inherit a powered-off panel.
    if (m_use_power_off && backend) {
        backend->power_on();
    }

    // Clear framebuffer to black so the last rendered frame doesn't persist
    // after the process exits (SIGTERM/SIGINT graceful shutdown). A power-off
    // hold has already painted opaque black, which this transparent clear
    // would undo on panels that read the X byte as alpha.
    if (backend && !m_flush_held_for_power_off) {
        backend->clear_framebuffer(0x00000000);
    }

    // Ensure display is awake before exiting so next app doesn't start with black screen
    const int brightness = DisplaySettingsManager::instance().user_brightness();

    if (BacklightBackend* backlight = m_host.backlight.get()) {
        backlight->set_brightness(brightness);
    }
    m_display_sleeping = false;
    m_wake_frame_owed = false;
    spdlog::debug("[DisplaySleep] Shutdown: restoring display to {}% brightness", brightness);
}

void DisplaySleepController::abandon_lvgl_state() {
    // The sleep overlay is an LVGL object freed by lv_deinit(), so only the pointer is
    // cleared: lv_obj_delete() ordering relative to the rest of LVGL teardown is fragile.
    // The screen holds the overlay and the power-off flush suppression took are released
    // here; a hold a running screensaver has taken is not.
    if (m_overlay_holds_screen) {
        helix::active_screen_hide_hold().release();
        m_overlay_holds_screen = false;
    }
    m_fade_timer = nullptr; // freed with the rest of LVGL's timers
    m_fade_phase = FadePhase::Idle;
    if (m_screen_hidden_for_dark_panel) {
        helix::active_screen_hide_hold().release();
        m_screen_hidden_for_dark_panel = false;
    }
    if (m_flush_suppressed_for_sleep) {
        helix::active_screen_hide_hold().release();
        m_flush_suppressed_for_sleep = false;
        m_saved_flush_cb_for_sleep = nullptr;
    }
    m_sleep_overlay = nullptr;
    m_wake_frame_owed = false;
    m_use_hardware_blank = false;
    m_use_power_off = false;
    // Back to the startup truth: SDL re-asserts FLAG_KEEP_SCREEN_ON the next time it
    // initializes video, so a re-init must not think we still owe Android a release.
    m_last_sleep_mechanism = SleepMechanism::SoftwareOverlay;
    m_keep_screen_on = true;
    m_wake_seq_at_sleep = 0;
}

} // namespace helix
