// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_emergency_stop.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_notification.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "abort_manager.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "display_wake_request.h"
#include "error_wording.h"
#include "fault_modal_registry.h"
#include "firmware_fault_codes.h"
#include "gcode_error_router.h"
#include "helix_psram_attr.h"
#include "led/led_auto_state.h"
#include "lvgl.h"
#include "notice.h"
#include "power_device_state.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_recovery_service.h"
#include "printer_state.h"
#include "safety_settings_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>

using namespace helix;

namespace {
// Recovery dialog content per reason
struct RecoveryContent {
    const char* title;
    const char* message;
};

// Returns untranslated tag strings. update_recovery_dialog_content() owns the
// single lv_tr() pass for both fields; pre-translating here as well would send
// the already-localized text through a second lookup that only renders
// correctly by fallback.
RecoveryContent get_recovery_content(RecoveryReason reason) {
    switch (reason) {
    case RecoveryReason::SHUTDOWN:
        return {"Printer Shutdown",
                "Klipper has entered shutdown state. This may be due to an emergency stop, "
                "thermal runaway, or configuration error."};
    case RecoveryReason::ERROR:
        return {"Printer Error",
                "Klipper has entered an error state. This is typically caused by an MCU "
                "connection failure or configuration error. Try a firmware restart."};
    case RecoveryReason::DISCONNECTED:
        return {"Printer Firmware Disconnected",
                "Klipper firmware has disconnected from the host. "
                "Try restarting Klipper or performing a firmware restart."};
    default:
        return {"Printer Error", "An unexpected printer error occurred."};
    }
}
const char* recovery_reason_str(RecoveryReason reason) {
    switch (reason) {
    case RecoveryReason::SHUTDOWN:
        return "SHUTDOWN";
    case RecoveryReason::ERROR:
        return "ERROR";
    case RecoveryReason::DISCONNECTED:
        return "DISCONNECTED";
    default:
        return "NONE";
    }
}

/// Is an lv_tick deadline still ahead of now? 0 means unarmed.
///
/// One spelling for both windows this class keeps - the suppression deadline and
/// the restart deadline - because they are the same rule, and two hand-written
/// copies of it would agree by convention until one of them didn't. Single load,
/// so a concurrent store cannot change the value between the zero check and the
/// comparison. lv_tick_elaps(deadline) is (now - deadline) in unsigned
/// arithmetic, so a deadline still ahead of us reads as a huge number rather
/// than a negative one - which is what makes this wraparound-safe.
bool deadline_pending(const std::atomic<uint32_t>& deadline_ms) {
    const uint32_t deadline = deadline_ms.load(std::memory_order_relaxed);
    if (deadline == 0) {
        return false;
    }
    return lv_tick_elaps(deadline) > (UINT32_MAX / 2);
}

/// Cadence for re-checking a latched reason that show_recovery_for_main()
/// declined. Deliberately not the ~1ms an already-expired window computes in
/// arm_recovery_recheck(): the three guards it declines on (setup wizard,
/// restart in flight, AbortManager) clear on human and firmware timescales, so
/// polling faster only burns timer ticks.
constexpr uint32_t kRecoveryRecheckRetryMs = 2000;

/// How many declined re-checks before the latch stops re-arming (~30s at the
/// cadence above). One of those guards has no bound of its own - the setup
/// wizard is up for as long as the user takes over it - and a timer cycling for
/// the rest of the process is not a useful way to say so. The reason stays
/// latched past the cap, so a later suppression window still hands it back. The
/// restart guard is bounded separately by
/// recovery_suppression::kRestartFlagTimeout, which expires inside this budget.
constexpr int kRecoveryRecheckMaxRetries = 15;

/// Whether a restart that answered with @p err may still be under way. Klipper
/// going down fails every pending request with CONNECTION_LOST, the restart's
/// own reply among them, and a TIMEOUT says nothing either way; only an answer
/// that proves the command never reached Klipper ends the restart.
bool restart_may_be_running(const MoonrakerError& err) {
    return err.type == MoonrakerErrorType::CONNECTION_LOST ||
           err.type == MoonrakerErrorType::TIMEOUT;
}

} // namespace

using helix::ui::observe;

EmergencyStopOverlay& EmergencyStopOverlay::instance() {
    static HELIX_PSRAM_BSS EmergencyStopOverlay instance;
    return instance;
}

void EmergencyStopOverlay::init(PrinterState& printer_state, IMoonrakerAPI* api) {
    printer_state_ = &printer_state;
    api_ = api;
    helix::led::LedAutoState::instance().set_expected_restart_probe(
        [] { return EmergencyStopOverlay::instance().is_expected_restart(); });
    spdlog::debug("[EmergencyStop] Initialized with dependencies");
}

void EmergencyStopOverlay::set_require_confirmation(bool require) {
    require_confirmation_ = require;
    spdlog::debug("[EmergencyStop] Confirmation requirement set to: {}", require);
}

void EmergencyStopOverlay::init_subjects() {
    if (subjects_initialized_) {
        return;
    }

    // Initialize visibility subject (default hidden)
    UI_MANAGED_SUBJECT_INT(estop_visible_, 0, "estop_visible", subjects_);
    UI_MANAGED_SUBJECT_INT(machine_held_, 0, "machine_held", subjects_);

    // Recovery dialog subjects (bound in klipper_recovery_dialog.xml)
    UI_MANAGED_SUBJECT_STRING(recovery_title_subject_, recovery_title_buf_, "Printer Shutdown",
                              "recovery_title", subjects_);
    UI_MANAGED_SUBJECT_STRING(recovery_message_subject_, recovery_message_buf_, "",
                              "recovery_message", subjects_);
    UI_MANAGED_SUBJECT_STRING(recovery_code_subject_, recovery_code_buf_, "", "recovery_code",
                              subjects_);
    UI_MANAGED_SUBJECT_INT(recovery_has_code_, 0, "recovery_has_code", subjects_);

    // Fill of the lock screen E-Stop's hold ring (lock_screen.xml)
    UI_MANAGED_SUBJECT_INT(lock_estop_hold_progress_, 0, "lock_estop_hold_progress", subjects_);

    // Register click callbacks for XML event binding
    register_xml_callbacks({
        {"emergency_stop_clicked", emergency_stop_clicked},
        {"lock_screen_estop_pressed", lock_screen_estop_pressed},
        {"lock_screen_estop_pressing", lock_screen_estop_pressing},
        {"lock_screen_estop_released", lock_screen_estop_released},
        {"estop_dialog_cancel_clicked", estop_dialog_cancel_clicked},
        {"estop_dialog_confirm_clicked", estop_dialog_confirm_clicked},
        {"recovery_restart_klipper_clicked", recovery_restart_klipper_clicked},
        {"recovery_firmware_restart_clicked", recovery_firmware_restart_clicked},
        {"recovery_dismiss_clicked", recovery_dismiss_clicked},
        // Advanced panel button callbacks (reuse same logic)
        {"advanced_estop_clicked", advanced_estop_clicked},
        {"advanced_restart_klipper_clicked", advanced_restart_klipper_clicked},
        {"advanced_firmware_restart_clicked", advanced_firmware_restart_clicked},
        {"advanced_restart_moonraker_clicked", advanced_restart_moonraker_clicked},
        // Home panel firmware restart button (shown during klippy SHUTDOWN)
        {"firmware_restart_clicked", home_firmware_restart_clicked},
    });

    subjects_initialized_ = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticPanelRegistry::instance().register_destroy(
        "EmergencyStopSubjects", []() { EmergencyStopOverlay::instance().deinit_subjects(); });

    spdlog::debug("[EmergencyStop] Subjects initialized");
}

