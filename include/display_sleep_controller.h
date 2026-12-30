// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "backlight_backend.h"
#include "display_backend.h"
#include "display_fade.h"
#include "display_idle_decision.h"
#include "print_lifecycle_state.h"

#include <functional>
#include <lvgl.h>
#include <memory>
#include <vector>

class DisplayManagerTestAccess; // NAMESPACE_OK: the test seam is a global class

namespace helix {

/// What the controller reaches on its owner. The references bind to the owner's members,
/// so a backend, backlight or display the owner replaces is the one the controller sees
/// on its next call; there is no copy to go stale.
struct DisplaySleepHost {
    const std::unique_ptr<DisplayBackend>& backend;
    const std::unique_ptr<BacklightBackend>& backlight;
    lv_display_t* const& display;
    const bool& shutting_down;
    /// Ends the press LVGL is tracking on every pointer and makes each wait for its release.
    std::function<void()> cancel_pointer_presses;
    /// Re-installs a flush callback on the display and forces a full upload.
    std::function<void(lv_display_flush_cb_t)> restore_flush_cb;
    /// Someone is watching through the remote screen server; empty means nobody can.
    std::function<bool()> remote_viewer_active;
    /// Brings every subject and queued observer up to date before the first frame after a
    /// sleep: applies held status, ends the hold, drains the UpdateQueue. Empty: nothing to do.
    const std::function<void()>& settle_for_wake_frame;
};

/// How the panel is darkened and dimmed, resolved by the owner at init.
struct DisplaySleepConfig {
    bool use_hardware_blank = false;
    /// Real panel power-off (fbdev FB_BLANK_POWERDOWN / DRM DPMS) for devices with no
    /// hardware blank and no usable backlight. Falls back to the overlay when the backend
    /// cannot power off.
    bool use_power_off = false;
    /// False on platforms where powering the backlight off prevents wake-on-touch.
    bool sleep_backlight_off = true;
    int dim_timeout_sec = 600;
    int dim_brightness_percent = 30;
    /// The owner runs the idle tick on a live LVGL loop, so sleep and wake may fade
    /// (helix::select_sleep_fade decides how, and whether the animation setting allows it).
    bool fade_enabled = false;
};

/**
 * @brief Dim, screensaver, sleep and wake: the idle half of the display.
 *
 * Main thread only. Owns the idle state, the software sleep overlay, the power-off flush
 * suppression and the sleep callbacks, and is the only code that blanks, powers or dims the
 * panel for idleness. The owner keeps the backend, the backlight and the input devices.
 */
class DisplaySleepController {
  public:
    explicit DisplaySleepController(DisplaySleepHost host);
    ~DisplaySleepController();

    DisplaySleepController(const DisplaySleepController&) = delete;
    DisplaySleepController& operator=(const DisplaySleepController&) = delete;

    void configure(const DisplaySleepConfig& config);

    /// One idle-check tick: reads the idle clock and applies helix::decide_idle().
    void tick();

    /// Wakes from sleep, dim or a screensaver. A no-op when already awake. Inside an
    /// UpdateQueue batch or a subject notification the first frame after a sleep is owed to
    /// finish_owed_wake_frame().
    void wake();

    /// Settles, restores the panel and renders the first frame a wake inside a batch owed,
    /// then restores the brightness. Main loop, outside any batch; a no-op when none is owed.
    void finish_owed_wake_frame();

    /// Forces the display awake at startup whatever the previous run left behind.
    void ensure_on();

    /// Leaves the panel usable for the next process.
    void restore_on_shutdown();

    /// Stops LVGL from drawing for the rest of this process: no wake, touch or
    /// shutdown path turns the flush back on. For a host power-off already under
    /// way, so the black frame written after it holds until init stops us.
    void hold_flush_for_power_off();

    /// Drops state that points into LVGL objects lv_deinit() is about to free.
    void abandon_lvgl_state();

    void set_dim_timeout(int seconds);

    void register_callback(std::function<void(bool sleeping)> cb) {
        m_callbacks.push_back(std::move(cb));
    }

    /// Told when the screen leaves use (dimmed, screensaver or sleep) and when it returns,
    /// once per change. A settings preview of a screensaver is use.
    void register_in_use_callback(std::function<void(bool in_use)> cb) {
        m_in_use_callbacks.push_back(std::move(cb));
    }

    bool is_sleeping() const {
        return m_display_sleeping;
    }
    bool is_dimmed() const {
        return m_display_dimmed;
    }
    bool uses_hardware_blank() const {
        return m_use_hardware_blank;
    }

