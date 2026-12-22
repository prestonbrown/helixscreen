// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_pre_start_timeout_gate.cpp
 * @brief The pre-start RPC timeout must not fail a print the printer is still executing.
 *
 * execute_gcode blocks until the macro finishes. A long pre-start macro
 * (Creality's BED_MESH_CALIBRATE_START_PRINT chain: home, wipe, soak, mesh —
 * ~10-19 min measured on a K2 Plus) can outlive the RPC ceiling even at
 * kPreStartMacroTimeoutMs. When that happens and Klipper still reports
 * idle_timeout "Printing", the app must wait for the busy->idle edge and start
 * the print then, not abort with "Pre-print command failed" while the printer
 * is mid-mesh.
 */

#include "ui_print_preparation_manager.h"
#include "ui_test_utils.h"
#include "ui_update_queue.h"

#include "../test_helpers/print_preparation_manager_test_access.h"
#include "app_globals.h"
#include "lvgl_test_fixture.h"
#include "macro_param_cache.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "moonraker_job_api.h"
#include "moonraker_request_tracker.h"
#include "moonraker_timelapse_api.h"
#include "pre_start_exclude.h"
#include "print_job_ref.h"
#include "printer_state.h"
#include "test_helpers/printer_state_test_access.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

/// Records start_print calls and succeeds synchronously — the wait gate's
/// continuation must reach job().start_print exactly once, with the job file.
struct RecordingJobAPI : public MoonrakerJobAPI {
    explicit RecordingJobAPI(helix::IMoonrakerClient& client) : MoonrakerJobAPI(client) {}

    int start_print_calls = 0;
    std::string last_filename;
    helix::PrintStartParams last_params;
    /// Answer start_print with this instead of success.
    std::optional<MoonrakerError> fail_with;

    void start_print(const std::string& filename, IMoonrakerAPI::SuccessCallback on_success,
                     IMoonrakerAPI::ErrorCallback on_error,
                     const helix::PrintStartParams& extra_params = {}) override {
        ++start_print_calls;
        last_filename = filename;
        last_params = extra_params;
        if (fail_with) {
            if (on_error)
                on_error(*fail_with);
            return;
        }
        if (on_success)
            on_success();
    }
};

/// Accepts every write, so a start reaches the timelapse option's success path.
struct AcceptingTimelapseAPI : public MoonrakerTimelapseAPI {
    using MoonrakerTimelapseAPI::MoonrakerTimelapseAPI;
    void set_timelapse_enabled(bool, SuccessCallback on_success, ErrorCallback) override {
        on_success();
    }
};

/// Intercepts the pre-start block so the test controls when the RPC answers
/// (or times out). Everything else behaves like the stock mock API.
struct PreStartGateAPI : public MoonrakerAPIMock {
    PreStartGateAPI(helix::MoonrakerClient& client, helix::PrinterState& state,
                    RecordingJobAPI& jobs)
        : MoonrakerAPIMock(client, state), jobs_(jobs), timelapse_(client, "") {}

    void execute_gcode(const std::string& gcode, IMoonrakerAPI::SuccessCallback on_success,
                       IMoonrakerAPI::ErrorCallback on_error, uint32_t timeout_ms = 0,
                       bool /*silent*/ = false, IMoonrakerAPI::SuccessCallback = nullptr,
                       bool /*caller_surfaces_errors*/ = true,
                       bool /*bypass_busy_gate*/ = false) override {
        captured_gcode = gcode;
        captured_success = std::move(on_success);
        captured_error = std::move(on_error);
        captured_timeout = timeout_ms;
    }

    MoonrakerJobAPI& job() override {
        return jobs_;
    }

    MoonrakerTimelapseAPI& timelapse() override {
        return timelapse_;
    }

    RecordingJobAPI& jobs_;
    AcceptingTimelapseAPI timelapse_;
    std::string captured_gcode;
    IMoonrakerAPI::SuccessCallback captured_success;
    IMoonrakerAPI::ErrorCallback captured_error;
    uint32_t captured_timeout = 0;
};

} // namespace