void EmergencyStopOverlay::deinit_subjects() {
    // Ahead of the subjects_initialized_ guard on purpose: the re-check timer is
    // armed from show_recovery_for(), which never consults that flag, so the
    // cancel must not sit behind it.
    //
    // This is the teardown that actually runs for this class. The destructor
    // below is a static-destruction affair — the singleton outlives lv_deinit()
    // — while StaticPanelRegistry::destroy_all() calls this one while LVGL is
    // still up (CLAUDE.md § Threading rule 5), and calls it again on every soft
    // restart (Add Printer), which does not destroy anything at all. A timer
    // left armed here therefore fires against the NEXT printer's session and
    // reaches update_recovery_dialog_content(), which writes the subjects
    // deinit_all() is about to free. Same reasoning as WiFiManager's
    // cancel_connect_timeout() and InputShaperPanel's cancel_analysis_display().
    cancel_recovery_recheck_timer();
    cancel_klippy_reason_wait();

    // The latch and its retry budget describe the session being torn down.
    // suppress_recovery_until_ deliberately survives: a host change arms the
    // window and THEN triggers the restart this runs inside of
    // (ui_change_host_overlay.cpp), so clearing it here would pop a recovery
    // dialog for the reconnect blip the caller armed it to cover.
    pending_recovery_reason_.store(static_cast<int>(RecoveryReason::NONE),
                                   std::memory_order_relaxed);
    recovery_recheck_retries_ = 0;
    lock_hold_armed_ = false;

    if (!subjects_initialized_) {
        return;
    }
    subjects_.deinit_all();
    subjects_initialized_ = false;

    // Both dialogs live on the active screen and are owned by ModalStack; neither
    // survives the display teardown this runs ahead of (shutdown, or the soft
    // restart after Add Printer). Deleting them here is not our job — the screen
    // and the stack are torn down right after — but keeping the raw pointers is a
    // dangling-reference hazard: show_recovery_for_main() and
    // show_confirmation_dialog() both branch on non-null, so a stale pointer
    // suppresses the next dialog on the rebuilt display.
    recovery_dialog_ = nullptr;
    confirmation_dialog_ = nullptr;
    recovery_reason_ = RecoveryReason::NONE;

    // create() subscribed these to PrinterState's subjects, not to subjects_, so
    // deinit_all() above does not touch them. In the app that has been harmless
    // — singleton and PrinterState both live for the process — but it leaves the
    // guards pointing at subjects they do not own, and create() is documented as
    // re-runnable (soft restart after Add Printer). Releasing here makes the
    // pair symmetric.
    print_state_observer_.reset();
    klippy_state_observer_.reset();
    klippy_message_observer_.reset();
    wizard_observer_.reset();
    always_visible_observer_.reset();

    // Same reasoning as the dialog pointers above, one level up: init() stored
    // borrowed pointers, and neither object survives what this runs ahead of.
    // Production always re-inits before the next create() (a soft restart re-runs
    // PrinterSession::init_panel_subjects()), but tests own a PrinterState per
    // fixture and never re-init, so leaving these set hands the next test a
    // singleton pointing at freed objects. Every consumer is null-guarded.
    printer_state_ = nullptr;
    api_ = nullptr;

    spdlog::debug("[EmergencyStop] Subjects deinitialized");
}

void EmergencyStopOverlay::create() {
    if (!printer_state_ || !api_) {
        spdlog::error("[EmergencyStop] Cannot create: dependencies not initialized");
        return;
    }

    if (!subjects_initialized_) {
        spdlog::error("[EmergencyStop] Cannot create: subjects not initialized");
        return;
    }

    // This singleton outlives any given PrinterState — tests own one per fixture,
    // and a soft restart (Add Printer) tears the whole tree down and rebuilds it.
    // deinit_subjects() flips this token before reset() frees the
    // observer nodes, which is the only thing that stops the guards below from
    // calling lv_observer_delete() on freed memory (THREADING.md §5).
    const SubjectLifetime ps_subjects = printer_state_->get_subjects_lifetime();

    // Subscribe to print state changes for automatic visibility updates
    // The estop_visible subject drives the navbar's E-Stop and the ones
    // on screens that cover the navbar.
    // One observer, on print_lifecycle. It already merges both axes this used to
    // watch separately: the raw job state does not move during a host-side
    // pre-start block, and print_start_phase does not move on PRINTING->PAUSED,
    // so covering the button needed two subscriptions and a hand-rolled OR.
    // derive_print_state() does that merge once, for everyone.
    print_state_observer_ = observe<int>(
        printer_state_->print_state().get_print_lifecycle_subject(), this,
        [](EmergencyStopOverlay* self, int /*lifecycle*/) { self->update_visibility(); },
        ps_subjects);

    // The shutdown reason can land after the dialog is built (the shutdown edge
    // and the webhooks frame are separate messages), so a dialog still showing
    // generic text re-reads it on every change. One already carrying a reason
    // keeps it.
    klippy_message_observer_ = observe<int>(
        printer_state_->network_state().get_klippy_state_message_seq_subject(), this,
        [](EmergencyStopOverlay* self, int /*seq*/) {
            auto& network = self->printer_state_->network_state();
            if (self->klippy_reason_owed_ && !network.get_klippy_fault_message().empty() &&
                lv_subject_get_int(network.get_klippy_state_subject()) ==
                    static_cast<int>(KlippyState::ERROR)) {
                self->show_recovery_for(RecoveryReason::ERROR);
                return;
            }
            if (self->recovery_dialog_ && !helix::ui::fault_carrier_showing() &&
                (self->recovery_reason_ == RecoveryReason::SHUTDOWN ||
                 self->recovery_reason_ == RecoveryReason::ERROR)) {
                self->update_recovery_dialog_content();
            }
        },
        ps_subjects);

    // Subscribe to klippy state changes for recovery dialog auto-popup
    klippy_state_observer_ = observe<int>(
        printer_state_->network_state().get_klippy_state_subject(), this,
        [](EmergencyStopOverlay* self, int state) {
            auto klippy_state = static_cast<KlippyState>(state);

            // Until a source reports Klippy's state the subject holds its SHUTDOWN
            // placeholder, and acting on that flashes a recovery dialog on every
            // launch. The first report notifies even when it matches the
            // placeholder, so a printer already shut down at connect still
            // arrives here.
            if (!self->printer_state_ ||
                !self->printer_state_->network_state().klippy_state_reported()) {
                spdlog::debug("[KlipperRecovery] Ignoring klippy_state {} before any report",
                              state);
                return;
            }

            if (klippy_state == KlippyState::STARTUP) {
                if (self->restart_in_progress()) {
                    self->restart_saw_startup_.store(true, std::memory_order_relaxed);
                }
            } else if (klippy_state == KlippyState::SHUTDOWN ||
                       klippy_state == KlippyState::ERROR) {
                // A restart that came back up into a fault is over: the user
                // needs the recovery dialog and the Firmware Restart it offers.
                // Klipper reports ERROR only from a failed startup (the way
                // down is SHUTDOWN or a disconnect), so an ERROR says so even
                // when the STARTUP before it was never published.
                if (klippy_state == KlippyState::ERROR ||
                    self->restart_saw_startup_.load(std::memory_order_relaxed)) {
                    self->end_restart_window();
                }
                // Unified recovery path - all suppression checks are in show_recovery_for()
                self->show_recovery_for(klippy_state == KlippyState::SHUTDOWN
                                            ? RecoveryReason::SHUTDOWN
                                            : RecoveryReason::ERROR);
            } else if (klippy_state == KlippyState::READY) {
                // Auto-dismiss recovery dialog when Klipper is back to READY
                // NOTE: Must defer to main thread - observer may fire from WebSocket thread
                helix::ui::queue_update("KlipperRecovery::klippy_ready", []() {
                    auto& inst = EmergencyStopOverlay::instance();

                    // Sampled before the flag reset below. An expected
                    // restart (recovery Restart button, a panel's
                    // SAVE_CONFIG, power/host flows) suppresses the
                    // recovery dialog by design, so the dialog-dismiss
                    // path below cannot signal completion for those flows
                    // - the restart flag and suppression window are the
                    // record that this READY ends a UI-initiated restart.
                    // Mutual coverage: if the suppression window expires
                    // before klippy returns, the recovery dialog shows and
                    // the dialog path below fires instead. The flag is
                    // atomic and klippy is READY here, so the extra tick
                    // of trueness cannot swallow a real SHUTDOWN.
                    const bool expected_restart = inst.is_expected_restart();

                    // Reset restart flag - operation complete. The deadline
                    // behind it is only a backstop for the restart that
                    // never gets here; a READY still ends the window
                    // immediately.
                    inst.end_restart_window();

                    // Klippy came back, so anything the suppression window
                    // was holding describes a state that no longer exists.
                    // Drop it before the re-check timer can surface a
                    // recovery dialog for a shutdown that already resolved.
                    inst.pending_recovery_reason_.store(static_cast<int>(RecoveryReason::NONE),
                                                        std::memory_order_relaxed);

                    // Klipper is back, so any "Printer Error" alert raised
                    // while it was down describes a condition that no longer
                    // exists. Leaving them up made a recovered printer look
                    // broken and forced an OK per cascaded fault (#1266).
                    // Independent of recovery_dialog_ below: the user may
                    // have recovered from another client without HelixScreen
                    // ever showing its own recovery dialog.
                    helix::ui::dismiss_fault_modals();

                    // Guard against async callback firing after display destruction
                    if (inst.recovery_dialog_) {
                        spdlog::info("[KlipperRecovery] Klipper is READY, dismissing recovery "
                                     "dialog");
                        inst.dismiss_recovery_dialog();
                        helix::ui::notifications::show_transient_success(lv_tr("Printer ready"),
                                                                         3000);
                    } else if (expected_restart) {
                        // The restart completed with the dialog suppressed
                        // by its initiating flow, so still say so. A transient
                        // toast, deliberately not
                        // ui_notification_*: every severity there writes a
                        // history row, and klippy-being-ready is not
                        // history. A READY with nothing expected (first
                        // ready at app start) stays silent - the status
                        // icon already carries it.
                        helix::ui::notifications::show_transient_success(lv_tr("Printer ready"),
                                                                         3000);
                    }
                });
            }
        },
        // Immediate: the before-any-report guard has to be read when the value
        // is published. A deferred placeholder fire runs after the first report
        // lands and would pass it carrying the stale SHUTDOWN. Everything that
        // touches the UI below is queued already.
        ps_subjects, helix::ui::Dispatch::Immediate);

    // The setup wizard declines the dialog, and Klippy reports a fault once, so a
    // printer that was already faulted while the wizard ran has nothing left to
    // announce it when Home appears. The wizard closing re-asks.
    wizard_observer_ = observe<int>(
        &get_wizard_active_subject(), this,
        [](EmergencyStopOverlay* self, int active) {
            self->update_visibility();
            if (!active) {
                self->surface_reported_klippy_fault();
            }
        },
        get_app_globals_subjects_lifetime());

    always_visible_observer_ = observe<int>(
        SafetySettingsManager::instance().subject_estop_always_visible(), this,
        [](EmergencyStopOverlay* self, int /*always*/) { self->update_visibility(); },
        SafetySettingsManager::instance().get_subjects_lifetime());

    // Initial visibility update
    update_visibility();

    spdlog::debug("[EmergencyStop] Initialized visibility subject for contextual E-Stop buttons");
}