    /// A press arrived. While asleep, dimmed or showing a screensaver it requests a wake and
    /// returns true: the press is the wake touch, which the caller hides from LVGL until it
    /// lifts (helix::WakeTouchLatch).
    bool note_press(int x, int y);

    /// A hardware key outside LVGL's input (a volume key) was pressed: the key
    /// counterpart of note_press(), which @p key names in the log.
    bool note_key_press(const char* key);

    /// LVGL deleted the touch pointer. Under panel power-off that asks for a wake, so the
    /// panel powers on and a touch controller it powers can return, and the wake ends
    /// power-off for the session (helix::pointer_loss_ends_power_off).
    /// @p power_off_explicit only words the warning.
    void note_pointer_lost(bool power_off_explicit);

#if HELIX_ENABLE_SCREENSAVER
    /// Starts @p type as a settings preview; the next touch dismisses it without auto-lock.
    void preview_screensaver(int type);
#endif

    /// True while a fade into sleep or out of it is running.
    bool is_fading() const {
        return m_fade_phase != FadePhase::Idle;
    }

  private:
    friend class ::DisplayManagerTestAccess;

    enum class FadePhase { Idle, Out, In };

    /// The level a fade in aims at: the user's brightness, held to what the backlight can show,
    /// so a capped backlight's fade rises over its whole duration instead of clamping early.
    int backlight_fade_target(int user_percent) const;

    void enter_sleep(int timeout_sec);

    /// The panel output of a sleep (blank / power off / overlay / host sleep), the backlight
    /// off, and the sleep callbacks: the whole of an instant sleep, and the end of a fade out.
    void finish_sleep_entry(SleepMechanism mechanism, int timeout_sec);

    /// Moves an Android sleep under way between the overlay and host sleep when Android
    /// starts or stops keeping the panel awake (an unplug under "Stay awake").
    void follow_host_never_sleeps(bool host_never_sleeps);

    /// The fade style for a sleep taking @p mechanism, resolved from the backlight, the
    /// backend and the animation setting each time.
    SleepFadeMode fade_mode_for(SleepMechanism mechanism) const;

    /// Fades into sleep from the level the panel shows now; finish_sleep_entry() runs at the end.
    void begin_fade_out(SleepFadeMode mode, SleepMechanism mechanism, int timeout_sec);

    /// A wake that finds the fade out still running: turns it around from its current level.
    void reverse_fade_out();

    /// Fades the lit panel back up after a wake's first frame.
    void begin_fade_in(SleepFadeMode mode, int user_percent);

    /// One timer tick of a running fade.
    void fade_step();
    void apply_fade_level(double level);
    void finish_fade();
    void start_fade_timer();
    void stop_fade_timer();
    uint32_t fade_now() const;
    int current_brightness_percent() const;

    /// While asleep or dimmed: asks the next tick to wake and returns true.
    bool request_wake_for_press();

    /// Undoes enter_sleep()'s panel output (unblank / power on / overlay removal), before
    /// the post-wake repaint so the framebuffer is ready when LVGL paints.
    void restore_display_output(bool keep_overlay = false);

    /// Settles state, restores the panel output and renders synchronously, then lights it.
    void render_first_wake_frame();
    int restore_user_brightness(bool fade);

    /// Disables invalidation and swaps the flush callback for a no-op while the panel is
    /// powered off, so no page-flip re-asserts DPMS-on. Idempotent.
    void suppress_flush_for_sleep();

    /// Undoes suppress_flush_for_sleep(). Safe to call when nothing was suppressed.
    void restore_flush_after_sleep();

    /// Creates the black overlay if missing, covering at @p opa; @p hold_screen also hides
    /// the active screen under it, which a fade leaves visible until it ends.
    void create_sleep_overlay(bool hold_screen = true, lv_opa_t opa = LV_OPA_COVER);
    void release_overlay_hold();
    void destroy_sleep_overlay();

    /// Hides the active screen while the hardware blank or the host has the panel dark,
    /// and shows it again. Each is idempotent.
    void hide_screen_for_dark_panel();
    void show_screen_after_dark_panel();

    /// Asserts or releases the host window's keep-screen-on request. Android only, and
    /// transition-guarded so JNI is crossed only on a real change.
    void set_keep_screen_on(bool keep_on);

    /// Android: drop the window brightness override to its minimum (true) or back to
    /// the system value (false). Transition-guarded; a no-op elsewhere.
    void set_window_dim(bool dim);

    DisplaySleepHost m_host;

