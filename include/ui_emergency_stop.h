// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "core/observer_guard.h"
#include "core/subject.h"
#include "display_awake_hold.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "subject_managed_panel.h"

#include <atomic>
#include <chrono>
#include <string>

namespace helix {
class PrinterState;
} // namespace helix

/**
 * @brief Reason the recovery dialog is being shown
 *
 * Tracks which error condition(s) triggered the dialog so the message
 * and available actions can adapt. Multiple reasons can be active
 * simultaneously (e.g., SHUTDOWN then DISCONNECTED in sequence).
 */
enum class RecoveryReason {
    NONE,         ///< No active recovery
    SHUTDOWN,     ///< Klipper entered SHUTDOWN state (e-stop, thermal runaway, config error)
    ERROR,        ///< Klipper entered ERROR state (MCU connection failure, config error)
    DISCONNECTED, ///< Klipper firmware disconnected from Moonraker
};

/// Recovery dialog suppression durations (milliseconds)
namespace helix::recovery_suppression {
static constexpr uint32_t SHORT = 5000;   ///< Brief operations (settings switch)
static constexpr uint32_t NORMAL = 10000; ///< Standard restarts (firmware restart, power toggle)
/// Extended operations (calibration, service install).
///
/// Sized to cover one ordinary config-write restart and no more. A K2 Plus
/// takes ~17s from SAVE_CONFIG to klippy READY, which is the longest such
/// restart measured on the fleet; below that the user gets a "Printer Shutdown"
/// dialog in the middle of a Save that succeeded.
///
/// It deliberately does NOT cover a printer that chains a second config write
/// (Creality K2 + CFS writes the CFS Tn_data via CXSAVE_CONFIG tens of seconds
/// after SAVE_CONFIG), and must not be widened until it does: every second here
/// is a second a genuine unrecoverable shutdown sits unreported, and one has
/// been seen landing 57s after SAVE_CONFIG. Prefer a spurious dialog over a
/// hidden one.
///
/// That preference is enforced now, not merely aimed at by keeping the window
/// short: a suppressed reason is latched and re-checked when the window expires
/// (EmergencyStopOverlay::arm_recovery_recheck), so a shutdown covered by any of
/// these durations is delayed by at most the window rather than dropped. It had
/// to be, because both producers of the dialog fire once on an edge - the
/// klippy_state observer on a transition, MoonrakerEventRoute::RecoveryShutdown
/// on an event - and a host that goes down and stays down produces exactly one
/// of each. Widening a duration is no longer a way to lose a real shutdown, but
/// it is still a way to make the user wait for one, so the reasoning above
/// stands.
static constexpr uint32_t LONG = 20000;
static constexpr uint32_t EXTRA = 30000; ///< Multi-step operations (PID→MPC migration)

/// Backstop on a user-initiated restart being treated as still in flight.
///
/// EXTRA rather than a number of its own: it is the longest klippy outage this
/// file already accepts as expected, so nothing here widens what the project
/// calls a normal restart. A platform recovery sequence is not instant (the K2
/// bounces its klipper_mcu daemon before klippy reconnects), and 30s clears that
/// comfortably.
///
/// Erring short is cheap and erring long is not, which is why this is not
/// widened "to be safe": expiring early costs a recovery dialog during a slow
/// restart, and the klippy-READY handler dismisses that one itself with a
/// "Printer ready" toast. Expiring late - or never, which is what a bare flag
/// did - hides every subsequent shutdown for the life of the process. Same
/// preference as the LONG comment above: a spurious dialog over a silently-eaten
/// shutdown.
static constexpr uint32_t kRestartFlagTimeout = EXTRA;
} // namespace helix::recovery_suppression

/**
 * @brief Emergency stop visibility coordinator
 *
 * Manages the estop_visible subject that drives the E-Stop button on the
 * navbar, plus the ones on screens that cover the navbar (lock screen,
 * fullscreen camera). Buttons are shown while a job holds the machine, via
 * XML subject binding. The button triggers an M112 emergency stop
 * command via Moonraker.
 *
 * Features:
 * - Single-tap activation (default) or confirmation dialog (optional setting)
 * - Automatic visibility based on print state (via estop_visible subject)
 * - Klipper recovery dialog auto-popup on SHUTDOWN state
 * - Visual feedback via toast notifications
 *
 * Usage:
 *   // In main.cpp after LVGL and subjects initialized:
 *   EmergencyStopOverlay::instance().init(printer_state, api);
 *   EmergencyStopOverlay::instance().create();
 *
 * @see klipper_recovery_dialog.xml for post-shutdown recovery flow
 */