void EmergencyStopOverlay::update_visibility() {
    if (!printer_state_) {
        return;
    }

    // The contextual E-Stop must be reachable from the moment the machine starts
    // moving, which is BEFORE Moonraker reports a print: a host-side pre-start
    // block homes and probes while print_stats still reads standby (or the
    // previous job's terminal state).
    //
    // This used to hand-OR the raw job state with `start_phase != 0` and watch
    // both subjects to catch each half. That is job_holds_machine() spelled out,
    // so it asks the lifecycle once instead - one predicate, one observer, and
    // no second spelling to drift.
    const auto lifecycle = printer_state_->print_state().get_print_lifecycle();

    // A script the app sent holds the machine with no job to report it.
    const int held = (job_holds_machine(lifecycle) || machine_busy_count_ > 0) ? 1 : 0;
    // "Always show E-Stop" stays out of setup and touch calibration, which cover
    // the navbar and the button kept over it.
    const bool always = SafetySettingsManager::instance().get_estop_always_visible() &&
                        !is_wizard_active() && !navbar_covered_;
    const int visible = (held || always) ? 1 : 0;

    // Unchanged values notify nobody. Held goes first, so a button that appears
    // is never briefly grayed out for a job.
    lv_subject_set_int(&machine_held_, held);
    if (lv_subject_get_int(&estop_visible_) != visible) {
        lv_subject_set_int(&estop_visible_, visible);
        spdlog::debug("[EmergencyStop] Visibility changed: {} (lifecycle={}, held={})", visible,
                      static_cast<int>(lifecycle), held);
    }
}

void EmergencyStopOverlay::set_navbar_covered(bool covered) {
    navbar_covered_ = covered;
    update_visibility();
}

void EmergencyStopOverlay::acquire_machine_busy() {
    ++machine_busy_count_;
    update_visibility();
}

void EmergencyStopOverlay::release_machine_busy() {
    if (machine_busy_count_ > 0) {
        --machine_busy_count_;
    }
    update_visibility();
}

void EmergencyStopOverlay::handle_click() {
    spdlog::info("[EmergencyStop] Button clicked");

    if (!require_confirmation_) {
        execute_emergency_stop();
    } else if (confirmation_dialog_) {
        // The navbar button stays above modal backdrops, so it can be pressed
        // again while its own confirmation is up: that second press confirms.
        spdlog::info("[EmergencyStop] Second press while confirming - executing E-Stop");
        confirm_emergency_stop();
    } else {
        show_confirmation_dialog();
    }
}

void EmergencyStopOverlay::confirm_emergency_stop() {
    dismiss_confirmation_dialog();
    execute_emergency_stop();
}

void EmergencyStopOverlay::begin_lock_hold() {
    lock_hold_armed_ = true;
    lock_hold_start_tick_ = lv_tick_get();
    lv_subject_set_int(&lock_estop_hold_progress_, 0);
}

bool EmergencyStopOverlay::advance_lock_hold() {
    if (!lock_hold_armed_) {
        return false;
    }
    // The button left the screen under the finger (the job ended and it does not
    // stay up when idle), so the hold stops nothing.
    if (lv_subject_get_int(&estop_visible_) == 0) {
        reset_lock_hold();
        return false;
    }
    const uint32_t held = lv_tick_elaps(lock_hold_start_tick_);
    if (held < kLockEstopHoldMs) {
        lv_subject_set_int(&lock_estop_hold_progress_,
                           static_cast<int32_t>(held * 100 / kLockEstopHoldMs));
        return false;
    }
    lock_hold_armed_ = false;
    lv_subject_set_int(&lock_estop_hold_progress_, 0);
    spdlog::info("[EmergencyStop] E-Stop held {} ms on the lock screen - stopping", held);
    execute_emergency_stop();
    return true;
}

void EmergencyStopOverlay::reset_lock_hold() {
    lock_hold_armed_ = false;
    // The lock screen's delete also lands here, after deinit_subjects() at shutdown.
    if (subjects_initialized_) {
        lv_subject_set_int(&lock_estop_hold_progress_, 0);
    }
}