class PreStartGateFixture : public LVGLTestFixture {
  public:
    PreStartGateFixture()
        : mock_client(MoonrakerClientMock::PrinterType::VORON_24), jobs(mock_client) {
        state.init_subjects(false);
        state.set_printer_type_sync("Creality K2 Plus");
        nlohmann::json config = nlohmann::json::object();
        config["gcode_macro BED_MESH_CALIBRATE_START_PRINT"] = {{"gcode", "G28"}};
        helix::MacroParamCache::instance().populate_from_configfile(config, {});
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<PreStartGateAPI>(mock_client, state, jobs);

        manager.set_dependencies(api.get(), &state);
        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 1 : -1; });
    }

    ~PreStartGateFixture() override {
        helix::MacroParamCache::instance().clear();
        helix::ui::UpdateQueue::instance().drain();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(60);
        helix::ui::UpdateQueue::instance().drain();
    }

    void set_busy(bool busy) {
        lv_subject_set_int(state.calibration_state().get_idle_timeout_printing_subject(),
                           busy ? 1 : 0);
    }

    MoonrakerClientMock mock_client;
    RecordingJobAPI jobs;
    helix::PrinterState state;
    std::unique_ptr<PreStartGateAPI> api;
    helix::ui::PrintPreparationManager manager;

    bool completed = false;
    bool completion_success = false;
    std::string completion_error;

    helix::ui::PrintCompletionCallback completion() {
        return [this](bool ok, const std::string& err) {
            completed = true;
            completion_success = ok;
            completion_error = err;
        };
    }
};

TEST_CASE_METHOD(PreStartGateFixture, "a start that turns timelapse off updates the global setting",
                 "[print_preparation][timelapse]") {
    state.set_printer_type_sync("Voron 2.4");
    state.set_timelapse_available(true);
    state.set_timelapse_plugin_enabled(true);
    drain();
    const auto default_enabled = [this] {
        return state.profile_state().pre_print_option_set().find("timelapse")->default_enabled;
    };
    REQUIRE(default_enabled());
    manager.set_option_state_provider(
        [](const std::string& id) { return id == "timelapse" ? 0 : -1; });

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();

    CHECK_FALSE(default_enabled());
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "Pre-start RPC timeout with printer still busy waits for the busy->idle edge",
                 "[print_preparation][pre_start][timeout]") {
    set_busy(true);

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();

    // The pre-start block went through execute_gcode with the long ceiling.
    REQUIRE(api->captured_error);
    REQUIRE(api->captured_gcode.find("BED_MESH_CALIBRATE_START_PRINT") != std::string::npos);
    CHECK(api->captured_timeout == IMoonrakerAPI::kPreStartMacroTimeoutMs);

    // RPC ceiling hit — but Klipper is still executing the macro.
    api->captured_error(
        MoonrakerError::timeout("printer.gcode.script", IMoonrakerAPI::kPreStartMacroTimeoutMs));
    drain();

    CHECK_FALSE(completed);
    CHECK(jobs.start_print_calls == 0);

    // Macro finishes: busy -> idle. The print starts now, and only now.
    set_busy(false);
    drain();

    CHECK(completed);
    CHECK(completion_success);
    CHECK(jobs.start_print_calls == 1);
    CHECK(jobs.last_filename == "part.gcode");
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "Pre-start RPC timeout with an idle printer fails the print start",
                 "[print_preparation][pre_start][timeout]") {
    set_busy(false);

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();
    REQUIRE(api->captured_error);

    api->captured_error(
        MoonrakerError::timeout("printer.gcode.script", IMoonrakerAPI::kPreStartMacroTimeoutMs));
    drain();

    CHECK(completed);
    CHECK_FALSE(completion_success);
    CHECK(jobs.start_print_calls == 0);
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "A non-timeout pre-start error fails immediately even while busy",
                 "[print_preparation][pre_start][timeout]") {
    set_busy(true);

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();
    REQUIRE(api->captured_error);

    MoonrakerError rejected =
        MoonrakerError::json_rpc_error("printer.gcode.script", "Macro failed");
    api->captured_error(rejected);
    drain();

    CHECK(completed);
    CHECK_FALSE(completion_success);
    CHECK(jobs.start_print_calls == 0);
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "The wait backstop fails the print if the printer never goes idle",
                 "[print_preparation][pre_start][timeout]") {
    set_busy(true);

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();
    REQUIRE(api->captured_error);

    api->captured_error(
        MoonrakerError::timeout("printer.gcode.script", IMoonrakerAPI::kPreStartMacroTimeoutMs));
    drain();
    REQUIRE_FALSE(completed);

    // Force the backstop timer to fire while still busy.
    lv_timer_t* backstop = PrintPreparationManagerTestAccess::pending_wait_timer(manager);
    REQUIRE(backstop);
    lv_timer_set_period(backstop, 1);
    lv_timer_ready(backstop);
    drain();

    CHECK(completed);
    CHECK_FALSE(completion_success);
    CHECK(jobs.start_print_calls == 0);
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "Cancelling during a blocking pre-start block abandons the queued start",
                 "[print_preparation][pre_start][preparing]") {
    // A host-side pre-start block can run for ten minutes. If the user cancels
    // during it, the queued start must not fire when the macro finally returns —
    // starting a print the user already cancelled is the worst outcome here.
    // Cancel is expressed by retiring the preparing job, which is the same token
    // the start was armed with.
    state.print_state().begin_preparing(helix::PrintJobRef{"part.gcode", "", ""});
    set_busy(true);

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();
    REQUIRE(api->captured_error);

    // User cancels while the macro is still running.
    state.print_state().retire_preparing(helix::PreparingExit::Cancelled);

    // Macro finishes and the printer goes idle.
    api->captured_error(
        MoonrakerError::timeout("printer.gcode.script", IMoonrakerAPI::kPreStartMacroTimeoutMs));
    drain();
    set_busy(false);
    drain();

    CHECK(jobs.start_print_calls == 0);
    CHECK_FALSE(completion_success);
}