class EmergencyStopOverlay {
  public:
    /// How long the lock screen's E-Stop must be held before it fires. A locked
    /// screen guards against stray touches, and a confirmation dialog would open
    /// behind the lock layer, so the hold is the confirmation.
    static constexpr uint32_t kLockEstopHoldMs = 2000;

    /**
     * @brief Get singleton instance
     * @return Reference to the global EmergencyStopOverlay instance
     */
    static EmergencyStopOverlay& instance();

    /**
     * @brief Initialize with dependencies
     *
     * Must be called before create(). Sets up references to printer state
     * and API for operation.
     *
     * @param printer_state Reference to helix::PrinterState for print job state
     * @param api Pointer to IMoonrakerAPI for emergency_stop() calls
     */
    void init(helix::PrinterState& printer_state, helix::IMoonrakerAPI* api);

    /**
     * @brief Initialize subjects for XML binding
     *
     * Registers the estop_visible subject used by XML binding.
     * Must be called during subject initialization phase (before XML creation).
     */
    void init_subjects();

    /**
     * @brief Deinitialize subjects for clean shutdown
     *
     * Must be called before lv_deinit() to prevent observer corruption.
     */
    void deinit_subjects();

    /// The estop_visible subject: 1 while the E-Stop buttons show.
    lv_subject_t* get_visible_subject() {
        return &estop_visible_;
    }
    /// Death signal for every subject above, for observers outside the overlay.
    [[nodiscard]] SubjectLifetime get_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

    /**
     * @brief Initialize visibility coordination
     *
     * Sets up observers to update the estop_visible subject based on print
     * state. The navbar's E-Stop and the ones on navbar-covering screens bind to
     * this subject for reactive visibility.
     *
     * Must be called after:
     * - init() with valid dependencies
     * - init_subjects() for XML binding
     */
    void create();

    /**
     * @brief Act on a press of an emergency stop control
     *
     * Stops at once, or opens the confirmation dialog when the setting requires
     * it; a press while that dialog is up confirms. Never refuses for an idle
     * printer. Main thread only.
     */
    void handle_click();

    /**
     * @brief Force visibility update
     *
     * Recalculates and applies estop_visible subject based on current
     * print state. Called automatically by state observers, but can be
     * called manually if needed.
     */
    void update_visibility();

    /**
     * @brief Hold the E-Stop visible while the app moves or heats the machine
     *        itself, with no print job to say so
     *
     * A console script (a tuner's PRINT_START, a homing-and-heating macro run
     * before any job exists) holds the machine while print_stats reads standby.
     * Reference-counted; release without a matching acquire does nothing. Take
     * it through helix::MachineBusyToken rather than by hand. Main thread only.
     */
    void acquire_machine_busy();
    /// Whether one of the app's own operations holds it.
    [[nodiscard]] bool machine_busy() const {
        return machine_busy_count_ > 0;
    }
    void release_machine_busy();

    /// A full-screen view that hides the navbar is up, so an idle E-Stop stays away.
    /// One a job needs shows regardless.
    void set_navbar_covered(bool covered);

    /**
     * @brief Set whether confirmation dialog is required
     *
     * When enabled, clicking E-Stop shows a confirmation dialog before
     * executing. When disabled (default), E-Stop executes immediately.
     *
     * @param require true to require confirmation, false for immediate action
     */
    void set_require_confirmation(bool require);

    /**
     * @brief Show recovery dialog for a specific reason
     *
     * Called for both SHUTDOWN state and KLIPPY_DISCONNECTED events.
     * If the dialog is already showing, updates the content to reflect
     * the combined error state (e.g., SHUTDOWN + DISCONNECTED).
     *
     * Safe to call from any thread — callers include MoonrakerClient's event
     * handler on the libhv event-loop thread and AbortManager. Only the atomic
     * suppression check runs on the caller's thread; the rest is marshalled.
     *
     * @param reason Why the recovery dialog is being shown
     */
    void show_recovery_for(RecoveryReason reason);