void EmergencyStopOverlay::execute_emergency_stop() {
    if (!api_) {
        spdlog::error("[EmergencyStop] Cannot execute: API not available");
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      lv_tr("Emergency stop failed: not connected"), 4000);
        return;
    }

    spdlog::warn("[EmergencyStop] Executing emergency stop (M112)!");

    api_->emergency_stop(
        []() {
            spdlog::info("[EmergencyStop] Emergency stop command sent successfully");
            // The callback can run on the WebSocket thread; the toast is main-thread only.
            helix::ui::run_on_main("EmergencyStop::activated", []() {
                ToastManager::instance().show(ToastSeverity::WARNING,
                                              lv_tr("Emergency stop activated"), 5000);
            });

            // Proactively show recovery dialog after E-stop
            // We know Klipper will be in SHUTDOWN state - don't wait for notification
            // which may not arrive due to WebSocket timing/disconnection
            EmergencyStopOverlay::instance().show_recovery_for(RecoveryReason::SHUTDOWN);
        },
        [](const MoonrakerError& err) {
            spdlog::error("[EmergencyStop] Emergency stop failed: {}", err.message);
            // The callback can run on the WebSocket thread; the toast is main-thread only.
            helix::ui::run_on_main("error_toast", [err]() {
                ToastManager::instance().show(
                    ToastSeverity::ERROR,
                    fmt::format(fmt::runtime(lv_tr("Emergency stop failed: {}")),
                                err.localized_message())
                        .c_str(),
                    5000);
            });
        });
}

void EmergencyStopOverlay::show_confirmation_dialog() {
    if (confirmation_dialog_) {
        spdlog::debug("[EmergencyStop] Confirmation dialog already visible");
        return;
    }

    spdlog::debug("[EmergencyStop] Showing confirmation dialog");

    // confirmation_dialog_ is a WidgetRef: it clears itself when the dialog object is
    // freed, so a backdrop tap or ESC that closes the modal never leaves a stale
    // handle that makes every later press read as "already visible".
    confirmation_dialog_ = helix::ui::ComponentModal::show_owned("estop_confirmation_dialog");

    if (!confirmation_dialog_) {
        spdlog::error("[EmergencyStop] Failed to create confirmation dialog, executing directly");
        execute_emergency_stop();
        return;
    }
    // Every other modal covers the navbar; this one must not, or the second
    // press on the E-Stop lands on the backdrop and closes the dialog instead.
    Modal::set_covers_chrome(confirmation_dialog_, false);

    spdlog::info("[EmergencyStop] Confirmation dialog shown");
}

void EmergencyStopOverlay::dismiss_confirmation_dialog() {
    if (confirmation_dialog_) {
        helix::ui::modal_hide(confirmation_dialog_);
        confirmation_dialog_ = nullptr;
        spdlog::debug("[EmergencyStop] Confirmation dialog dismissed");
    }
}

void EmergencyStopOverlay::show_recovery_dialog() {
    // Don't show if already visible
    spdlog::debug("[KlipperRecovery] show_recovery_dialog() called, recovery_dialog_={}",
                  static_cast<void*>(recovery_dialog_.get()));
    if (recovery_dialog_) {
        spdlog::debug("[KlipperRecovery] Recovery dialog already visible, skipping");
        return;
    }

    spdlog::info("[KlipperRecovery] Creating recovery dialog (reason: {})",
                 recovery_reason_str(recovery_reason_));

    // A WidgetRef, like the confirmation dialog: dismissing the modal by hand
    // must not block the next recovery dialog.
    recovery_dialog_ = helix::ui::ComponentModal::show_owned("klipper_recovery_dialog");
    spdlog::debug("[KlipperRecovery] Dialog created, recovery_dialog_={}",
                  static_cast<void*>(recovery_dialog_.get()));

    if (!recovery_dialog_) {
        spdlog::error("[KlipperRecovery] Failed to create recovery dialog");
        return;
    }

    if (recovery_reason_ == RecoveryReason::SHUTDOWN) {
        Modal::set_alert(recovery_dialog_, helix::alerts::Alert::KlippyShutdown);
    }

    // XML <view name="..."> is not applied by lv_xml_create — set explicitly for lookups
    lv_obj_set_name(recovery_dialog_, "klipper_recovery_card");
}

void EmergencyStopOverlay::dismiss_recovery_dialog() {
    if (recovery_dialog_) {
        helix::ui::modal_hide(recovery_dialog_);
        recovery_dialog_ = nullptr;
        recovery_reason_ = RecoveryReason::NONE;
        spdlog::debug("[KlipperRecovery] Recovery dialog dismissed");
    }
}

void EmergencyStopOverlay::show_recovery_for(RecoveryReason reason) {
    // Suppression is checked here rather than on the main thread because the
    // deadline is atomic and a suppressed event should cost nothing — an
    // intentional restart bursts these, and queueing each one only to drop it
    // later is waste.
    if (is_expected_restart()) {
        spdlog::info("[KlipperRecovery] Holding {} until the expected restart ends",
                     recovery_reason_str(reason));
        // Held back, not dropped. Both producers of this dialog fire once on an
        // edge, so a shutdown that lands inside the window has no second chance
        // to announce itself - without the latch and the re-check below, an
        // intentional-restart window that happens to cover a real, permanent
        // shutdown removes the dialog for good rather than delaying it. The
        // user-initiated restart window is one of these windows: a restart into
        // a persistent fault whose STARTUP Klippy never reported is otherwise
        // indistinguishable from the stop on its way down.
        pending_recovery_reason_.store(static_cast<int>(reason), std::memory_order_relaxed);
        helix::ui::queue_update("EmergencyStopOverlay::show_recovery_for",
                                []() { instance().arm_recovery_recheck(); });
        return;
    }

    // Everything below reads or writes recovery_dialog_ and recovery_reason_ and
    // queries ModalStack — main-thread state with no locking. Callers reach this
    // from the libhv event-loop thread (MoonrakerClient's event handler) and from
    // AbortManager, both of which already rely on this deferring for them, so the
    // hop belongs here where every caller gets it.
    // The bool is deliberately dropped here. This path carries a live edge from
    // the observer or the Moonraker event, not a reason replayed out of the
    // latch, so a guard declining it leaves nothing stranded that this caller
    // could hand back - the latch is empty. The re-check is where the return
    // value has an owner.
    helix::ui::queue_update("EmergencyStopOverlay::show_recovery_for",
                            [reason]() { (void)instance().show_recovery_for_main(reason); });
}

