// SPDX-License-Identifier: GPL-3.0-or-later

#include "abort_manager.h"

#include "ui_callback_helpers.h"
#include "ui_effects.h"
#include "ui_emergency_stop.h"
#include "ui_update_queue.h"
#include "ui_utils.h"

#include "data_root_resolver.h"
#include "i_moonraker_api.h"
#include "moonraker_request_tracker.h"
#include "observer_factory.h"
#include "printer_recovery_service.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "static_panel_registry.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstring>

namespace helix {

// ============================================================================
// Singleton Instance
// ============================================================================

AbortManager& AbortManager::instance() {
    static AbortManager instance;
    return instance;
}

// ============================================================================
// Initialization
// ============================================================================

void AbortManager::init(IMoonrakerAPI* api, PrinterState* state) {
    api_ = api;
    printer_state_ = state;
    spdlog::debug("[AbortManager] Initialized with dependencies");
}

void AbortManager::init_subjects() {
    if (subjects_initialized_) {
        return;
    }

    // Register XML component for the modal
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/abort_progress_modal.xml").c_str());

    // Register E-Stop button callback (unique name per L039)
    register_xml_callbacks({
        {"on_abort_emergency_stop",
         [](lv_event_t*) {
             spdlog::warn("[AbortManager] E-Stop button pressed from abort modal");
             AbortManager::instance().escalate_to_estop();
         }},
    });

    // Initialize state subject (default IDLE)
    UI_MANAGED_SUBJECT_INT(abort_state_subject_, static_cast<int>(State::IDLE), "abort_state",
                           subjects_);

    // Initialize progress message subject
    UI_MANAGED_SUBJECT_STRING(progress_message_subject_, progress_message_buf_, "",
                              "abort_progress_message", subjects_);

    subjects_initialized_ = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticPanelRegistry::instance().register_destroy(
        "AbortManagerSubjects", []() { helix::AbortManager::instance().deinit_subjects(); });

    spdlog::debug("[AbortManager] Subjects initialized");
}

void AbortManager::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    // Cancel any pending timers
    cancel_all_timers();

    // Clear klippy observer before deinitializing subjects
    // (cancel_state_observer_ already handled by cancel_all_timers() above)
    klippy_observer_.reset();

    // Delete backdrop (and its child dialog) if it exists
    // (Display may already be deleted if window was closed via X button)
    helix::ui::safe_delete(backdrop_);

    // Deinitialize all subjects via RAII manager
    subjects_.deinit_all();

    subjects_initialized_ = false;
    spdlog::trace("[AbortManager] Subjects deinitialized");
}

// ============================================================================
// Public API
// ============================================================================

void AbortManager::start_abort(Entry entry) {
    // Ignore if already aborting
    if (is_aborting()) {
        spdlog::debug("[AbortManager] Already aborting, ignoring start_abort()");
        return;
    }
    // A reply still in flight from the previous sequence must not advance this one
    lifetime_.invalidate();

    spdlog::info("[AbortManager] Starting abort sequence");
    escalation_level_ = 0;
    heater_interrupt_sent_ms_ = 0;
    {
        std::lock_guard<std::mutex> lock(message_mutex_);
        last_result_message_.clear();
    }

    if (entry == Entry::Cancel) {
        spdlog::info("[AbortManager] Caller ended the queue's wait; cancelling directly");
        set_state(State::SENT_CANCEL);
        set_progress_message("Stopping print...");
        send_cancel_print();
        return;
    }
    if (entry == Entry::EmergencyStop) {
        spdlog::info("[AbortManager] Caller confirmed an emergency stop");
        escalate_to_estop();
        return;
    }

    // Ask the capability instead of probing: sending HEATER_INTERRUPT to firmware without it
    // errors and clutters the user's console (prestonbrown/helixscreen#685)
    if (heater_interrupt_support_ == HeaterInterruptSupport::UNKNOWN && printer_state_) {
        bool supported = printer_state_->get_capability_overrides().supports_heater_interrupt();
        heater_interrupt_support_ =
            supported ? HeaterInterruptSupport::SUPPORTED : HeaterInterruptSupport::UNSUPPORTED;
        spdlog::info("[AbortManager] HEATER_INTERRUPT support from discovery: {}",
                     supported ? "SUPPORTED" : "UNSUPPORTED");
    }

    // Decide starting state based on HEATER_INTERRUPT support
    if (heater_interrupt_support_ == HeaterInterruptSupport::SUPPORTED) {
        // Supported - send HEATER_INTERRUPT as a soft interrupt (helps with M109 waits)
        spdlog::debug("[AbortManager] HEATER_INTERRUPT supported, sending it");
        set_state(State::TRY_HEATER_INTERRUPT);
        set_progress_message("Stopping print...");
        try_heater_interrupt();
    } else {
        // Unsupported or unknown - skip HEATER_INTERRUPT, go directly to PROBE_QUEUE
        spdlog::debug("[AbortManager] HEATER_INTERRUPT unsupported, skipping to PROBE_QUEUE");
        set_state(State::PROBE_QUEUE);
        set_progress_message("Stopping print...");
        start_probe();
    }
}