TEST_CASE_METHOD(PreStartGateFixture, "A start with no preparing job still runs",
                 "[print_preparation][pre_start][preparing]") {
    // Guard must not punish a caller that never armed a job — otherwise every
    // path is forced to arm before it can print.
    set_busy(false);

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();
    REQUIRE(api->captured_success);
    api->captured_success();
    drain();

    CHECK(jobs.start_print_calls == 1);
}

TEST_CASE_METHOD(PreStartGateFixture, "A start's parameters reach printer.print.start once",
                 "[print_preparation][pre_start][print_start_params][2033]") {
    set_busy(false);

    manager.start_print("part.gcode", "", []() {}, completion(), {}, {{"tools", "2,,1"}});
    drain();
    REQUIRE(api->captured_success);
    api->captured_success();
    drain();
    REQUIRE(jobs.start_print_calls == 1);
    CHECK(jobs.last_params == helix::PrintStartParams{{"tools", "2,,1"}});

    // The next start names its own, or none.
    manager.start_print("part.gcode", "", []() {}, completion());
    drain();
    REQUIRE(api->captured_success);
    api->captured_success();
    drain();
    REQUIRE(jobs.start_print_calls == 2);
    CHECK(jobs.last_params.empty());
}

TEST_CASE_METHOD(PreStartGateFixture, "A start sent to the printer marks the preparing job",
                 "[print_preparation][preparing_cancel]") {
    // From the send on, withdrawing the job locally stops nothing, so Stop
    // must know to cancel on the printer instead (#1890).
    state.print_state().begin_preparing(helix::PrintJobRef{"part.gcode", "", ""});
    set_busy(false);

    manager.start_print("part.gcode", "", []() {}, completion());
    REQUIRE(api->captured_success);
    // The pre-start block is still running.
    CHECK(state.print_state().preparing_start() == helix::PreparingStart::None);
    api->captured_success();
    drain();

    REQUIRE(jobs.start_print_calls == 1);
    CHECK(state.print_state().has_preparing_job());
    CHECK(state.print_state().preparing_start() == helix::PreparingStart::Accepted);
}