    /**
     * @brief Suppress recovery dialog for a duration
     *
     * Unified suppression for both SHUTDOWN and DISCONNECTED modals.
     * Used before expected restarts (SAVE_CONFIG, PID calibration).
     *
     * @param duration_ms How long to suppress (default LONG)
     */
    void suppress_recovery_dialog(uint32_t duration_ms = helix::recovery_suppression::LONG);

    /**
     * @brief Suppress the recovery dialog for at least @p duration_ms from now
     *
     * Like suppress_recovery_dialog(), but never shortens a longer window that
     * is already pending, so a generic restart announcement made inside a flow's
     * own longer window (PID migration's EXTRA) leaves that window intact.
     * Safe from any thread.
     */
    void extend_recovery_suppression(uint32_t duration_ms);

    /**
     * @brief Check if recovery dialog suppression is active
     * @return true if suppression window is still active
     */
    bool is_recovery_suppressed() const;

    /**
     * @brief Whether Klipper is expected to bounce through a transient SHUTDOWN.
     *
     * True while a SAVE_CONFIG-style suppression window is active
     * (is_recovery_suppressed()) or a user-initiated restart is in flight
     * (restart_in_progress()). UI consumers of klippy_state use this to treat
     * the transient SHUTDOWN as a restart rather than an error — no red status
     * icon, no navigate-to-home, no firmware_restart widget injection.
     *
     * Both halves are deadline-backed, so this goes false on its own if the
     * restart never reports READY.
     *
     * @return true if a SHUTDOWN right now should be read as an expected restart
     */
    bool is_expected_restart() const;

  private:
    EmergencyStopOverlay() = default;

    // Not `= default`, and defined out of line in ui_emergency_stop.cpp: an armed
    // re-check timer must not outlive this object, because
    // StaticPanelRegistry::destroy_all() runs before lv_deinit() and a timer left
    // armed here fires on freed memory (CLAUDE.md § Threading rule 5). Out of
    // line so the cancel is visible in the same TU as the lv_timer_create() that
    // pairs with it - check_timer_destructor_cancel.py reads the TU, and an
    // inline body here looks to it exactly like no destructor at all.
    ~EmergencyStopOverlay();

    // Non-copyable
    EmergencyStopOverlay(const EmergencyStopOverlay&) = delete;
    EmergencyStopOverlay& operator=(const EmergencyStopOverlay&) = delete;

    // Dependencies (set via init())
    helix::PrinterState* printer_state_ = nullptr;
    helix::IMoonrakerAPI* api_ = nullptr;

    // Confirmation requirement (set via set_require_confirmation())
    bool require_confirmation_ = false;

    // Dialog widget references (created on-demand)
    helix::ui::WidgetRef confirmation_dialog_;
    helix::ui::WidgetRef recovery_dialog_;

    // Restart operation tracking - prevents recovery dialog during expected
    // SHUTDOWN. Deadline (lv_tick_get() ms) past which the restart stops
    // counting as in flight, 0 when none is.
    //
    // A deadline rather than a bool because the only thing that ever cleared the
    // bool was the klippy-READY handler: a printer whose MCU comes back up in a
    // hard shutdown never delivers a READY - a Klipper RESTART cannot clear an
    // MCU shutdown - so the flag stayed true for the life of the process and
    // every later shutdown was dropped at the guard in show_recovery_for_main().
    // Expiry is enforced on the READ side (restart_in_progress()) rather than by
    // a timer that clears it: a timer is one more thing a teardown path can
    // skip, and a read cannot be skipped.
    //
    // Atomic for the same reason as suppress_recovery_until_: armed from the
    // restart paths, cleared by the klippy_state observer (which may run on the
    // WebSocket thread), read on the LVGL main thread.
    std::atomic<uint32_t> restart_expires_at_{0};

    // Klippy reported STARTUP since the restart window opened, so a SHUTDOWN or
    // ERROR now is where the restart landed, not the stop on its way down.
    std::atomic<bool> restart_saw_startup_{false};

    // Recovery dialog state
    RecoveryReason recovery_reason_ = RecoveryReason::NONE;

    // Time-based suppression for expected restarts (SAVE_CONFIG, PID calibration).
    // Atomic: suppress_recovery_dialog() is called from Moonraker gcode callbacks
    // that run on the WebSocket background thread (e.g. z_offset_utils.cpp), while
    // is_recovery_suppressed() / is_expected_restart() read it from the LVGL main
    // thread. Plain uint32_t here was a data race.
    std::atomic<uint32_t> suppress_recovery_until_{0};