bool AbortManager::is_aborting() const {
    State current = abort_state_.load();
    return current != State::IDLE && current != State::COMPLETE;
}

namespace {
int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace

bool AbortManager::interrupted_a_command() const {
    const int64_t sent = heater_interrupt_sent_ms_.load();
    if (sent == 0) {
        return false;
    }
    return is_aborting() || steady_now_ms() - sent < kInterruptEchoWindowMs;
}

bool AbortManager::is_idle() const {
    return abort_state_.load() == State::IDLE;
}

bool AbortManager::is_handling_shutdown() const {
    // Check persistent flag first - this persists even after state machine completes
    if (shutdown_recovery_in_progress_.load()) {
        return true;
    }
    // Also check states for completeness
    State current = abort_state_.load();
    return current == State::SENT_ESTOP || current == State::SENT_RESTART ||
           current == State::WAITING_RECONNECT;
}

AbortManager::State AbortManager::get_state() const {
    return abort_state_.load();
}

AbortManager::HeaterInterruptSupport AbortManager::get_heater_interrupt_support() const {
    return heater_interrupt_support_.load();
}

std::string AbortManager::get_state_name() const {
    switch (abort_state_.load()) {
    case State::IDLE:
        return "IDLE";
    case State::TRY_HEATER_INTERRUPT:
        return "TRY_HEATER_INTERRUPT";
    case State::PROBE_QUEUE:
        return "PROBE_QUEUE";
    case State::SENT_CANCEL:
        return "SENT_CANCEL";
    case State::SENT_ESTOP:
        return "SENT_ESTOP";
    case State::SENT_RESTART:
        return "SENT_RESTART";
    case State::WAITING_RECONNECT:
        return "WAITING_RECONNECT";
    case State::COMPLETE:
        return "COMPLETE";
    default:
        return "UNKNOWN";
    }
}

std::string AbortManager::get_progress_message() const {
    return std::string(progress_message_buf_);
}

std::string AbortManager::last_result_message() const {
    std::lock_guard<std::mutex> lock(message_mutex_);
    return last_result_message_;
}

int AbortManager::escalation_level() const {
    return escalation_level_.load();
}

int AbortManager::get_commands_sent_count() const {
    return commands_sent_.load();
}

lv_subject_t* AbortManager::get_abort_state_subject() {
    return &abort_state_subject_;
}

lv_subject_t* AbortManager::get_progress_message_subject() {
    return &progress_message_subject_;
}

// ============================================================================
// State Machine Transitions
// ============================================================================

void AbortManager::try_heater_interrupt() {
    // If no API, just stay in TRY_HEATER_INTERRUPT state
    // Tests will call on_heater_interrupt_*() via AbortManagerTestAccess to progress
    if (!api_) {
        spdlog::debug("[AbortManager] No API, waiting for test callback in TRY_HEATER_INTERRUPT");
        return;
    }

    commands_sent_++;

    // Start timeout timer (one-shot; guard auto-deletes on reassignment or destruction)
    auto* t = lv_timer_create(heater_interrupt_timer_cb, kHeaterInterruptTimeoutMs, this);
    lv_timer_set_repeat_count(t, 1);
    heater_interrupt_timer_.reset(t);

    heater_interrupt_sent_ms_ = steady_now_ms();
    // Send HEATER_INTERRUPT G-code.
    // ERROR_OWNERSHIP_OK: the error advances the abort state machine; "Unknown
    // command" from a printer without it is expected and must stay quiet.
    api_->execute_gcode(
        "HEATER_INTERRUPT",
        // Success - HEATER_INTERRUPT supported
        lifetime_.bg_cb("AbortManager::heater_interrupt_ok",
                        [this]() { on_heater_interrupt_success(); }),
        // Error - likely "Unknown command"
        lifetime_.bg_cb("AbortManager::heater_interrupt_err", [this](const MoonrakerError& err) {
            spdlog::debug("[AbortManager] HEATER_INTERRUPT error: {}", err.message);
            on_heater_interrupt_error();
        }));
}

void AbortManager::start_probe() {
    // If no API, just stay in PROBE_QUEUE state
    // Tests will call on_probe_*() via AbortManagerTestAccess to progress
    if (!api_) {
        spdlog::debug("[AbortManager] No API, waiting for test callback in PROBE_QUEUE");
        return;
    }

    commands_sent_++;

    // Start timeout timer (one-shot)
    auto* t = lv_timer_create(probe_timer_cb, kProbeTimeoutMs, this);
    lv_timer_set_repeat_count(t, 1);
    probe_timer_.reset(t);

    // Send M115 to probe the queue
    api_->execute_gcode(
        "M115",
        // Success - queue is responsive
        lifetime_.bg_cb("AbortManager::probe_ok", [this]() { on_probe_response(); }),
        // Error - treat as timeout/blocked
        lifetime_.bg_cb("AbortManager::probe_err",
                        [this](const MoonrakerError& /* err */) { on_probe_timeout(); }));
}

bool AbortManager::in_print_start() const {
    return printer_state_ && printer_state_->print_state().is_in_print_start();
}

void AbortManager::send_cancel_print() {
    // Register observer on print_state_enum to detect when Klipper reports print ended
    // This allows early completion before the timeout when the cancel finishes
    if (printer_state_) {
        // RAW_PRINT_STATE_OK: subscribes to the WIRE deliberately - the cancel macro's
        // completion is something the PRINTER reports, and Preparing is not a
        // state CANCEL_PRINT can produce.
        cancel_state_observer_ = helix::ui::observe_print_state(
            printer_state_->print_state().get_print_state_enum_subject(), this,
            [](AbortManager* self, PrintJobState value) {
                self->on_print_state_during_cancel(value);
            },
            printer_state_->get_subjects_lifetime(), helix::ui::Dispatch::Immediate);
        spdlog::debug("[AbortManager] Registered print_state_enum observer for cancel detection");
    }

    // If no API, just stay in SENT_CANCEL state
    // Tests will call on_cancel_*() via AbortManagerTestAccess to progress
    if (!api_) {
        spdlog::debug("[AbortManager] No API, waiting for test callback in SENT_CANCEL");
        return;
    }

    commands_sent_++;

    // Start timeout timer (one-shot)
    bool escalation_enabled = SafetySettingsManager::instance().get_cancel_escalation_enabled();
    uint32_t timeout_ms;
    if (escalation_enabled) {
        timeout_ms =
            static_cast<uint32_t>(
                SafetySettingsManager::instance().get_cancel_escalation_timeout_seconds()) *
            1000;
        spdlog::info("[AbortManager] Cancel escalation enabled, timeout: {}ms", timeout_ms);
    } else {
        // Escalation disabled — still create a nudge timer so user gets feedback
        timeout_ms = kCancelNudgeMs;
        spdlog::info("[AbortManager] Cancel escalation disabled, nudge timer at {}ms",
                     kCancelNudgeMs);
    }
    auto* ct = lv_timer_create(cancel_timer_cb, timeout_ms, this);
    lv_timer_set_repeat_count(ct, 1);
    cancel_timer_.reset(ct);

    // Use Moonraker RPC (printer.print.cancel) instead of raw CANCEL_PRINT gcode.
    // Klipper's pause_resume/cancel endpoint runs CANCEL_PRINT under the G-code lock,
    // so the reply waits for a macro that is still running, e.g. the print start.
    api_->job().cancel_print(
        lifetime_.bg_cb("AbortManager::cancel_ok", [this]() { on_cancel_success(); }),
        lifetime_.bg_cb(
            "AbortManager::cancel_err",
            [this](const MoonrakerError& err) {
                spdlog::warn("[AbortManager] printer.print.cancel error: {}", err.message);
                if (abort_state_ != State::SENT_CANCEL) {
                    return;
                }
                bool esc = SafetySettingsManager::instance().get_cancel_escalation_enabled();
                if (esc) {
                    on_cancel_timeout();
                } else {
                    spdlog::warn("[AbortManager] printer.print.cancel failed, escalation disabled");
                    complete_abort("Cancel command failed. Use E-Stop if print continues.");
                }
            }),
        in_print_start() ? MoonrakerJobAPI::kCancelInPrintStartTimeoutMs : kCancelTimeoutMs);
}

void AbortManager::escalate_to_estop() {
    spdlog::warn("[AbortManager] Escalating to M112 emergency stop");
    escalation_level_++;

    // Set persistent flag - will be cleared when we see klippy READY
    // This suppresses the "Printer Shutdown" dialog during recovery
    shutdown_recovery_in_progress_.store(true);

    cancel_all_timers();
    set_state(State::SENT_ESTOP);
    set_progress_message("Emergency stopping...");

    // If no API, just stay in SENT_ESTOP state
    // Tests will call on_estop_sent() via AbortManagerTestAccess to progress
    if (!api_) {
        spdlog::debug("[AbortManager] No API, waiting for test callback in SENT_ESTOP");
        return;
    }

    commands_sent_++;

    // Send M112 emergency stop
    api_->emergency_stop(
        lifetime_.bg_cb("AbortManager::estop_ok", [this]() { on_estop_sent(); }),
        // Even on error, proceed to restart (M112 may have worked)
        lifetime_.bg_cb("AbortManager::estop_err",
                        [this](const MoonrakerError& /* err */) { on_estop_sent(); }));
}

void AbortManager::send_firmware_restart() {
    spdlog::info("[AbortManager] Initiating recovery (firmware_restart + platform fallback)");
    set_state(State::SENT_RESTART);
    set_progress_message("Restarting...");

    auto* rt = lv_timer_create(restart_timer_cb, kRestartTimeoutMs, this);
    lv_timer_set_repeat_count(rt, 1);
    restart_timer_.reset(rt);

    // If no API, just stay in SENT_RESTART state
    // Tests will call on_restart_sent() via AbortManagerTestAccess to progress
    if (!api_) {
        spdlog::debug("[AbortManager] No API, waiting for test callback in SENT_RESTART");
        return;
    }

    commands_sent_++;

    // Route through PrinterRecoveryService so platforms that need more than
    // printer.firmware_restart get the right sequence. On K2 a CFS trsync
    // fault leaves the rpi-MCU bridge (klipper_mcu daemon) shut down, which
    // *traps* a plain printer.firmware_restart — only bouncing klipper_mcu
    // first via helix-recover.sh clears it. Stock Klipper / Pi hosts fall
    // through to printer.firmware_restart and behave exactly as before.
    PrinterRecoveryService recovery(api_);
    recovery.recover(
        lifetime_.bg_cb("AbortManager::restart_ok",
                        [this](RecoveryOutcome outcome) { on_restart_sent(outcome); }),
        // Even on error, proceed to wait for reconnect — Klipper may
        // still come back via natural recovery, and if it doesn't the
        // reconnect timer surfaces the recovery dialog so the user has
        // a path forward.
        lifetime_.bg_cb("AbortManager::restart_err", [this](const MoonrakerError& /* err */) {
            on_restart_sent(RecoveryOutcome::RESTART_ISSUED);
        }));
}

void AbortManager::wait_for_reconnect() {
    spdlog::info("[AbortManager] Waiting for klippy reconnection");

    // Reset flag - we need to see SHUTDOWN before accepting READY
    // This prevents the observer's initial callback (with stale READY) from completing immediately
    seen_shutdown_during_reconnect_.store(false);

    set_state(State::WAITING_RECONNECT);
    set_progress_message("Restarting...");

    // Start reconnect timeout timer (one-shot)
    auto* rt = lv_timer_create(reconnect_timer_cb, kReconnectTimeoutMs, this);
    lv_timer_set_repeat_count(rt, 1);
    reconnect_timer_.reset(rt);

    // Register observer on klippy_state subject to detect when klippy becomes ready
    if (printer_state_) {
        klippy_observer_ = helix::ui::observe<int>(
            printer_state_->network_state().get_klippy_state_subject(), this,
            [](AbortManager* self, int value) {
                self->on_klippy_state_changed(static_cast<KlippyState>(value));
            },
            printer_state_->get_subjects_lifetime(), helix::ui::Dispatch::Immediate);
        spdlog::debug("[AbortManager] Registered klippy_state observer for reconnect detection");
    }
}

void AbortManager::complete_abort(const char* message) {
    spdlog::info("[AbortManager] Abort complete: {}", message);
    cancel_all_timers();

    // Clear klippy observer since we're no longer waiting for reconnect
    klippy_observer_.reset();

    // Always clear the suppression flag at end-of-abort. Previously this was
    // only cleared by on_klippy_state_changed when Klipper transitioned
    // SHUTDOWN→READY, so a reconnect timeout (K2 with CFS trsync wedged
    // klipper_mcu — see helix-recover.sh) latched the flag forever and
    // silently suppressed every future recovery dialog.
    bool was_handling_shutdown = shutdown_recovery_in_progress_.exchange(false);

    // Set print outcome to CANCELLED for UI badge display
    // Moonraker reports "standby" after M112+restart, not "cancelled"
    lifetime_.defer("AbortManager::print_outcome", [this]() {
        if (printer_state_) {
            printer_state_->print_state().set_print_outcome(PrintOutcome::CANCELLED);
        }
    });

    {
        std::lock_guard<std::mutex> lock(message_mutex_);
        last_result_message_ = message;
    }
    set_state(State::COMPLETE);
    set_progress_message(message);

    // If we drove an M112+restart cycle but Klipper is still SHUTDOWN/ERROR
    // (recovery service couldn't bring it back, e.g. K2 rpi-MCU still stuck
    // after CFS fault), actively surface the unified recovery dialog. The
    // klippy_state observer in EmergencyStopOverlay only fires on
    // *transitions*, so if Klipper has been sitting in SHUTDOWN the whole
    // time the user would otherwise get no recovery UI at all.
    if (was_handling_shutdown && printer_state_) {
        auto ks = static_cast<KlippyState>(
            lv_subject_get_int(printer_state_->network_state().get_klippy_state_subject()));
        if (ks == KlippyState::SHUTDOWN || ks == KlippyState::ERROR) {
            spdlog::warn("[AbortManager] Klippy still {} after abort — surfacing recovery dialog",
                         ks == KlippyState::SHUTDOWN ? "SHUTDOWN" : "ERROR");
            // show_recovery_for() internally defers to the main thread,
            // so calling it directly from complete_abort (which
            // already runs on the main thread) is safe and self-deferring.
            EmergencyStopOverlay::instance().show_recovery_for(
                ks == KlippyState::SHUTDOWN ? RecoveryReason::SHUTDOWN : RecoveryReason::ERROR);
        }
    }
}

// ============================================================================
// Internal Callbacks
// ============================================================================

void AbortManager::on_heater_interrupt_success() {
    if (abort_state_ != State::TRY_HEATER_INTERRUPT) {
        return; // Stale callback
    }

    // Cancel timeout timer
    heater_interrupt_timer_.reset();

    spdlog::info("[AbortManager] HEATER_INTERRUPT supported (command succeeded)");
    heater_interrupt_support_ = HeaterInterruptSupport::SUPPORTED;

    // Proceed to PROBE_QUEUE
    set_state(State::PROBE_QUEUE);
    set_progress_message("Stopping print...");
    start_probe();
}

void AbortManager::on_heater_interrupt_error() {
    if (abort_state_ != State::TRY_HEATER_INTERRUPT) {
        return; // Stale callback
    }

    // Cancel timeout timer
    heater_interrupt_timer_.reset();

    spdlog::info("[AbortManager] HEATER_INTERRUPT unsupported (command failed)");
    heater_interrupt_support_ = HeaterInterruptSupport::UNSUPPORTED;

    // Proceed to PROBE_QUEUE
    set_state(State::PROBE_QUEUE);
    set_progress_message("Stopping print...");
    start_probe();
}

void AbortManager::on_heater_interrupt_timeout() {
    if (abort_state_ != State::TRY_HEATER_INTERRUPT) {
        return; // Stale callback
    }

    heater_interrupt_timer_.release(); // One-shot already auto-deleted by LVGL

    spdlog::warn("[AbortManager] HEATER_INTERRUPT timed out, treating as unsupported");
    heater_interrupt_support_ = HeaterInterruptSupport::UNSUPPORTED;

    // Proceed to PROBE_QUEUE
    set_state(State::PROBE_QUEUE);
    set_progress_message("Stopping print...");
    start_probe();
}

void AbortManager::on_probe_response() {
    if (abort_state_ != State::PROBE_QUEUE) {
        return; // Stale callback
    }

    // Cancel timeout timer
    probe_timer_.reset();

    spdlog::info("[AbortManager] Queue responsive, sending cancel via RPC");
    set_state(State::SENT_CANCEL);
    set_progress_message("Stopping print...");
    send_cancel_print();
}

void AbortManager::on_probe_timeout() {
    if (abort_state_ != State::PROBE_QUEUE) {
        return; // Stale callback
    }

    probe_timer_.release(); // One-shot already auto-deleted by LVGL

    bool escalation_enabled = SafetySettingsManager::instance().get_cancel_escalation_enabled();
    if (escalation_enabled) {
        spdlog::warn("[AbortManager] Queue blocked (M115 timed out), escalating to ESTOP");
        escalate_to_estop();
    } else {
        spdlog::warn("[AbortManager] Queue blocked (M115 timed out), escalation disabled — "
                     "sending cancel via RPC anyway");
        set_state(State::SENT_CANCEL);
        set_progress_message("Stopping print...");
        send_cancel_print();
    }
}

void AbortManager::on_cancel_success() {
    if (abort_state_ != State::SENT_CANCEL) {
        return; // Stale callback
    }

    // Cancel timeout timer
    cancel_timer_.reset();

    // Note: cancel_state_observer_ is cleaned up by complete_abort() → cancel_all_timers()

    spdlog::info("[AbortManager] printer.print.cancel succeeded");
    complete_abort("Print canceled");
}

void AbortManager::on_cancel_timeout() {
    if (abort_state_ != State::SENT_CANCEL) {
        return; // Stale callback
    }

    cancel_timer_.release(); // One-shot already auto-deleted by LVGL

    bool escalation_enabled = SafetySettingsManager::instance().get_cancel_escalation_enabled();
    if (escalation_enabled) {
        // Note: cancel_state_observer_ is cleaned up by escalate_to_estop() → cancel_all_timers()
        spdlog::warn("[AbortManager] printer.print.cancel timed out, escalating to ESTOP");
        escalate_to_estop();
    } else {
        spdlog::info("[AbortManager] Cancel taking a while, escalation disabled — showing nudge");
        set_progress_message(in_print_start() ? "Cancels when the print start macro ends.\n"
                                                "Use E-Stop to stop immediately."
                                              : "Canceling is taking a while.\n"
                                                "Use E-Stop to stop immediately.");
    }
}

void AbortManager::on_estop_sent() {
    if (abort_state_ != State::SENT_ESTOP) {
        return; // Stale callback
    }

    spdlog::info("[AbortManager] M112 sent, sending FIRMWARE_RESTART");
    send_firmware_restart();
}

void AbortManager::on_restart_sent(RecoveryOutcome outcome) {
    if (abort_state_ != State::SENT_RESTART) {
        return; // Stale callback
    }
    restart_timer_.reset();

    // A verified READY may already have reached the klippy subject, so
    // wait_for_reconnect()'s SHUTDOWN-then-READY edge would never come.
    if (outcome == RecoveryOutcome::KLIPPY_READY) {
        shutdown_recovery_in_progress_.store(false);
        spdlog::info("[AbortManager] Recovery verified Klippy ready, abort complete");
        complete_abort("Print aborted. Home before resuming.");
        return;
    }

    spdlog::info("[AbortManager] FIRMWARE_RESTART sent, waiting for reconnect");
    wait_for_reconnect();
}

void AbortManager::on_klippy_state_changed(KlippyState klippy_state) {
    if (abort_state_ != State::WAITING_RECONNECT) {
        return; // Not waiting for reconnect
    }

    // Track when we've seen SHUTDOWN - this prevents completing immediately
    // when the observer fires with a stale READY value on registration
    if (klippy_state == KlippyState::SHUTDOWN) {
        spdlog::debug("[AbortManager] Observed SHUTDOWN state during reconnect wait");
        seen_shutdown_during_reconnect_.store(true);
        return;
    }

    if (klippy_state == KlippyState::READY) {
        // Only complete if we've actually seen SHUTDOWN first
        // (prevents completing from observer's initial callback with stale READY)
        if (!seen_shutdown_during_reconnect_.load()) {
            spdlog::debug(
                "[AbortManager] Ignoring READY - haven't seen SHUTDOWN yet (stale value)");
            return;
        }

        // Cancel reconnect timer
        reconnect_timer_.reset();

        // Clear the persistent shutdown recovery flag - we've seen READY after SHUTDOWN
        shutdown_recovery_in_progress_.store(false);
        spdlog::debug("[AbortManager] Cleared shutdown_recovery_in_progress flag");

        spdlog::info("[AbortManager] Klippy READY after SHUTDOWN, abort complete");
        complete_abort("Print aborted. Home before resuming.");
    }
    // For other states (STARTUP, ERROR), continue waiting
}

void AbortManager::on_print_state_during_cancel(PrintJobState state) {
    if (abort_state_ != State::SENT_CANCEL) {
        return; // Not in cancel phase, ignore
    }

    // Terminal states indicate the print has ended — cancel worked
    switch (state) {
    // RAW_PRINT_STATE_OK: every arm below asks what the PRINTER reported after a
    // cancel. Preparing is not a state CANCEL_PRINT can produce.
    case PrintJobState::STANDBY:
    case PrintJobState::CANCELLED:
    case PrintJobState::COMPLETE:
    case PrintJobState::ERROR:
        spdlog::info("[AbortManager] Print state {} during cancel — completing abort",
                     print_job_state_to_string(state));

        // complete_abort() → cancel_all_timers() handles timer + observer cleanup
        complete_abort("Print canceled");
        break;

    // RAW_PRINT_STATE_OK: still-running arms of the cancel wait; see above.
    case PrintJobState::PRINTING:
    case PrintJobState::PAUSED:
        // RAW_PRINT_STATE_OK: waiting for the PRINTER to leave a running state
        // after a cancel. Preparing is not something CANCEL_PRINT produces.
        // Non-terminal — cancel macro is still running, keep waiting
        spdlog::debug("[AbortManager] Print state {} during cancel — still waiting",
                      print_job_state_to_string(state));
        break;
    }
}

// ============================================================================
// Helper Methods
// ============================================================================

void AbortManager::set_state(State new_state) {
    State old_state = abort_state_.exchange(new_state);
    spdlog::debug("[AbortManager] State: {} -> {}", static_cast<int>(old_state),
                  static_cast<int>(new_state));

    // Update subject for UI binding
    if (subjects_initialized_) {
        lv_subject_set_int(&abort_state_subject_, static_cast<int>(new_state));
        update_visibility();
    }
}

void AbortManager::set_progress_message(const char* message) {
    std::strncpy(progress_message_buf_, message, sizeof(progress_message_buf_) - 1);
    progress_message_buf_[sizeof(progress_message_buf_) - 1] = '\0';

    if (subjects_initialized_) {
        lv_subject_copy_string(&progress_message_subject_, progress_message_buf_);
    }
}

void AbortManager::cancel_all_timers() {
    heater_interrupt_timer_.reset();
    probe_timer_.reset();
    cancel_timer_.reset();
    reconnect_timer_.reset();
    restart_timer_.reset();

    // Also clean up cancel state observer (may be active during SENT_CANCEL)
    cancel_state_observer_.reset();
}

void AbortManager::create_modal() {
    if (backdrop_) {
        spdlog::warn("[AbortManager] Modal already exists - skipping creation");
        return;
    }

    lv_display_t* disp = lv_display_get_default();
    if (!disp || !lv_display_get_driver_data(disp)) {
        spdlog::debug("[AbortManager] No display driver data — skipping modal creation");
        return;
    }

    // Create fullscreen backdrop on lv_layer_top() so it survives screen changes
    // (Same pattern as Modal::show() but targeting lv_layer_top() instead of lv_screen_active())
    // Opacity 200 matches modal_backdrop_opacity in globals.xml
    backdrop_ = helix::ui::create_fullscreen_backdrop(lv_layer_top(), 200);
    if (!backdrop_) {
        spdlog::error("[AbortManager] Failed to create backdrop on lv_layer_top()");
        return;
    }

    // Create XML dialog component inside backdrop
    lv_obj_t* dialog =
        static_cast<lv_obj_t*>(lv_xml_create(backdrop_, "abort_progress_modal", nullptr));
    if (!dialog) {
        spdlog::error("[AbortManager] Failed to create abort_progress_modal");
        lv_obj_del(backdrop_);
        backdrop_ = nullptr;
        return;
    }

    // Start hidden — update_visibility() will show when abort begins
    lv_obj_add_flag(backdrop_, LV_OBJ_FLAG_HIDDEN);
    spdlog::debug("[AbortManager] Modal created on lv_layer_top() (hidden)");
}

void AbortManager::update_visibility() {
    // Modal is visible when state is not IDLE and not COMPLETE
    State current = abort_state_.load();
    bool visible = (current != State::IDLE && current != State::COMPLETE);

    // Lazily build the modal the first time it needs to become visible. This
    // defers all backdrop/XML/GPU-blur work (init_gpu_blur EGL/Mali init) to the
    // first real abort — main thread, real on-screen content, GPU warmed —
    // instead of cold startup where the driver can hard-fault. update_visibility
    // runs on the main/LVGL thread, so create_modal() here is thread-safe.
    if (visible && !backdrop_) {
        create_modal();
    }

    // create_modal() legitimately no-ops when there's no display driver data yet.
    if (!backdrop_) {
        return;
    }

    if (visible) {
        lv_obj_remove_flag(backdrop_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(backdrop_, LV_OBJ_FLAG_HIDDEN);
    }
    spdlog::debug("[AbortManager] Visibility updated: {}", visible ? "visible" : "hidden");
}

// ============================================================================
// Static Timer Callbacks
// ============================================================================

void AbortManager::heater_interrupt_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<AbortManager*>(lv_timer_get_user_data(timer));
    if (self) {
        self->heater_interrupt_timer_.release(); // One-shot auto-deleted by LVGL
        self->on_heater_interrupt_timeout();
    }
}

void AbortManager::probe_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<AbortManager*>(lv_timer_get_user_data(timer));
    if (self) {
        self->probe_timer_.release(); // One-shot auto-deleted by LVGL
        self->on_probe_timeout();
    }
}