TEST_CASE_METHOD(PreStartGateFixture, "A refused start fails; a lost one stays preparing",
                 "[print_preparation][preparing_cancel][1898]") {
    // A refusal never reached the printer, so the start fails and Stop must
    // not cancel there. A timeout says nothing about whether it did: a start
    // sequence run inside SDCARD_PRINT_FILE can outlast the RPC ceiling.
    const bool refused = GENERATE(true, false);
    CAPTURE(refused);
    jobs.fail_with = refused ? MoonrakerError::validation_error("printer.print.start", "Spools")
                             : MoonrakerError::timeout("printer.print.start", 600000);
    state.print_state().begin_preparing(helix::PrintJobRef{"part.gcode", "", ""});
    set_busy(false);

    manager.start_print("part.gcode", "", []() {}, completion());
    REQUIRE(api->captured_success);
    api->captured_success();
    drain();

    REQUIRE(jobs.start_print_calls == 1);
    CHECK(state.print_state().preparing_start() ==
          (refused ? helix::PreparingStart::None : helix::PreparingStart::Unanswered));
    CHECK(completed == refused);
    if (refused) {
        CHECK_FALSE(completion_success);
        CHECK_FALSE(completion_error.empty()); // what the controller retires on
    }
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "A start that times out stays preparing until the printer reports it",
                 "[print_preparation][preparing_cancel][1898]") {
    const bool stop_waiting = GENERATE(true, false);
    CAPTURE(stop_waiting);
    jobs.fail_with = MoonrakerError::timeout("printer.print.start", 600000);
    state.print_state().begin_preparing(helix::PrintJobRef{"part.gcode", "", ""});
    set_busy(false);

    manager.start_print("part.gcode", "", []() {}, completion());
    REQUIRE(api->captured_success);
    if (stop_waiting) {
        state.print_state().note_preparing_cancel_requested(); // Stop while it runs
    }
    api->captured_success();
    drain();

    REQUIRE(jobs.start_print_calls == 1);
    CHECK(state.print_state().has_preparing_job());
    CHECK(state.print_state().preparing_start() == helix::PreparingStart::Unanswered);
    CHECK_FALSE(completed); // no failure reported for a start the printer may be running

    // The printer finishes its start sequence and reports the job.
    state.update_from_status(
        nlohmann::json{{"print_stats", {{"state", "printing"}, {"filename", "part.gcode"}}}});
    drain();
    CHECK_FALSE(state.print_state().has_preparing_job());
    CHECK(state.print_state().last_preparing_exit() == helix::PreparingExit::Confirmed);
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "A start sent with the connection down fails unless Stop waits on it",
                 "[print_preparation][preparing_cancel][1898]") {
    // CONNECTION_LOST is also what a start refused for a link that is down
    // gets: nothing reached Moonraker, so the start fails and says so.
    const bool stop_waiting = GENERATE(true, false);
    CAPTURE(stop_waiting);
    jobs.fail_with = MoonrakerError::connection_lost("printer.print.start");
    std::vector<std::string> errors;
    helix::ui::set_test_notification_error_hook(
        [&errors](const std::string& msg) { errors.push_back(msg); });
    state.print_state().begin_preparing(helix::PrintJobRef{"part.gcode", "", ""});
    set_busy(false);

    manager.start_print("part.gcode", "", []() {}, completion());
    REQUIRE(api->captured_success);
    if (stop_waiting) {
        state.print_state().note_preparing_cancel_requested();
    }
    api->captured_success();
    drain();
    helix::ui::set_test_notification_error_hook(nullptr);

    REQUIRE(jobs.start_print_calls == 1);
    CHECK(completed == !stop_waiting);
    if (stop_waiting) {
        CHECK(state.print_state().preparing_start() == helix::PreparingStart::Unanswered);
        CHECK(errors.empty());
        return;
    }
    CHECK_FALSE(completion_success);
    CHECK_FALSE(completion_error.empty()); // what the controller retires Failed on
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].rfind("Failed to start print: ", 0) == 0);
}