    // The recovery reason held back by an expected-restart window (suppression
    // or a user-initiated restart), so the window can hand it back when it ends
    // instead of dropping it. A klippy READY empties it.
    //
    // Both producers of the dialog are edge- or event-driven: the klippy_state
    // observer fires on a transition and MoonrakerEventRoute::RecoveryShutdown
    // on an event. A host that goes down and STAYS down produces exactly one of
    // each, so a suppression window covering them did not delay the dialog, it
    // removed it - which is the "silently-eaten shutdown" recovery_suppression's
    // own comment says to prefer a spurious dialog over. Atomic for the same
    // reason as suppress_recovery_until_: latched from whichever thread called
    // show_recovery_for(), read on the main thread.
    std::atomic<int> pending_recovery_reason_{static_cast<int>(RecoveryReason::NONE)};

    // One-shot timer that re-checks the latch when the window expires. Raw
    // pointer rather than a guard because it is armed from a queued callback and
    // cancelled from both cleanup and the destructor; see
    // cancel_recovery_recheck_timer().
    lv_timer_t* recovery_recheck_timer_ = nullptr;

    // One-shot hold on an ERROR that has no reason yet. Cancelled from
    // deinit_subjects() and the destructor.
    lv_timer_t* klippy_reason_wait_timer_ = nullptr;

    // An ERROR with no reason has not had its dialog: it is being held, or a
    // powered-off device dropped it. The reason arriving asks again. Main thread.
    bool klippy_reason_owed_ = false;

    // Consecutive re-checks show_recovery_for_main() declined for the currently
    // latched reason. Bounds the retry loop that follows a decline: the setup
    // wizard can hold its guard true for as long as the user takes over it, and
    // a timer cycling for the rest of the process is not a useful way to say so.
    // Plain int, not atomic: only arm_recovery_recheck(), recovery_recheck_cb()
    // and deinit_subjects() touch it, all on the main thread.
    int recovery_recheck_retries_ = 0;

    // Visibility subject (1=visible, 0=hidden) - drives XML bindings
    helix::Subject estop_visible_{};
    // 1 while a job or an app script holds the machine, whether or not the
    // button also shows when idle.
    helix::Subject machine_held_{};

    // Recovery dialog subjects (drive XML bindings in klipper_recovery_dialog.xml)
    helix::Subject recovery_title_subject_{};
    char recovery_title_buf_[128]{};
    helix::Subject recovery_message_subject_{};
    char recovery_message_buf_[1024]{};
    // Klipper error code split out of a JSON state_message (e.g. "key1"). Rendered
    // dim in the dialog header; recovery_has_code_ drives its visibility, since
    // bind_flag_if_eq compares ints and cannot test a string for emptiness.
    helix::Subject recovery_code_subject_{};
    char recovery_code_buf_[64]{};
    helix::Subject recovery_has_code_{}; // 1=code present, 0=none (hides the label)

    // Lock screen E-Stop hold: 0-100 percent of kLockEstopHoldMs, 0 when not held.
    helix::Subject lock_estop_hold_progress_{};
    // Main thread only, touched by the lock screen E-Stop's press events.
    bool lock_hold_armed_ = false;
    uint32_t lock_hold_start_tick_ = 0;

    bool subjects_initialized_ = false;

    // Holds taken through acquire_machine_busy(). Main thread only.
    int machine_busy_count_ = 0;
    bool navbar_covered_ = false; ///< set_navbar_covered()

    // RAII subject manager for automatic cleanup
    SubjectManager subjects_;

    // State observers
    ObserverGuard print_state_observer_;
    ObserverGuard klippy_state_observer_;
    ObserverGuard klippy_message_observer_;
    ObserverGuard wizard_observer_;
    ObserverGuard always_visible_observer_;

    // Event handlers
    void execute_emergency_stop();
    void begin_lock_hold();
    /// Advances the hold's fill; true when it completed and fired the stop.
    bool advance_lock_hold();
    void reset_lock_hold();
    void show_confirmation_dialog();
    void dismiss_confirmation_dialog();
    /// Dismiss the confirmation dialog, then execute the stop. Shared by the
    /// dialog's confirm button and a second press of the E-Stop button.
    void confirm_emergency_stop();
    friend class EmergencyStopOverlayTestAccess;

