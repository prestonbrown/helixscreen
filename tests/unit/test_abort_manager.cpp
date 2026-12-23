// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_abort_manager.cpp
 * @brief Unit tests for AbortManager - Smart print cancellation with progressive escalation
 *
 * The state machine tries softer abort methods before resorting to M112:
 *
 * 1. TRY_HEATER_INTERRUPT - Probe for Kalico, try soft interrupt (1s timeout)
 * 2. PROBE_QUEUE - Send M115 to test if queue is responsive (2s timeout)
 * 3. SENT_CANCEL - Queue responsive, send printer.print.cancel RPC (configurable timeout)
 * 4. SENT_ESTOP - Queue blocked or cancel failed, send M112
 * 5. SENT_RESTART - Send FIRMWARE_RESTART after M112
 * 6. WAITING_RECONNECT - Wait for klippy_state == READY (15s timeout)
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/abort_manager_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scripted_recovery_api.h"
#include "../ui_test_utils.h"
#include "abort_manager.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "safety_settings_manager.h"
#include "scope_exit.h"
#include "settings_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

/// Resets the AbortManager singleton around each case. Escalation is on, though
/// the shipped default is off.
class AbortManagerTestFixture : public LVGLTestFixture {
  public:
    AbortManagerTestFixture() : LVGLTestFixture() {
        AbortManagerTestAccess::reset(AbortManager::instance());

        // Subjects must be initialized before setters (they write to lv_subject_t)
        SafetySettingsManager::instance().init_subjects();
        SafetySettingsManager::instance().set_cancel_escalation_enabled(true);
    }

    ~AbortManagerTestFixture() override {
        // Deinit subjects before LVGL teardown to avoid dangling pointers
        AbortManager::instance().deinit_subjects();
        SafetySettingsManager::instance().deinit_subjects();
        AbortManagerTestAccess::reset(AbortManager::instance());
    }
};

namespace {

/// Keeps execute_gcode's callbacks instead of answering, so a test can deliver a
/// reply after the manager has moved on.
class HeldReplyApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;

    void execute_gcode(const std::string& gcode, SuccessCallback on_success, ErrorCallback on_error,
                       uint32_t /*timeout_ms*/ = 0, bool /*silent*/ = false,
                       SuccessCallback /*on_queued*/ = nullptr,
                       bool /*caller_surfaces_errors*/ = true,
                       bool /*bypass_busy_gate*/ = false) override {
        sent.push_back(gcode);
        held.push_back(std::move(on_success));
        errors.push_back(std::move(on_error));
    }

    std::vector<std::string> sent;
    std::vector<SuccessCallback> held;
    std::vector<ErrorCallback> errors;
};

/// Records the timeout each cancel asks for and never answers it.
struct HeldCancelJobAPI : public MoonrakerJobAPI {
    using MoonrakerJobAPI::MoonrakerJobAPI;

    void cancel_print(SuccessCallback, ErrorCallback, uint32_t timeout_ms = 0) override {
        timeouts.push_back(timeout_ms);
    }

    std::vector<uint32_t> timeouts;
};

class HeldCancelApi : public MoonrakerAPIMock {
  public:
    HeldCancelApi(MoonrakerClient& client, PrinterState& state)
        : MoonrakerAPIMock(client, state), jobs(client) {}

    MoonrakerJobAPI& job() override {
        return jobs;
    }

    HeldCancelJobAPI jobs;
};

/// A PrinterState mid-print, so entering SENT_CANCEL does not end the abort.
void set_print_state(PrinterState& state, PrintJobState job) {
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(), static_cast<int>(job));
}

PrintOutcome print_outcome(PrinterState& state) {
    helix::ui::UpdateQueue::instance().drain();
    return static_cast<PrintOutcome>(
        lv_subject_get_int(state.print_state().get_print_outcome_subject()));
}

} // namespace