bool EmergencyStopOverlay::show_recovery_for_main(RecoveryReason reason, bool may_wait_for_reason) {
    // The three guards below decline rather than judge: each names a state the
    // user is expected to leave, not a verdict that this shutdown is unreal.
    // They return false so a caller holding the only copy of the reason - the
    // re-check, which took it out of the latch to get here - can put it back
    // instead of eating it.

    // Don't show during wizard
    if (is_wizard_active()) {
        spdlog::debug("[KlipperRecovery] Ignoring {} during setup wizard",
                      recovery_reason_str(reason));
        return false;
    }

    // Don't show if restart is in progress (expected shutdown cycle)
    if (restart_in_progress()) {
        spdlog::debug("[KlipperRecovery] Ignoring {} during restart operation",
                      recovery_reason_str(reason));
        return false;
    }

    // Don't show if AbortManager is handling controlled shutdown
    if (helix::AbortManager::instance().is_handling_shutdown()) {
        spdlog::debug("[KlipperRecovery] Ignoring {} - AbortManager handling recovery",
                      recovery_reason_str(reason));
        return false;
    }

    // An ERROR can be known before its reason (server.info names the state, only
    // printer.info says why), so hold the dialog briefly rather than flash one
    // with generic text. The reason arriving ends the hold.
    if (reason == RecoveryReason::ERROR && !recovery_dialog_ && printer_state_ &&
        printer_state_->network_state().get_klippy_fault_message().empty()) {
        klippy_reason_owed_ = true;
        if (may_wait_for_reason) {
            if (!klippy_reason_wait_timer_) {
                klippy_reason_wait_timer_ = lv_timer_create(
                    &EmergencyStopOverlay::klippy_reason_wait_cb, kKlippyReasonWaitMs, nullptr);
                lv_timer_set_repeat_count(klippy_reason_wait_timer_, 1);
            }
            return true;
        }
    }

    // Moonraker stops Klipper along with a bound power device, so Klipper being
    // down is the normal state of a printer switched off on purpose (#2076). That
    // stop carries no message, so a fault Klipper did report still shows.
    // Handled, not declined: there is nothing to retry.
    if (reason != RecoveryReason::DISCONNECTED && !recovery_dialog_ && printer_state_ &&
        printer_state_->network_state().get_klippy_fault_message().empty() &&
        helix::PowerDeviceState::instance().klipper_bound_device_off()) {
        spdlog::info("[KlipperRecovery] Not showing {}: a power device that stops Klipper is off",
                     recovery_reason_str(reason));
        return true;
    }

    // A mainboard switched off through a power device: Home's status icon and
    // power controls already cover it, and neither restart can reach an MCU
    // with no power. Handled, not declined: there is nothing to retry.
    if (reason != RecoveryReason::DISCONNECTED && !recovery_dialog_ && printer_state_ &&
        is_klippy_mcu_connect_error(printer_state_->network_state().get_klippy_fault_message()) &&
        helix::PowerDeviceState::instance().any_device_off()) {
        spdlog::info("[KlipperRecovery] Not showing {}: the MCU is unreachable and a power "
                     "device is off",
                     recovery_reason_str(reason));
        return true;
    }

    // If the dialog is still showing, a SHUTDOWN that loses Klippy altogether
    // becomes DISCONNECTED: the title and message change.
    if (recovery_dialog_) {
        if (reason == RecoveryReason::DISCONNECTED &&
            recovery_reason_ == RecoveryReason::SHUTDOWN) {
            spdlog::info("[KlipperRecovery] Connection dropped while SHUTDOWN dialog showing, "
                         "updating its text");
            recovery_reason_ = RecoveryReason::DISCONNECTED;
            helix::ui::queue_update("KlipperRecovery::update_dialog", []() {
                EmergencyStopOverlay::instance().update_recovery_dialog_content();
            });
        } else if (reason == RecoveryReason::ERROR && klippy_reason_owed_ &&
                   recovery_reason_ == RecoveryReason::DISCONNECTED) {
            // The connection dropped while the error waited for its reason.
            klippy_reason_owed_ = false;
            recovery_reason_ = RecoveryReason::ERROR;
            helix::ui::queue_update("KlipperRecovery::update_dialog", []() {
                EmergencyStopOverlay::instance().update_recovery_dialog_content();
            });
        } else {
            spdlog::debug("[KlipperRecovery] Recovery dialog already visible, ignoring {}",
                          recovery_reason_str(reason));
        }
        // Handled, not declined: the user is already looking at a recovery
        // dialog, so there is nothing left for a caller to hold on to.
        return true;
    }

    // A lost connection says nothing about the error still waiting for its reason.
    const bool reason_still_owed = klippy_reason_owed_ && reason == RecoveryReason::DISCONNECTED;
    cancel_klippy_reason_wait();
    klippy_reason_owed_ = reason_still_owed;
    recovery_reason_ = reason;
    // Whatever the latch was holding is now being shown.
    pending_recovery_reason_.store(static_cast<int>(RecoveryReason::NONE),
                                   std::memory_order_relaxed);

    // Already on the main thread (show_recovery_for marshalled us here), so this
    // is no longer the thread hop it once was — it is kept because the dialog is
    // built one tick later, after any modal currently mid-teardown has finished
    // leaving the stack. The re-entrancy guard below covers the gap.
    helix::ui::queue_update("KlipperRecovery::show_dialog", []() {
        auto& inst = EmergencyStopOverlay::instance();
        // Guard: dialog may have been shown by another deferred call in the meantime
        if (inst.recovery_dialog_) {
            return;
        }
        spdlog::info("[KlipperRecovery] Showing recovery dialog (reason: {})",
                     recovery_reason_str(inst.recovery_reason_));
        inst.show_recovery_dialog();
        inst.update_recovery_dialog_content();
        // A Klipper fault needs the user to restart it. A lost connection is often a
        // host reboot or a network blip that recovers on its own, so it does not wake.
        if (inst.recovery_dialog_ && inst.recovery_reason_ != RecoveryReason::DISCONNECTED) {
            helix::request_display_wake();
        }
    });

    return true;
}

void EmergencyStopOverlay::surface_reported_klippy_fault() {
    if (!printer_state_ || !printer_state_->network_state().klippy_state_reported()) {
        return;
    }
    const auto state = static_cast<KlippyState>(
        lv_subject_get_int(printer_state_->network_state().get_klippy_state_subject()));
    if (state == KlippyState::SHUTDOWN || state == KlippyState::ERROR) {
        spdlog::info("[KlipperRecovery] Klippy is {} after setup, showing recovery",
                     klippy_state_name(state));
        show_recovery_for(state == KlippyState::SHUTDOWN ? RecoveryReason::SHUTDOWN
                                                         : RecoveryReason::ERROR);
    }
}

EmergencyStopOverlay::~EmergencyStopOverlay() {
    cancel_recovery_recheck_timer();
    cancel_klippy_reason_wait();
}

void EmergencyStopOverlay::cancel_klippy_reason_wait() {
    klippy_reason_owed_ = false;
    if (!klippy_reason_wait_timer_) {
        return;
    }
    helix::ui::lv_timer_cancel_safe(klippy_reason_wait_timer_);
    klippy_reason_wait_timer_ = nullptr;
}

void EmergencyStopOverlay::klippy_reason_wait_cb(lv_timer_t* /*timer*/) {
    auto& inst = instance();
    inst.klippy_reason_wait_timer_ = nullptr;
    if (!inst.printer_state_ ||
        lv_subject_get_int(inst.printer_state_->network_state().get_klippy_state_subject()) !=
            static_cast<int>(KlippyState::ERROR)) {
        return;
    }
    if (inst.is_expected_restart()) {
        inst.show_recovery_for(RecoveryReason::ERROR);
        return;
    }
    (void)inst.show_recovery_for_main(RecoveryReason::ERROR, /*may_wait_for_reason=*/false);
}

RecoveryReason EmergencyStopOverlay::reason_for_current_state(RecoveryReason latched) const {
    // A disconnect is about the link, which klippy_state does not describe.
    if ((latched != RecoveryReason::SHUTDOWN && latched != RecoveryReason::ERROR) ||
        !printer_state_ || !printer_state_->network_state().klippy_state_reported()) {
        return latched;
    }
    // A held fault describes Klippy when it was latched; a later edge may be
    // queued behind this re-check or have been missed, so the state now decides.
    switch (static_cast<KlippyState>(
        lv_subject_get_int(printer_state_->network_state().get_klippy_state_subject()))) {
    case KlippyState::READY:
        return RecoveryReason::NONE;
    case KlippyState::SHUTDOWN:
        return RecoveryReason::SHUTDOWN;
    case KlippyState::ERROR:
        return RecoveryReason::ERROR;
    case KlippyState::STARTUP:
        return latched;
    }
    return latched;
}

uint32_t EmergencyStopOverlay::expected_restart_remaining_ms() const {
    // deadline_pending() owns the wraparound-safe "is the deadline still ahead
    // of us" question. When it is, lv_tick_elaps(deadline) is (now - deadline)
    // in unsigned arithmetic, so negating it gives the remaining ms.
    uint32_t remaining = 0;
    for (const std::atomic<uint32_t>* window : {&suppress_recovery_until_, &restart_expires_at_}) {
        if (deadline_pending(*window)) {
            const uint32_t deadline = window->load(std::memory_order_relaxed);
            remaining = std::max(remaining, 0u - lv_tick_elaps(deadline));
        }
    }
    return remaining;
}