    void show_recovery_dialog();

    /// Start treating klippy's next SHUTDOWN as a user-initiated restart, for
    /// recovery_suppression::kRestartFlagTimeout or until klippy reports READY,
    /// whichever comes first. Safe from any thread - one atomic store.
    void begin_restart_window();

    /// Whether a user-initiated restart is still in flight. Deadline-backed, so
    /// a restart that never reports READY stops counting on its own rather than
    /// suppressing every recovery dialog for the rest of the process.
    bool restart_in_progress() const;

    /// Stop treating a restart as in flight. Safe from any thread.
    void end_restart_window();

    /// Arm the one-shot re-check for when the expected-restart windows close, and reset
    /// the decline budget. Main thread only - it calls lv_timer_create().
    void arm_recovery_recheck();

    /// Milliseconds until both expected-restart windows (the suppression window
    /// and the user-initiated restart) have closed; 0 when neither is open.
    uint32_t expected_restart_remaining_ms() const;

    /// The reason a held SHUTDOWN or ERROR should show as, given Klippy's state
    /// now: NONE when Klippy is READY, the state's own reason when it is SHUTDOWN
    /// or ERROR, @p latched otherwise (a disconnect, STARTUP, or no report yet).
    RecoveryReason reason_for_current_state(RecoveryReason latched) const;

    /// Arm the one-shot re-check a fixed delay from now, leaving the decline
    /// budget alone. The retry half of arm_recovery_recheck(), which cannot use
    /// the deadline arithmetic: after a decline the window has already expired,
    /// so that would compute a 1ms period and spin. Main thread only.
    void arm_recovery_recheck_in(uint32_t delay_ms);

    /// Cancel the re-check timer via lv_timer_cancel_safe(), which self-guards
    /// on lv_is_initialized() and neuters rather than unlinking, so this is safe
    /// from the destructor and from inside lv_timer_handler.
    void cancel_recovery_recheck_timer();

    static void recovery_recheck_cb(lv_timer_t* timer);

    /// How long an ERROR with no reason waits for one before the dialog opens
    /// with generic text. printer.info normally answers well inside this.
    static constexpr uint32_t kKlippyReasonWaitMs = 2000;

    /// Stop waiting: a dialog is being built, or the session is torn down.
    void cancel_klippy_reason_wait();
    static void klippy_reason_wait_cb(lv_timer_t* timer);
    /// Main-thread half of show_recovery_for(). Reads and writes
    /// recovery_dialog_/recovery_reason_ and queries ModalStack, none of which
    /// may be touched from the libhv thread.
    ///
    /// @return false when a guard declined - setup wizard, restart in flight, or
    ///         AbortManager handling the shutdown. All three are states the user
    ///         is expected to leave, so a caller that took the reason out of
    ///         pending_recovery_reason_ to get here must put it back rather than
    ///         treat the decline as delivery. true when the dialog was shown,
    ///         queued, or is already up.
    bool show_recovery_for_main(RecoveryReason reason, bool may_wait_for_reason = true);
    void dismiss_recovery_dialog();
    void update_recovery_dialog_content();

    /// Show the recovery dialog for a SHUTDOWN or ERROR Klippy has already
    /// reported. For the moments a fault went unshown with no edge left to
    /// carry it, such as the setup wizard closing over a faulted printer.
    void surface_reported_klippy_fault();
    /// While a restart is in flight, toast that one is and return true, so the
    /// caller sends nothing. Main thread only.
    bool refuse_restart_in_flight();
    /// True, after toasting why, when a Moonraker restart cannot be sent now:
    /// no connection to carry it, a job holding the machine, or a Klipper
    /// restart still in flight. Main thread only.
    bool refuse_moonraker_restart();
    void restart_moonraker();

    enum class RestartKind { Klipper, Firmware };
    /// A restart button's tap. Sends at once when Klipper is already halted
    /// (SHUTDOWN or ERROR), else asks first, saying so when a job would be lost.
    /// Main thread only.
    void request_restart(RestartKind kind);