// A reply still in flight when a sequence ends belongs to that sequence;
// delivering it must not advance the next one.
TEST_CASE_METHOD(AbortManagerTestFixture, "AbortManager: reply to an earlier sequence is dropped",
                 "[abort][lifetime]") {
    PrinterState state;
    state.init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    HeldReplyApi api(client, state);

    AbortManager::instance().init(&api, nullptr);
    AbortManager::instance().start_abort();
    REQUIRE(AbortManager::instance().get_state() == AbortManager::State::PROBE_QUEUE);
    REQUIRE(api.held.size() == 1);

    // The first sequence ends, its M115 still unanswered, and a second starts.
    AbortManagerTestAccess::on_reconnect_timeout(AbortManager::instance());
    REQUIRE(AbortManager::instance().get_state() == AbortManager::State::COMPLETE);
    AbortManager::instance().start_abort();
    REQUIRE(AbortManager::instance().get_state() == AbortManager::State::PROBE_QUEUE);
    REQUIRE(api.held.size() == 2);

    api.held[0]();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(AbortManager::instance().get_state() == AbortManager::State::PROBE_QUEUE);

    // The current sequence's own reply still advances it.
    api.held[1]();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(AbortManager::instance().get_state() != AbortManager::State::PROBE_QUEUE);
}

// A cancel that interrupts a heater wait makes the firmware answer "Command
// interrupted"; the console router asks this whether that answer is ours.
TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: only an abort that sent HEATER_INTERRUPT owns its interruption",
                 "[abort][2249]") {
    PrinterState state;
    state.init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    HeldReplyApi api(client, state);
    AbortManager::instance().init(&api, nullptr);
    auto& m = AbortManager::instance();
    REQUIRE_FALSE(m.interrupted_a_command());

    AbortManagerTestAccess::set_heater_interrupt_support(
        m, AbortManager::HeaterInterruptSupport::SUPPORTED);
    m.start_abort();
    REQUIRE(m.get_state() == AbortManager::State::TRY_HEATER_INTERRUPT);
    CHECK(m.interrupted_a_command());

    // A cancel still running past the window keeps owning its answer.
    AbortManagerTestAccess::mark_heater_interrupt_sent(m,
                                                       AbortManager::kInterruptEchoWindowMs + 1000);
    CHECK(m.interrupted_a_command());
    AbortManagerTestAccess::mark_heater_interrupt_sent(m);

    // The answer can reach the console after the abort has finished.
    AbortManagerTestAccess::on_reconnect_timeout(m);
    REQUIRE(m.get_state() == AbortManager::State::COMPLETE);
    CHECK(m.interrupted_a_command());

    AbortManagerTestAccess::mark_heater_interrupt_sent(m,
                                                       AbortManager::kInterruptEchoWindowMs + 1000);
    CHECK_FALSE(m.interrupted_a_command());

    // A later abort that sends no HEATER_INTERRUPT forgets an earlier one, however recent.
    AbortManagerTestAccess::mark_heater_interrupt_sent(m);
    AbortManagerTestAccess::set_heater_interrupt_support(
        m, AbortManager::HeaterInterruptSupport::UNSUPPORTED);
    m.start_abort();
    REQUIRE(m.get_state() == AbortManager::State::PROBE_QUEUE);
    CHECK_FALSE(m.interrupted_a_command());
}

// init_subjects() must NOT eagerly build the abort backdrop. Building it runs
// create_blurred_backdrop -> init_gpu_blur (EGL/Mali init), which hard-faults
// inside the driver on some GPUs at cold startup. Deferring it to the first real
// abort avoids that; this guards against the eager create_modal() call returning.
TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: init_subjects does not eagerly build modal", "[abort][lazy]") {
    AbortManager& m = AbortManager::instance();
    m.deinit_subjects(); // start from a known un-initialized state
    m.init_subjects();

    REQUIRE(AbortManagerTestAccess::backdrop(m) == nullptr);
}

TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: printer.info and the reply decide HEATER_INTERRUPT support",
                 "[abort][kalico]") {
    using Support = AbortManager::HeaterInterruptSupport;
    enum class Reply { NotAsked, Ok, Error, Timeout };
    struct Row {
        const char* name;
        bool reports_kalico;
        Reply reply;
        Support expected;
    };
    const Row rows[] = {
        {"printer.info reports no support", false, Reply::NotAsked, Support::UNSUPPORTED},
        {"accepted", true, Reply::Ok, Support::SUPPORTED},
        {"rejected", true, Reply::Error, Support::UNSUPPORTED},
        {"unanswered", true, Reply::Timeout, Support::UNSUPPORTED},
    };
    auto& m = AbortManager::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        AbortManagerTestAccess::reset(m);
        PrinterState state;
        state.init_subjects(false);
        helix::PrinterDiscovery hw;
        hw.set_is_kalico(row.reports_kalico);
        state.set_hardware(hw);
        MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
        HeldReplyApi api(client, state);
        m.init(&api, &state);
        helix::ScopeExit reset_manager([&m] { AbortManagerTestAccess::reset(m); });

        m.start_abort();
        if (row.reply != Reply::NotAsked) {
            REQUIRE(m.get_state() == AbortManager::State::TRY_HEATER_INTERRUPT);
            REQUIRE(api.sent == std::vector<std::string>{"HEATER_INTERRUPT"});
            if (row.reply == Reply::Ok) {
                api.held[0]();
            } else if (row.reply == Reply::Error) {
                api.errors[0](MoonrakerError{});
            } else {
                AbortManagerTestAccess::on_heater_interrupt_timeout(m);
            }
            helix::ui::UpdateQueue::instance().drain();
        }
        CHECK(m.get_heater_interrupt_support() == row.expected);
        CHECK(m.get_state() == AbortManager::State::PROBE_QUEUE);
        REQUIRE_FALSE(api.sent.empty());
        CHECK(api.sent.back() == "M115");

        // The answer is kept for the next abort.
        AbortManagerTestAccess::reset_state(m);
        m.start_abort();
        CHECK(m.get_state() == (row.expected == Support::SUPPORTED
                                    ? AbortManager::State::TRY_HEATER_INTERRUPT
                                    : AbortManager::State::PROBE_QUEUE));
    }
}

TEST_CASE_METHOD(AbortManagerTestFixture, "AbortManager: a soft cancel from tap to CANCELLED",
                 "[abort][cancel]") {
    auto& m = AbortManager::instance();
    for (bool escalation : {true, false}) {
        CAPTURE(escalation);
        AbortManagerTestAccess::reset(m);
        SafetySettingsManager::instance().set_cancel_escalation_enabled(escalation);
        PrinterState state;
        state.init_subjects(false);
        set_print_state(state, PrintJobState::PRINTING);
        m.init_subjects();
        m.init(nullptr, &state);
        helix::ScopeExit reset_manager([&m] { AbortManagerTestAccess::reset(m); });

        // The modal's label redraws only on a notification of the subject.
        int notes = 0;
        ObserverGuard guard = helix::ui::observe<const char*>(
            m.get_progress_message_subject(), &notes, [](int* n, const char*) { ++*n; },
            subject_never_freed(), helix::ui::Dispatch::Immediate);
        notes = 0;

        m.start_abort();
        REQUIRE(m.get_state() == AbortManager::State::PROBE_QUEUE);
        CHECK(notes > 0);
        CHECK_FALSE(m.get_progress_message().empty());
        m.start_abort(); // a second tap is ignored
        CHECK(m.get_state() == AbortManager::State::PROBE_QUEUE);

        AbortManagerTestAccess::on_probe_response(m);
        REQUIRE(m.get_state() == AbortManager::State::SENT_CANCEL);
        CHECK_FALSE(m.is_handling_shutdown());
        CHECK(print_outcome(state) == PrintOutcome::NONE);

        AbortManagerTestAccess::on_cancel_success(m);
        REQUIRE(m.get_state() == AbortManager::State::COMPLETE);
        CHECK_FALSE(m.is_aborting());
        CHECK_FALSE(m.is_handling_shutdown());
        CHECK(m.escalation_level() == 0);
        CHECK(m.last_result_message() == "Print canceled");
        CHECK(print_outcome(state) == PrintOutcome::CANCELLED);

        // Late replies are ignored.
        AbortManagerTestAccess::on_probe_response(m);
        AbortManagerTestAccess::on_cancel_success(m);
        AbortManagerTestAccess::on_klippy_ready(m);
        AbortManagerTestAccess::on_print_state_during_cancel(m, PrintJobState::STANDBY);
        CHECK(m.get_state() == AbortManager::State::COMPLETE);
    }
}