void EmergencyStopOverlay::arm_recovery_recheck() {
    // +1 lands the timer strictly past the later deadline rather than exactly on
    // it; with every window already closed, re-check on the next tick. A restart
    // window can also close before its deadline (its command failed to send), so
    // a long wait is looked at again every kRecoveryRecheckRetryMs.
    const uint32_t delay = std::min(expected_restart_remaining_ms() + 1, kRecoveryRecheckRetryMs);

    // A window-driven re-check starts the retry budget over: whatever declined
    // the last one has had a whole suppression window to clear.
    recovery_recheck_retries_ = 0;
    arm_recovery_recheck_in(delay);
}

void EmergencyStopOverlay::arm_recovery_recheck_in(uint32_t delay_ms) {
    cancel_recovery_recheck_timer();
    recovery_recheck_timer_ =
        lv_timer_create(&EmergencyStopOverlay::recovery_recheck_cb, delay_ms, nullptr);
    // One-shot. Also what makes it runnable under the test harness, which only
    // executes timers with a finite repeat count (tests/ui_test_utils.h).
    lv_timer_set_repeat_count(recovery_recheck_timer_, 1);
}

void EmergencyStopOverlay::cancel_recovery_recheck_timer() {
    if (!recovery_recheck_timer_) {
        return;
    }
    helix::ui::lv_timer_cancel_safe(recovery_recheck_timer_);
    recovery_recheck_timer_ = nullptr;
}

void EmergencyStopOverlay::recovery_recheck_cb(lv_timer_t* /*timer*/) {
    auto& inst = instance();
    // LVGL deletes a spent one-shot itself, so drop our handle before anything
    // below can re-arm and overwrite it.
    inst.recovery_recheck_timer_ = nullptr;

    if (inst.is_expected_restart()) {
        // A window was extended or opened while we waited (a chained config
        // write, a restart). Follow it rather than reporting a shutdown the user
        // is still expecting.
        inst.arm_recovery_recheck();
        return;
    }

    int pending = inst.pending_recovery_reason_.exchange(static_cast<int>(RecoveryReason::NONE),
                                                         std::memory_order_relaxed);
    if (pending == static_cast<int>(RecoveryReason::NONE)) {
        // Klipper came back inside the window, or nothing was ever held. The
        // guard against manufacturing a dialog at the end of every restart.
        return;
    }
    pending = static_cast<int>(inst.reason_for_current_state(static_cast<RecoveryReason>(pending)));
    if (pending == static_cast<int>(RecoveryReason::NONE)) {
        spdlog::info("[KlipperRecovery] Klippy is READY; dropping the held recovery reason");
        return;
    }

    spdlog::info("[KlipperRecovery] Expected-restart window ended with {} still pending",
                 recovery_reason_str(static_cast<RecoveryReason>(pending)));
    if (inst.recovery_recheck_retries_ == 0) {
        // The status lights held back their error state for the same window.
        helix::led::LedAutoState::instance().evaluate();
    }
    // Already on the main thread: this is an lv_timer callback.
    if (inst.show_recovery_for_main(static_cast<RecoveryReason>(pending))) {
        inst.recovery_recheck_retries_ = 0;
        return;
    }

    // Declined by one of show_recovery_for_main()'s three guards. The exchange
    // above is the only copy of the reason there is, so put it back rather than
    // let a transient guard finish the job the suppression window was stopped
    // from doing - a consumed reason here is exactly the silently-eaten shutdown
    // the latch exists to prevent. compare_exchange from NONE so a fresher
    // reason latched while this callback ran wins over the stale one.
    int expected = static_cast<int>(RecoveryReason::NONE);
    inst.pending_recovery_reason_.compare_exchange_strong(expected, pending,
                                                          std::memory_order_relaxed);

    if (++inst.recovery_recheck_retries_ > kRecoveryRecheckMaxRetries) {
        spdlog::warn("[KlipperRecovery] {} still blocked after {} re-checks - staying latched, "
                     "no further re-arm",
                     recovery_reason_str(static_cast<RecoveryReason>(pending)),
                     kRecoveryRecheckMaxRetries);
        return;
    }

    spdlog::debug("[KlipperRecovery] Re-check {} declined, retrying in {}ms",
                  recovery_reason_str(static_cast<RecoveryReason>(pending)),
                  kRecoveryRecheckRetryMs);
    inst.arm_recovery_recheck_in(kRecoveryRecheckRetryMs);
}

namespace {
// Runs on the WebSocket thread, before the disconnect that frame announces can
// be judged: suppress_recovery_dialog() is an atomic store.
const UiRequestRegistration s_expect_disconnect_registration{
    UiRequestKind::ExpectKlippyDisconnect, [](const UiRequest&) {
        EmergencyStopOverlay::instance().suppress_recovery_dialog(recovery_suppression::NORMAL);
    }};
// A Moonraker restart takes klippy's connection down for as long as a firmware
// restart does, with no toast: the caller already said why.
const UiRequestRegistration s_expect_moonraker_restart_registration{
    UiRequestKind::ExpectMoonrakerRestart, [](const UiRequest&) {
        EmergencyStopOverlay::instance().suppress_recovery_dialog(recovery_suppression::LONG);
    }};
} // namespace

void EmergencyStopOverlay::suppress_recovery_dialog(uint32_t duration_ms) {
    // Callable from the WebSocket background thread (Moonraker gcode callbacks) —
    // the deadline is atomic so main-thread readers never see a torn value.
    suppress_recovery_until_.store(lv_tick_get() + duration_ms, std::memory_order_relaxed);
    spdlog::info("[KlipperRecovery] Suppressing recovery dialog for {}ms", duration_ms);
}

void EmergencyStopOverlay::extend_recovery_suppression(uint32_t duration_ms) {
    const uint32_t wanted = lv_tick_get() + duration_ms;
    uint32_t current = suppress_recovery_until_.load(std::memory_order_relaxed);
    do {
        // A pending deadline later than the wanted one is a longer window some
        // flow already asked for; keep it.
        const bool pending = current != 0 && lv_tick_elaps(current) > (UINT32_MAX / 2);
        if (pending && static_cast<int32_t>(current - wanted) > 0) {
            return;
        }
    } while (!suppress_recovery_until_.compare_exchange_weak(current, wanted,
                                                             std::memory_order_relaxed));
    spdlog::info("[KlipperRecovery] Suppressing recovery dialog for {}ms", duration_ms);
}

bool EmergencyStopOverlay::is_recovery_suppressed() const {
    return deadline_pending(suppress_recovery_until_);
}

void EmergencyStopOverlay::begin_restart_window() {
    // Callable from any thread for the same reason suppress_recovery_dialog()
    // is: one atomic store of a deadline.
    restart_saw_startup_.store(false, std::memory_order_relaxed);
    restart_expires_at_.store(lv_tick_get() + recovery_suppression::kRestartFlagTimeout,
                              std::memory_order_relaxed);
    spdlog::debug("[KlipperRecovery] Restart in flight for up to {}ms",
                  recovery_suppression::kRestartFlagTimeout);
}

bool EmergencyStopOverlay::restart_in_progress() const {
    return deadline_pending(restart_expires_at_);
}

void EmergencyStopOverlay::end_restart_window() {
    restart_expires_at_.store(0, std::memory_order_relaxed);
    restart_saw_startup_.store(false, std::memory_order_relaxed);
}

bool EmergencyStopOverlay::is_expected_restart() const {
    // Read the restart window first: a flow that arms the restart and then the
    // suppression window can otherwise slip between the two reads and produce a
    // false negative for a restart that is genuinely in flight.
    return restart_in_progress() || is_recovery_suppressed();
}