    /// Tells the in-use callbacks if the idle state has crossed that line since last told.
    void report_screen_use();

    /// tick() is this plus the telemetry publish, which every return path owes.
    void tick_decide_and_act();

    bool m_display_sleeping = false;
    bool m_display_dimmed = false;
    bool m_wake_requested = false;     // set by note_press() while asleep or dimmed
    bool m_remote_sleep_held = false;  // a remote viewer is keeping an overdue sleep at dim
    bool m_remote_viewer_seen = false; // the previous tick saw a remote viewer
    bool m_wake_from_input = false;    // wake() is running for the user's touch or activity
    bool m_wake_frame_owed = false; // a wake inside a batch or notification owes the loop a frame
    /// The print lifecycle the previous tick read. Idle at construction, before any
    /// connection, so a job the screen first hears of mid-print counts as a start.
    PrintState m_last_print_lifecycle = PrintState::Idle;
    /// Lapses the awake holds after a long Moonraker or Klipper outage; see
    /// helix::DisconnectedHoldLapse.
    DisconnectedHoldLapse m_disconnected_hold_lapse;
    bool m_holds_applied = true; // the previous tick's verdict, for the transition log
    // The next wake ends panel power-off for this session: touch was lost under it.
    bool m_stop_power_off_on_wake = false;
    int m_dim_timeout_sec = 600;
    int m_dim_brightness_percent = 30;

    bool m_use_hardware_blank = false;
    bool m_use_power_off = false;
    bool m_sleep_backlight_off = true;
    lv_obj_t* m_sleep_overlay = nullptr;
    bool m_overlay_holds_screen = false;

    bool m_fade_enabled = false;
    FadePhase m_fade_phase = FadePhase::Idle;
    SleepFadeMode m_fade_mode = SleepFadeMode::Instant;
    LevelFade m_fade;
    lv_timer_t* m_fade_timer = nullptr;
    int m_fade_last_percent = -1;
    lv_opa_t m_fade_last_opa = LV_OPA_TRANSP;
    SleepMechanism m_fade_pending_mechanism = SleepMechanism::SoftwareOverlay;
    int m_fade_pending_timeout_sec = 0;
    int m_fade_target_percent = 100;
    /// What the next wake's first frame fades with, resolved when the wake starts.
    SleepFadeMode m_wake_fade_mode = SleepFadeMode::Instant;
    /// The clock the fade reads; a test replaces it. Empty reads lv_tick_get().
    std::function<uint32_t()> m_fade_clock;
    bool m_screen_hidden_for_dark_panel = false;

    /// The branch the most recent enter_sleep() actually took, which can differ from the
    /// selector's answer: power_off() may refuse at runtime and degrade to the overlay.
    SleepMechanism m_last_sleep_mechanism = SleepMechanism::SoftwareOverlay;

    /// Mirror of the Android window's FLAG_KEEP_SCREEN_ON. SDL asserts it at video init, so
    /// true is the startup truth. Always true off Android.
    bool m_keep_screen_on = true;
    /// Android window brightness override is at its minimum (kiosk overlay sleep).
    bool m_window_dimmed = false;

    /// When an Android sleep last asked whether Android keeps the panel awake.
    uint32_t m_never_sleeps_checked_ms = 0;

    /// The OS's count of returns to the app, captured at sleep entry (app builds).
    int m_wake_seq_at_sleep = 0;

    lv_display_flush_cb_t m_saved_flush_cb_for_sleep = nullptr;
    bool m_flush_suppressed_for_sleep = false;
    bool m_flush_held_for_power_off = false;

#if HELIX_ENABLE_SCREENSAVER
    bool m_screensaver_active = false;
    bool m_screensaver_is_preview = false;
    /// The ScreensaverType HELIX_SCREENSAVER_NOW asked for, as an int, until it starts; 0
    /// (OFF) when none is owed.
    int m_forced_saver_type = 0;
    /// Tick the preview started at, so the click that launched it cannot dismiss it.
    uint32_t m_preview_start_tick_ms = 0;
    /// True while a lifecycle suspend this controller requested is outstanding.
    /// NavigationManager's suspend latch has a second owner, Application's
    /// background/foreground pair, so a wake resumes only a suspend taken here.
    bool m_lifecycle_suspended = false;
#endif

    std::vector<std::function<void(bool sleeping)>> m_callbacks;
    std::vector<std::function<void(bool in_use)>> m_in_use_callbacks;
    bool m_in_use = true; ///< what m_in_use_callbacks were last told
};

} // namespace helix