// Klipper holds a cancel until the print start macro ends, which can take longer
// than the normal limit; any other cancel keeps that limit.
TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: only a cancel during the print start waits longer",
                 "[abort][cancel][timeout][print_start]") {
    SafetySettingsManager::instance().set_cancel_escalation_enabled(false);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    HeldCancelApi api(client, state);
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    helix::ui::UpdateQueue::instance().drain();

    auto& m = AbortManager::instance();
    m.init_subjects();
    m.init(&api, &state);
    // The manager outlives this test's api and state, so it is reset on every exit path.
    helix::ScopeExit reset_manager([&m] { AbortManagerTestAccess::reset(m); });

    SECTION("during the print start") {
        state.print_state().set_print_start_state(PrintStartPhase::BED_MESH, "Meshing", 40);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(state.print_state().is_in_print_start());

        m.start_abort(AbortManager::Entry::Cancel);
        REQUIRE(m.get_state() == AbortManager::State::SENT_CANCEL);
        CHECK(api.jobs.timeouts ==
              std::vector<uint32_t>{AbortManager::kCancelInPrintStartTimeoutMs});

        AbortManagerTestAccess::on_cancel_timeout(m);
        CHECK(m.get_state() == AbortManager::State::SENT_CANCEL);
        CHECK(m.get_progress_message().find("print start macro") != std::string::npos);
    }

    SECTION("later in the print") {
        REQUIRE_FALSE(state.print_state().is_in_print_start());

        m.start_abort(AbortManager::Entry::Cancel);
        REQUIRE(m.get_state() == AbortManager::State::SENT_CANCEL);
        CHECK(api.jobs.timeouts == std::vector<uint32_t>{AbortManager::kCancelTimeoutMs});

        AbortManagerTestAccess::on_cancel_timeout(m);
        CHECK(m.get_progress_message().find("taking a while") != std::string::npos);
    }
}

// The 5 min default must survive callers that pass no timeout.
TEST_CASE_METHOD(AbortManagerTestFixture, "MoonrakerJobAPI: cancel_print timeout default",
                 "[abort][cancel][timeout]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerJobAPI jobs(client);

    jobs.cancel_print([]() {}, [](const MoonrakerError&) {});
    CHECK(client.last_send_timeout_ms() == MoonrakerJobAPI::kCancelTimeoutMs);
    jobs.cancel_print([]() {}, [](const MoonrakerError&) {},
                      MoonrakerJobAPI::kCancelInPrintStartTimeoutMs);
    CHECK(client.last_send_timeout_ms() == MoonrakerJobAPI::kCancelInPrintStartTimeoutMs);
}

TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: the print state ends a sent cancel only when the job is over",
                 "[abort][cancel][state_observer]") {
    struct Row {
        const char* name;
        PrintJobState on_entry;
        PrintJobState next;
        bool ends;
    };
    const Row rows[] = {
        {"printing then paused", PrintJobState::PRINTING, PrintJobState::PAUSED, false},
        {"paused then printing", PrintJobState::PAUSED, PrintJobState::PRINTING, false},
        {"printing then standby", PrintJobState::PRINTING, PrintJobState::STANDBY, true},
        {"paused then canceled", PrintJobState::PAUSED, PrintJobState::CANCELLED, true},
        {"over before the cancel was sent", PrintJobState::STANDBY, PrintJobState::STANDBY, true},
    };
    auto& m = AbortManager::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        AbortManagerTestAccess::reset(m);
        PrinterState state;
        state.init_subjects(false);
        set_print_state(state, row.on_entry);
        m.init(nullptr, &state);
        helix::ScopeExit reset_manager([&m] { AbortManagerTestAccess::reset(m); });

        m.start_abort();
        AbortManagerTestAccess::on_probe_response(m);
        set_print_state(state, row.next);

        CHECK(m.get_state() ==
              (row.ends ? AbortManager::State::COMPLETE : AbortManager::State::SENT_CANCEL));
        CHECK(m.escalation_level() == 0);
    }
}

// Every way an escalated abort ends clears the shutdown-recovery flag, which
// otherwise suppresses every later recovery dialog.
TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: an escalated abort runs M112 and a restart to one of its ends",
                 "[abort][escalation][shutdown_recovery]") {
    enum class Cause { ProbeBlocked, CancelTimedOut, CancelErrored };
    enum class End { ReadyAfterShutdown, VerifiedReady, ReconnectTimeout };
    struct Row {
        const char* name;
        Cause cause;
        End end;
        const char* message;
    };
    const Row rows[] = {
        {"blocked queue, Klippy comes back", Cause::ProbeBlocked, End::ReadyAfterShutdown,
         "Print aborted. Home before resuming."},
        {"cancel timed out, recovery verified ready", Cause::CancelTimedOut, End::VerifiedReady,
         "Print aborted. Home before resuming."},
        {"cancel errored, Klippy never returns", Cause::CancelErrored, End::ReconnectTimeout,
         "Abort complete (reconnect timeout). Check printer status."},
    };
    auto& m = AbortManager::instance();
    SafetySettingsManager::instance().set_cancel_escalation_timeout_seconds(60);
    for (const Row& row : rows) {
        INFO(row.name);
        AbortManagerTestAccess::reset(m);
        PrinterState state;
        state.init_subjects(false);
        set_print_state(state, PrintJobState::PRINTING);
        // A printing printer's Klippy is ready; a fresh PrinterState reads SHUTDOWN.
        lv_subject_set_int(state.network_state().get_klippy_state_subject(),
                           static_cast<int>(KlippyState::READY));
        m.init(nullptr, &state);
        m.init_subjects();
        helix::ScopeExit reset_manager([&m] { AbortManagerTestAccess::reset(m); });

        m.start_abort();
        if (row.cause == Cause::ProbeBlocked) {
            AbortManagerTestAccess::on_probe_timeout(m);
        } else {
            AbortManagerTestAccess::on_probe_response(m);
            REQUIRE(m.get_state() == AbortManager::State::SENT_CANCEL);
            if (row.cause == Cause::CancelTimedOut) {
                AbortManagerTestAccess::on_cancel_timeout(m);
            } else {
                AbortManagerTestAccess::on_api_error(m, "WebSocket closed");
            }
        }
        REQUIRE(m.get_state() == AbortManager::State::SENT_ESTOP);
        CHECK(m.escalation_level() > 0);
        CHECK(m.is_handling_shutdown());
        // The cancel's print-state watch no longer ends the abort.
        set_print_state(state, PrintJobState::STANDBY);
        CHECK(m.get_state() == AbortManager::State::SENT_ESTOP);

        AbortManagerTestAccess::on_estop_sent(m);
        REQUIRE(m.get_state() == AbortManager::State::SENT_RESTART);

        if (row.end == End::VerifiedReady) {
            // The READY the recovery service saw is already in the klippy
            // subject, so no SHUTDOWN-then-READY edge follows.
            AbortManagerTestAccess::on_restart_sent(m, RecoveryOutcome::KLIPPY_READY);
        } else {
            AbortManagerTestAccess::on_restart_sent(m, RecoveryOutcome::RESTART_ISSUED);
            REQUIRE(m.get_state() == AbortManager::State::WAITING_RECONNECT);
            CHECK(m.is_handling_shutdown());
            // Neither a READY left over from before the M112 nor STARTUP ends it.
            AbortManagerTestAccess::on_klippy_ready(m);
            AbortManagerTestAccess::on_klippy_state_change(m, KlippyState::STARTUP);
            REQUIRE(m.get_state() == AbortManager::State::WAITING_RECONNECT);
            if (row.end == End::ReconnectTimeout) {
                AbortManagerTestAccess::on_reconnect_timeout(m);
            } else {
                // Through the printer's own subject, which the manager watches
                lv_subject_t* klippy = state.network_state().get_klippy_state_subject();
                lv_subject_set_int(klippy, static_cast<int>(KlippyState::SHUTDOWN));
                REQUIRE(m.get_state() == AbortManager::State::WAITING_RECONNECT);
                lv_subject_set_int(klippy, static_cast<int>(KlippyState::READY));
            }
        }

        REQUIRE(m.get_state() == AbortManager::State::COMPLETE);
        CHECK(lv_subject_get_int(m.get_abort_state_subject()) ==
              static_cast<int>(AbortManager::State::COMPLETE));
        // A recovery that reported leaves no restart backstop running
        CHECK(AbortManagerTestAccess::restart_timer(m) == nullptr);
        CHECK_FALSE(m.is_aborting());
        CHECK_FALSE(m.is_handling_shutdown());
        CHECK(m.last_result_message() == row.message);
        CHECK(print_outcome(state) == PrintOutcome::CANCELLED);
    }
}

TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: the recovery service's verified ready reaches the abort",
                 "[abort][shutdown_recovery]") {
    get_printer_state().init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    ScriptedRecoveryApi api(client, get_printer_state());
    api.statuses = {{"ready", "Printer is ready"}};
    AbortManager::instance().init(&api, nullptr);

    AbortManagerTestAccess::send_firmware_restart(AbortManager::instance());
    REQUIRE(AbortManager::instance().get_state() == AbortManager::State::SENT_RESTART);

    REQUIRE(advance_until(
        []() { return AbortManager::instance().get_state() != AbortManager::State::SENT_RESTART; },
        10000, 20));
    REQUIRE(api.firmware_restarts == 1);
    REQUIRE(AbortManager::instance().get_state() == AbortManager::State::COMPLETE);
    REQUIRE(AbortManager::instance().last_result_message() ==
            "Print aborted. Home before resuming.");
}

TEST_CASE_METHOD(AbortManagerTestFixture,
                 "AbortManager: the restart backstop ends only a recovery that never reports",
                 "[abort][shutdown_recovery][timeout]") {
    auto& m = AbortManager::instance();
    for (bool ends_first : {false, true}) {
        CAPTURE(ends_first);
        AbortManagerTestAccess::reset(m);
        m.start_abort();
        AbortManagerTestAccess::on_probe_timeout(m);
        AbortManagerTestAccess::on_estop_sent(m);
        REQUIRE(m.get_state() == AbortManager::State::SENT_RESTART);
        lv_timer_t* timer = AbortManagerTestAccess::restart_timer(m);
        REQUIRE(timer != nullptr);
        lv_timer_set_period(timer, 10);

        if (ends_first) {
            AbortManagerTestAccess::on_reconnect_timeout(m);
        }
        const std::string message = m.last_result_message();
        process_lvgl(50);

        REQUIRE(m.get_state() == AbortManager::State::COMPLETE);
        CHECK_FALSE(m.is_handling_shutdown());
        if (ends_first) {
            CHECK(m.last_result_message() == message);
        } else {
            CHECK(m.last_result_message().find("Check printer status") != std::string::npos);
        }
    }
}