void EmergencyStopOverlay::update_recovery_dialog_content() {
    auto content = get_recovery_content(recovery_reason_);
    lv_subject_set_string(&recovery_title_subject_, lv_tr(content.title));
    spdlog::debug("[KlipperRecovery] Updated dialog content: reason={}",
                  recovery_reason_str(recovery_reason_));

    // A dialog already showing klippy's reason that then loses the connection
    // keeps that reason; only the title and buttons change. The retired fault
    // alerts are gone, so this body is the only place the reason is on screen.
    // The cached state_message is not re-read: after a disconnect it can still
    // be a READY-era "Printer is ready". This dialog is the only carrier.
    if (recovery_reason_ == RecoveryReason::DISCONNECTED && helix::ui::fault_carrier_showing()) {
        return;
    }

    // Use actual Klipper state_message if available (e.g. "Max force exceeded...")
    std::string message;
    std::string code;
    FirmwareCodeScheme scheme = FirmwareCodeScheme::Opaque;
    if (printer_state_ && (recovery_reason_ == RecoveryReason::SHUTDOWN ||
                           recovery_reason_ == RecoveryReason::ERROR)) {
        const std::string state_msg = printer_state_->network_state().get_klippy_fault_message();
        if (!state_msg.empty()) {
            message = state_msg;
            // Klipper sometimes reports the reason as a JSON envelope
            // (`{"code":"key1","msg":"..."}`), sometimes as prose with one spliced
            // in. Reuse the gcode router's decoder rather than showing the user raw
            // JSON: it lifts msg into the text and hands the code back separately for
            // the header slot. Prose and malformed envelopes come back untouched.
            GcodeErrorRouter::clean_error_text(message, code, &scheme);
        }
    }
    // Klippy's own reason restates any "Printer Error" alert raised for this
    // fault, and this dialog adds the restart, so it becomes the one dialog for
    // it. Generic text restates nothing, and the alerts stay.
    helix::ui::set_fault_carrier(message.empty() ? nullptr : recovery_dialog_.get());
    // As the console classifier does: an error-table code is the identity, and
    // an opaque code's envelope carries prose the table may know.
    const bool prose = code.empty() || scheme == FirmwareCodeScheme::Opaque;
    const auto known =
        message.empty() || !prose
            ? std::optional<helix::error_wording::Classification>{}
            : helix::error_wording::classify(message, &printer_state_->get_discovery());
    const auto worded = known ? helix::error_wording::word(*known) : std::nullopt;
    // A firmware that shuts down with a structured code in the reason.
    const auto coded =
        message.empty() || !code.empty() || worded
            ? std::nullopt
            : helix::faultcodes::classify(printer_state_->get_discovery(), "!! " + message);
    if (message.empty()) {
        message = lv_tr(content.message);
    } else if (coded && !coded->title.empty()) {
        // Only a code the firmware's table words: an unworded one's detail is
        // the firmware's own sentence, already in the reason below.
        lv_subject_set_string(&recovery_title_subject_, coded->title.c_str());
        message = coded->detail + "\n\n" + message;
    } else if (worded) {
        // What went wrong and what to do, above Klipper's own text: a support
        // thread still needs the firmware's exact words, and a config error's
        // names the option and section to fix. The guidance goes first so a
        // long reason cannot push it out of the subject buffer.
        lv_subject_set_string(&recovery_title_subject_, worded->summary.c_str());
        message = worded->detail() + "\n\n" + message;
    }

    // Update subjects — XML bindings in klipper_recovery_dialog.xml react automatically
    lv_subject_set_string(&recovery_message_subject_, message.c_str());
    lv_subject_set_string(&recovery_code_subject_, code.c_str());
    lv_subject_set_int(&recovery_has_code_, code.empty() ? 0 : 1);
}

// A second restart sent while Klipper is still coming up from the first can
// leave it halted on a serial port the first one still holds.
bool EmergencyStopOverlay::refuse_restart_in_flight() {
    if (!restart_in_progress()) {
        return false;
    }
    spdlog::warn("[KlipperRecovery] Restart refused: one is already in flight");
    ToastManager::instance().show(ToastSeverity::WARNING, lv_tr("A restart is already in progress"),
                                  3000);
    return true;
}

void EmergencyStopOverlay::restart_klipper() {
    if (!api_) {
        spdlog::error("[KlipperRecovery] Cannot restart: API not available");
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Restart failed: not connected"),
                                      4000);
        return;
    }
    if (refuse_restart_in_flight()) {
        return;
    }

    // Suppress recovery dialog during restart - Klipper briefly enters SHUTDOWN
    begin_restart_window();

    spdlog::info("[KlipperRecovery] Restarting Klipper...");
    ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Restarting Klipper..."), 3000);

    api_->restart_klipper(
        []() {
            spdlog::info("[KlipperRecovery] Klipper restart command sent");
            // Toast will update when klippy_state changes to READY
        },
        [](const MoonrakerError& err) {
            if (err.is_klippy_disconnect()) {
                // printer.restart travels through Klippy, so it cannot start a
                // Klippy host that is not running. The recovery chain can: its
                // platform script restarts the Klipper service itself.
                spdlog::warn("[KlipperRecovery] Klippy host not connected ({}); escalating to "
                             "the recovery chain",
                             err.message);
                helix::ui::run_on_main("restart_klipper_escalate", []() {
                    EmergencyStopOverlay::instance().end_restart_window();
                    EmergencyStopOverlay::instance().firmware_restart();
                });
                return;
            }
            spdlog::error("[KlipperRecovery] Klipper restart failed: {}", err.message);
            if (!restart_may_be_running(err)) {
                EmergencyStopOverlay::instance().end_restart_window();
            }
            // The callback can run on the WebSocket thread; the toast is main-thread only.
            helix::ui::run_on_main("error_toast", [err]() {
                ToastManager::instance().show(
                    ToastSeverity::ERROR,
                    fmt::format(fmt::runtime(lv_tr("Restart failed: {}")), err.localized_message())
                        .c_str(),
                    5000);
            });
        });
}

void EmergencyStopOverlay::firmware_restart() {
    if (!api_) {
        spdlog::error("[KlipperRecovery] Cannot firmware restart: API not available");
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Restart failed: not connected"),
                                      4000);
        return;
    }
    if (refuse_restart_in_flight()) {
        return;
    }

    // Suppress recovery dialog during restart - Klipper briefly enters SHUTDOWN
    begin_restart_window();

    spdlog::info("[KlipperRecovery] Firmware restarting (via recovery service)...");
    ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Firmware restarting..."), 3000);

    // Route through PrinterRecoveryService so platforms with deeper recovery
    // requirements (K2's klipper_mcu daemon, AD5M-style RS-485 bridges, etc.)
    // get the platform-correct restart sequence. Stock Klipper / RatOS Pi
    // automatically fall back to printer.firmware_restart — same behavior as
    // before from the user's perspective.
    helix::PrinterRecoveryService recovery(api_);
    recovery.recover(
        [](helix::RecoveryOutcome) {
            spdlog::info("[KlipperRecovery] Recovery initiated");
            // Toast will update when klippy_state changes to READY
        },
        [](const MoonrakerError& err) {
            spdlog::error("[KlipperRecovery] Recovery failed: {}", err.message);
            if (!restart_may_be_running(err)) {
                EmergencyStopOverlay::instance().end_restart_window();
            }
            // The callback can run on the WebSocket thread; the toast is main-thread only.
            helix::ui::run_on_main("error_toast", [err]() {
                ToastManager::instance().show(
                    ToastSeverity::ERROR,
                    fmt::format(fmt::runtime(lv_tr("Firmware restart failed: {}")),
                                err.localized_message())
                        .c_str(),
                    5000);
            });
        });
}

bool EmergencyStopOverlay::refuse_moonraker_restart() {
    if (!api_ || !api_->is_connected()) {
        spdlog::error("[KlipperRecovery] Cannot restart Moonraker: not connected");
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Restart failed: not connected"),
                                      4000);
        return true;
    }
    if (printer_state_ &&
        lv_subject_get_int(printer_state_->print_state().get_job_holds_machine_subject()) != 0) {
        spdlog::warn("[KlipperRecovery] Moonraker restart refused: a job holds the machine");
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("Cannot restart Moonraker while printing"), 3000);
        return true;
    }
    return refuse_restart_in_flight();
}