// ============================================================================
// printer.print.start's own RPC ceiling
// ============================================================================

TEST_CASE("start_print outlives a print-start macro that heats synchronously",
          "[moonraker][job][pre_start][1451]") {
    // Moonraker confirms printer.print.start only once Klipper acknowledges
    // SDCARD_PRINT_FILE. A print-start macro that blocks on M109/M190 holds
    // that ack for the whole heat-up, so on a cold machine the RPC answers
    // minutes after the print is already running. At the tracker's default
    // ceiling the app reports a timeout over a print that started fine.
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    client.connect("ws://mock/websocket", []() {}, []() {});

    MoonrakerJobAPI job(client);

    bool started = false;
    job.start_print("part.gcode", [&started]() { started = true; }, [](const MoonrakerError&) {});

    REQUIRE(started);
    REQUIRE(client.last_send_method() == "printer.print.start");
    CHECK(client.last_send_timeout_ms() == MoonrakerJobAPI::kPrintStartTimeoutMs);
    CHECK(MoonrakerJobAPI::kPrintStartTimeoutMs == 600000u);
    // The ceiling only helps while it clears the default — pin the relation too.
    CHECK(MoonrakerJobAPI::kPrintStartTimeoutMs >
          helix::MoonrakerRequestTracker::kDefaultRequestTimeoutMs);
}

TEST_CASE_METHOD(PreStartGateFixture,
                 "Pre-start path without the plugin prints the original instead of rewriting it",
                 "[print_preparation][pre_start][plugin_gate]") {
    // The user turned off an op the sliced file embeds. Stripping it needs the
    // HelixPrint plugin, which this printer does not report.
    manager.set_option_state_provider([](const std::string& id) {
        if (id == "bed_mesh")
            return 1;
        return id == "nozzle_clean" ? 0 : -1;
    });
    helix::gcode::ScanResult scan;
    helix::gcode::DetectedOperation op;
    op.type = helix::gcode::OperationType::NOZZLE_CLEAN;
    op.embedding = helix::gcode::OperationEmbedding::DIRECT_COMMAND;
    op.line_number = 5;
    scan.operations.push_back(op);
    manager.set_cached_scan_result(scan, "part.gcode");
    REQUIRE_FALSE(manager.can_modify_gcode());

    manager.start_print("part.gcode", "", []() {}, completion());
    drain();
    REQUIRE(api->captured_success);

    api->captured_success();
    drain();

    CHECK(completed);
    CHECK(completion_success);
    CHECK(jobs.start_print_calls == 1);
    CHECK(jobs.last_filename == "part.gcode");
}

// The pre-start wait confirms through the navigate callback it was handed, so
// object picks wrapped around it are sent once the print starts, not before.
TEST_CASE_METHOD(PreStartGateFixture, "A start behind the pre-start block sends the picks after it",
                 "[print_preparation][pre_start][pre_start_exclude]") {
    set_busy(false);
    set_moonraker_api(api.get());
    int navigated = 0;
    manager.start_print(
        "part.gcode", "",
        helix::ui::with_pre_start_exclusions([&navigated]() { ++navigated; }, {"Cube_id_1"}),
        completion());
    drain();
    REQUIRE(api->captured_success);
    CHECK(navigated == 0);
    CHECK(jobs.start_print_calls == 0);

    auto pre_start_done = std::move(api->captured_success);
    api->captured_gcode.clear();
    pre_start_done();
    drain();

    CHECK(jobs.start_print_calls == 1);
    CHECK(navigated == 1);
    // execute_gcode is captured here: the last block sent is the exclusion.
    CHECK(api->captured_gcode == "EXCLUDE_OBJECT NAME=Cube_id_1");
    set_moonraker_api(nullptr);
}