  public:
    /// Restart Klipper (printer.restart): the host reloads its config and the MCUs
    /// keep running. Escalates to the recovery chain when Klippy's host is not
    /// connected. Guarded against a restart already in flight; a caller offers it
    /// behind its own confirmation.
    void restart_klipper();

    /// Restart Klipper firmware: the platform-correct sequence (a plain
    /// printer.firmware_restart where that is right), guarded against a
    /// restart already in flight, with the recovery dialogs suppressed for
    /// the restart window. The restart is machine-moving, so a caller offers
    /// it behind a confirmation.
    void firmware_restart();

  private:
    // Static callbacks
    static void emergency_stop_clicked(lv_event_t* e);
    static void lock_screen_estop_pressed(lv_event_t* e);
    static void lock_screen_estop_pressing(lv_event_t* e);
    static void lock_screen_estop_released(lv_event_t* e);
    static void estop_dialog_cancel_clicked(lv_event_t* e);
    static void estop_dialog_confirm_clicked(lv_event_t* e);
    static void recovery_restart_klipper_clicked(lv_event_t* e);
    static void recovery_firmware_restart_clicked(lv_event_t* e);
    static void recovery_dismiss_clicked(lv_event_t* e);
    static void advanced_estop_clicked(lv_event_t* e);
    static void advanced_restart_klipper_clicked(lv_event_t* e);
    static void advanced_firmware_restart_clicked(lv_event_t* e);
    static void advanced_restart_moonraker_clicked(lv_event_t* e);
    static void home_firmware_restart_clicked(lv_event_t* e);
};

namespace helix {

/// At most one EmergencyStopOverlay::acquire_machine_busy(), released by reset()
/// or destruction. A flow that runs a script that moves or heats the machine
/// acquires it before the send and resets it when the script answers or the flow
/// ends. While it is held the display also stays awake (DisplayAwakeToken): an
/// operation the app runs or follows, a calibration above all, is watched the
/// way a print is, and a screen saver over it hides its progress. Main thread only.
class MachineBusyToken {
  public:
    MachineBusyToken() = default;
    ~MachineBusyToken() {
        reset();
    }
    MachineBusyToken(const MachineBusyToken&) = delete;
    MachineBusyToken& operator=(const MachineBusyToken&) = delete;

    void acquire() {
        if (!held_) {
            held_ = true;
            EmergencyStopOverlay::instance().acquire_machine_busy();
            awake_.acquire();
        }
    }
    void reset() {
        if (held_) {
            held_ = false;
            EmergencyStopOverlay::instance().release_machine_busy();
            awake_.reset();
        }
    }
    [[nodiscard]] bool held() const {
        return held_;
    }

  private:
    bool held_ = false;
    DisplayAwakeToken awake_;
};

namespace ui {

/// Disconnect-modal suppression window armed by begin_expected_klippy_restart().
/// Mirrors recovery_suppression::LONG - the reconnect blip from a klippy restart
/// resolves in roughly the same span as the recovery-dialog window. 15 s is the
/// value input-shaper armed before the helper existed; it is uniform now.
constexpr uint32_t kExpectedRestartDisconnectModalMs = 15000;

/**
 * @brief Initiate an action that will restart Klipper
 *
 * The initiation counterpart of the klippy_state READY observer's completion
 * in this file's .cpp: arms the recovery-dialog suppression window and the
 * api-level disconnect-modal window, then shows one INFO toast so the user
 * knows a restart is coming. The READY observer completes the contract -
 * dismissing the recovery dialog with a "Printer ready" success toast, or
 * firing that toast directly when the dialog was suppressed by the flow that
 * initiated the restart. Mutual coverage: if the recovery window expires
 * before klippy returns, the recovery dialog shows and the dialog path
 * completes instead.
 *
 * The toast is a direct ToastManager call (no ui_notification_* severity, so
 * no notification-history row) and hops through the update queue, which makes
 * this safe from any thread - callers include Moonraker gcode callbacks that
 * run on the WebSocket thread (z_offset_utils.cpp).
 *
 * @param message UNTRANSLATED source string; translated on the main thread
 *                when the toast is shown. Taken by value because that happens
 *                on a later tick.
 * @param api The API the restarting command goes through, so the window is
 *            armed on the connection that is about to drop. Null arms only the
 *            recovery dialog's window.
 */
void begin_expected_klippy_restart(std::string message, IMoonrakerAPI* api);

} // namespace ui
} // namespace helix