void EmergencyStopOverlay::restart_moonraker() {
    if (refuse_moonraker_restart()) {
        return;
    }

    // The websocket closes with Moonraker and libhv reconnects by itself, so
    // the close is not reported as a lost connection.
    helix::ui::begin_expected_klippy_restart("Restarting Moonraker...", api_);

    api_->restart_moonraker(
        []() { spdlog::info("[KlipperRecovery] Moonraker restart command sent"); },
        [](const MoonrakerError& err) {
            // Moonraker going down fails its own pending reply: success, not an error.
            if (restart_may_be_running(err)) {
                spdlog::info("[KlipperRecovery] Moonraker restart reply lost: {}", err.message);
                return;
            }
            spdlog::error("[KlipperRecovery] Moonraker restart failed: {}", err.message);
            // The callback can run on the WebSocket thread; the toast is main-thread only.
            helix::ui::run_on_main("error_toast", [err]() {
                ToastManager::instance().show(
                    ToastSeverity::ERROR,
                    fmt::format(fmt::runtime(lv_tr("Restart failed: {}")), err.localized_message())
                        .c_str(),
                    5000);
            });
        });
}

// Static callback trampolines
void EmergencyStopOverlay::emergency_stop_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    EmergencyStopOverlay::instance().handle_click();
}

// The lock screen's E-Stop sits on lv_layer_top, above every modal, so a
// confirmation dialog would open hidden behind it. Holding the button is the
// confirmation there.
void EmergencyStopOverlay::lock_screen_estop_pressed(lv_event_t* e) {
    LV_UNUSED(e);
    EmergencyStopOverlay::instance().begin_lock_hold();
}

void EmergencyStopOverlay::lock_screen_estop_pressing(lv_event_t* e) {
    if (EmergencyStopOverlay::instance().advance_lock_hold()) {
        helix::ui::end_press(e);
    }
}

void EmergencyStopOverlay::lock_screen_estop_released(lv_event_t* e) {
    LV_UNUSED(e);
    EmergencyStopOverlay::instance().reset_lock_hold();
}

void EmergencyStopOverlay::estop_dialog_cancel_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::debug("[EmergencyStop] Cancel clicked - aborting E-Stop");
    EmergencyStopOverlay::instance().dismiss_confirmation_dialog();
}

void EmergencyStopOverlay::estop_dialog_confirm_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::debug("[EmergencyStop] Confirm clicked - executing E-Stop");
    EmergencyStopOverlay::instance().confirm_emergency_stop();
}

void EmergencyStopOverlay::recovery_restart_klipper_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::debug("[KlipperRecovery] Restart Klipper clicked");
    auto& instance = EmergencyStopOverlay::instance();
    // A refused tap keeps the dialog, the user's only way to retry.
    if (instance.refuse_restart_in_flight()) {
        return;
    }
    Modal::answer_alert(instance.recovery_dialog_, helix::alerts::Outcome::Acted);
    instance.dismiss_recovery_dialog();
    instance.restart_klipper();
}

void EmergencyStopOverlay::recovery_firmware_restart_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::debug("[KlipperRecovery] Firmware Restart clicked");
    auto& instance = EmergencyStopOverlay::instance();
    // A refused tap keeps the dialog, the user's only way to retry.
    if (instance.refuse_restart_in_flight()) {
        return;
    }
    Modal::answer_alert(instance.recovery_dialog_, helix::alerts::Outcome::Acted);
    instance.dismiss_recovery_dialog();
    instance.firmware_restart();
}

void EmergencyStopOverlay::recovery_dismiss_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::debug("[KlipperRecovery] Dismiss clicked");
    auto& instance = EmergencyStopOverlay::instance();
    Modal::answer_alert(instance.recovery_dialog_, helix::alerts::Outcome::Declined);
    instance.dismiss_recovery_dialog();
}

// Advanced panel button callbacks
void EmergencyStopOverlay::advanced_estop_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::info("[Advanced] E-Stop clicked from Advanced panel");
    EmergencyStopOverlay::instance().handle_click();
}

void EmergencyStopOverlay::advanced_restart_klipper_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::info("[Advanced] Restart Klipper clicked from Advanced panel");
    EmergencyStopOverlay::instance().request_restart(RestartKind::Klipper);
}

void EmergencyStopOverlay::advanced_firmware_restart_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::info("[Advanced] Firmware Restart clicked from Advanced panel");
    EmergencyStopOverlay::instance().request_restart(RestartKind::Firmware);
}

void EmergencyStopOverlay::advanced_restart_moonraker_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::info("[Advanced] Restart Moonraker clicked from Advanced panel");
    auto& instance = EmergencyStopOverlay::instance();
    if (instance.refuse_moonraker_restart()) {
        return;
    }
    helix::ui::modal_confirm(
        lv_tr("Restart Moonraker?"),
        lv_tr("The screen will lose its connection to the printer for a few seconds."),
        ModalSeverity::Warning, lv_tr("Restart"),
        [] { EmergencyStopOverlay::instance().restart_moonraker(); });
}

void EmergencyStopOverlay::home_firmware_restart_clicked(lv_event_t* e) {
    LV_UNUSED(e);
    spdlog::info("[Home] Firmware Restart clicked from Home panel");
    EmergencyStopOverlay::instance().request_restart(RestartKind::Firmware);
}

void EmergencyStopOverlay::request_restart(RestartKind kind) {
    if (refuse_restart_in_flight()) {
        return;
    }

    auto send = [kind] {
        auto& instance = EmergencyStopOverlay::instance();
        kind == RestartKind::Klipper ? instance.restart_klipper() : instance.firmware_restart();
    };

    // A halted Klipper has nothing left to interrupt. SHUTDOWN is also the subject's
    // placeholder before the first report, when a job may well be running.
    bool job_at_risk = false;
    if (printer_state_) {
        const auto klippy = static_cast<KlippyState>(
            lv_subject_get_int(printer_state_->network_state().get_klippy_state_subject()));
        if (printer_state_->network_state().klippy_state_reported() &&
            (klippy == KlippyState::SHUTDOWN || klippy == KlippyState::ERROR)) {
            send();
            return;
        }
        job_at_risk =
            lv_subject_get_int(printer_state_->print_state().get_job_holds_machine_subject()) != 0;
    }

    const bool klipper = kind == RestartKind::Klipper;
    const char* body =
        job_at_risk ? lv_tr("This will restart Klipper. The running print will be lost.")
        : klipper   ? lv_tr("This will restart Klipper.")
                    : lv_tr("This will restart Klipper firmware. Any active operations will be "
                              "interrupted.");
    helix::ui::modal_confirm(klipper ? lv_tr("Restart Klipper?") : lv_tr("Restart Firmware?"), body,
                             ModalSeverity::Warning, lv_tr("Restart"), send);
}

namespace helix {
namespace ui {

namespace {
// A request's text, when it carries one, is the initiating flow's own
// announcement (KlipperConfigEditor::set_restart_announcement()).
const UiRequestRegistration s_expect_restart_registration{
    UiRequestKind::ExpectKlippyRestart, [](const UiRequest& request) {
        begin_expected_klippy_restart(request.text.empty() ? std::string("Firmware restarting...")
                                                           : request.text,
                                      request.api);
    }};
} // namespace

void begin_expected_klippy_restart(std::string message, IMoonrakerAPI* api) {
    // The suppression writes are atomic deadline stores, safe right here on
    // any thread; the toast is LVGL-facing so it hops to the main thread.
    EmergencyStopOverlay::instance().extend_recovery_suppression(recovery_suppression::LONG);
    if (api) {
        api->suppress_disconnect_modal(kExpectedRestartDisconnectModalMs);
    }
    // By value, because the toast is shown on a later main-thread tick.
    queue_update("begin_expected_klippy_restart", [message = std::move(message)]() {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr(message.c_str()), 3000);
    });
}

} // namespace ui
} // namespace helix