void AbortManager::cancel_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<AbortManager*>(lv_timer_get_user_data(timer));
    if (self) {
        self->cancel_timer_.release(); // One-shot auto-deleted by LVGL
        self->on_cancel_timeout();
    }
}

static_assert(AbortManager::kRestartTimeoutMs >
                  RecoveryTiming{}.chain_deadline_ms + RecoveryTiming{}.script_timeout_ms +
                      RecoveryTiming{}.poll_interval_ms +
                      MoonrakerRequestTracker::kDefaultRequestTimeoutMs,
              "the restart backstop must outlast the recovery chain's worst case");

void AbortManager::restart_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<AbortManager*>(lv_timer_get_user_data(timer));
    if (self) {
        self->restart_timer_.release(); // One-shot auto-deleted by LVGL
        spdlog::warn("[AbortManager] Recovery never reported back after {}ms", kRestartTimeoutMs);
        self->complete_abort("Abort complete (restart timeout). Check printer status.");
    }
}

void AbortManager::reconnect_timer_cb(lv_timer_t* timer) {
    auto* self = static_cast<AbortManager*>(lv_timer_get_user_data(timer));
    if (self) {
        self->reconnect_timer_.release(); // One-shot auto-deleted by LVGL
        // Timeout without reconnect - still complete (with warning message)
        self->complete_abort("Abort complete (reconnect timeout). Check printer status.");
    }
}

} // namespace helix
