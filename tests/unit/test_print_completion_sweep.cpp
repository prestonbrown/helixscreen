// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_completion_modal.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_client_subclass.h"
#include "display_format.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_file_api.h"
#include "plr_backend.h"
#include "print_completion.h"
#include "print_health_log.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::format_print_health;
using helix::PrintHealthLog;
using helix::PrintHealthSample;

namespace {

/// Answers list_files the way Moonraker does (paths relative to the root, the
/// whole tree whatever directory was asked for) and records deletes.
class StagingFileAPI : public MoonrakerFileAPI {
  public:
    explicit StagingFileAPI(MoonrakerClient& client) : MoonrakerFileAPI(client) {}

    void list_files(const std::string& root, const std::string& path, bool /*recursive*/,
                    FileListCallback on_success, ErrorCallback /*on_error*/) override {
        listed.push_back(root + ":" + path);
        std::vector<FileInfo> files;
        for (const std::string& p : tree) {
            FileInfo f;
            f.path = p;
            f.filename = p;
            const auto when = modified.find(p);
            f.modified = when == modified.end() ? 0.0 : when->second;
            files.push_back(f);
        }
        on_success(files);
    }

    void delete_file(const std::string& filename, SuccessCallback on_success,
                     ErrorCallback /*on_error*/) override {
        deleted.push_back(filename);
        if (on_success) {
            on_success();
        }
    }

    std::vector<std::string> tree = {".helix_temp/modified_1p_a.gcode",
                                     "helix_staging/modified_2p_b.gcode", "parts/d.gcode",
                                     "e.gcode"};
    std::map<std::string, double> modified;
    std::vector<std::string> listed;
    std::vector<std::string> deleted;
};

class StagingAPI : public MoonrakerAPIMock {
  public:
    StagingAPI(MoonrakerClient& client, PrinterState& state) : MoonrakerAPIMock(client, state) {
        auto f = std::make_unique<StagingFileAPI>(client);
        staging = f.get();
        file_api_ = std::move(f);
    }
    StagingFileAPI* staging = nullptr;
};

/// Answers server.helix.plr.status as the HelixPrint plugin does, holding a
/// power-loss snapshot of @p snapshot_file; any other reply is the mock's.
class PlrStatusClient : public helix::testing::MockClientSubclass {
  public:
    explicit PlrStatusClient(std::optional<MoonrakerError> refusal = std::nullopt)
        : MockClientSubclass(MoonrakerClientMock::PrinterType::VORON_24),
          refusal_(std::move(refusal)) {}

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method != kPlrStatusRpc) {
            return MoonrakerClientMock::send_jsonrpc(method, params, success_cb, error_cb,
                                                     timeout_ms, silent, intent);
        }
        if (refusal_) {
            error_cb(*refusal_);
            return 0;
        }
        json snapshot = nullptr;
        if (!snapshot_file.empty()) {
            snapshot = {{"job_id", "job1"}, {"filename", snapshot_file}, {"layer", 12}};
        }
        json result = {{"saving", true}, {"snapshot", snapshot}};
        if (resume_unaccounted) {
            result["resume_unaccounted"] = *resume_unaccounted;
        }
        success_cb(json{{"result", result}});
        return 0;
    }

    std::string snapshot_file;
    /// nullopt: an older plugin that does not send the field.
    std::optional<bool> resume_unaccounted = false;

  private:
    std::optional<MoonrakerError> refusal_;
};

} // namespace

TEST_CASE("the startup sweep empties every staging directory and nothing else",
          "[print_completion][staging][plr]") {
    const bool has_plugin = GENERATE(true, false);
    CAPTURE(has_plugin);
    std::optional<MoonrakerError> refusal;
    if (!has_plugin) {
        refusal = MoonrakerError::from_json_rpc({{"code", -32601}, {"message", "Method not found"}},
                                                kPlrStatusRpc);
    }
    helix::testing::ShutdownFirst<PlrStatusClient> client(refusal);
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->listed ==
          std::vector<std::string>{"gcodes:.helix_temp", "gcodes:helix_staging"});
    auto deleted = api.staging->deleted;
    std::sort(deleted.begin(), deleted.end());
    CHECK(deleted == std::vector<std::string>{"gcodes/.helix_temp/modified_1p_a.gcode",
                                              "gcodes/helix_staging/modified_2p_b.gcode"});
}

TEST_CASE("the startup sweep keeps every staged copy while a plugin print link is live",
          "[print_completion][staging]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);
    // Moonraker lists only links whose target exists; the hidden default and
    // the installer's visible name both hold the plugin's links.
    const std::string link =
        GENERATE(std::string(".helix_print/full/parts/d.gcode"),
                 std::string("helix_print/full/e.gcode"), std::string(".helix_print/legacy.gcode"));
    api.staging->tree.push_back(link);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted.empty());
}

TEST_CASE("the startup sweep keeps the staged copy a power-loss snapshot resumes from",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client;
    // An archive plate printed straight from its staged copy (#2321).
    client.snapshot_file = ".helix_temp/modified_1p_a.gcode";
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted ==
          std::vector<std::string>{"gcodes/helix_staging/modified_2p_b.gcode"});
}

TEST_CASE("the startup sweep deletes only week-old copies while the power-loss status is unknown",
          "[print_completion][staging][plr]") {
    // Age is measured against the printer's newest staged copy, never the screen's
    // clock: this printer reads mid-2021.
    constexpr double kNow = 1625000000.0;
    constexpr double kHour = 3600;
    constexpr double kDay = 24 * kHour;
    const char* kA = ".helix_temp/modified_1p_a.gcode";
    const char* kB = "helix_staging/modified_2p_b.gcode";
    const char* kC = ".helix_temp/modified_3p_c.gcode";
    const char* kD = "helix_staging/modified_4p_d.gcode";
    struct Row {
        const char* name;
        bool older_plugin; ///< answers without resume_unaccounted; else the status times out
        std::vector<const char*> added;
        std::map<std::string, double> modified;
        std::vector<std::string> deleted;
    };
    // A copy from an hour ago may be the one a snapshot resumes from.
    const Row rows[] = {
        {"week-old copy goes",
         false,
         {kC, kD},
         {{kA, kNow - kHour}, {kB, kNow}, {kC, kNow}, {kD, kNow - 8 * kDay}},
         {"gcodes/helix_staging/modified_4p_d.gcode"}},
        // A copy that kept its source's mtime, a year ahead of the printer.
        {"a future-dated file elsewhere does not move the clock",
         false,
         {kC},
         {{"e.gcode", kNow + 365 * kDay}, {kA, kNow - kHour}, {kB, kNow}, {kC, kNow - 8 * kDay}},
         {"gcodes/.helix_temp/modified_3p_c.gcode"}},
        // A board without an RTC that booted before NTP stamps files near 1970.
        {"unset clock keeps everything", false, {}, {{"e.gcode", 9 * kDay}, {kB, 1000}}, {}},
        {"an older plugin's silence is unknown",
         true,
         {kD},
         {{kA, kNow - kHour}, {kB, kNow}, {kD, kNow - 8 * kDay}},
         {"gcodes/helix_staging/modified_4p_d.gcode"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::optional<MoonrakerError> refusal;
        if (!row.older_plugin) {
            refusal = MoonrakerError::timeout(kPlrStatusRpc, 5000);
        }
        helix::testing::ShutdownFirst<PlrStatusClient> client(refusal);
        client.resume_unaccounted = std::nullopt;
        PrinterState state;
        state.init_subjects(false);
        StagingAPI api(client, state);
        api.staging->tree.insert(api.staging->tree.end(), row.added.begin(), row.added.end());
        api.staging->modified = row.modified;

        cleanup_stale_helix_temp_files(&api);

        CHECK(api.staging->deleted == row.deleted);
    }
}

TEST_CASE("build_completion_stats omits optional fields when unknown",
          "[print_completion][format]") {
    CHECK(helix::build_completion_stats(60, 0, 10, 500).estimate.empty());
    CHECK(helix::build_completion_stats(60, 120, 10, 0).filament.empty());

    const auto stats = helix::build_completion_stats(60, 120, 10, 500);
    CHECK_FALSE(stats.estimate.empty());
    CHECK_FALSE(stats.filament.empty());
    CHECK_FALSE(stats.duration.empty());
}

TEST_CASE("PrintHealthLog logs once per interval, and only during a print", "[print_health]") {
    int samples = 0;
    PrintHealthLog log([&samples] {
        ++samples;
        PrintHealthSample s;
        s.wall_ns = static_cast<uint64_t>(samples) * 60'000'000'000ULL;
        s.process_cpu_ns = static_cast<uint64_t>(samples) * 6'000'000'000ULL;
        return s;
    });
    const uint32_t interval = PrintHealthLog::kIntervalMs;

    SECTION("nothing is sampled or logged while idle") {
        CHECK_FALSE(log.tick(0, false));
        CHECK_FALSE(log.tick(interval * 2, false));
        CHECK(samples == 0);
    }

    SECTION("the first active tick is a baseline, and each interval gives one line") {
        CHECK_FALSE(log.tick(1000, true));
        CHECK(samples == 1);
        CHECK_FALSE(log.tick(1000 + interval - 1, true));
        CHECK(samples == 1); // not due, so nothing is read
        const auto line = log.tick(1000 + interval, true);
        REQUIRE(line);
        CHECK(line->rfind("cpu=10.0%", 0) == 0);
        CHECK_FALSE(log.tick(1000 + interval + 1, true));
    }

    SECTION("time between prints is never measured") {
        CHECK_FALSE(log.tick(0, true));
        CHECK_FALSE(log.tick(1000, false));
        CHECK_FALSE(log.tick(interval * 5, true)); // a new baseline, not a line
        CHECK(log.tick(interval * 6, true));
    }

    SECTION("the tick counter wrapping does not stop the log") {
        const uint32_t near_wrap = UINT32_MAX - 1000;
        CHECK_FALSE(log.tick(near_wrap, true));
        CHECK(log.tick(near_wrap + interval, true));
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "print health frames count renders, not refresh ticks",
                 "[print_health]") {
    lv_display_t* display = lv_display_get_default();
    REQUIRE(display != nullptr);
    helix::attach_print_health_counters(display);
    lv_refr_now(display); // settle anything already invalid
    const auto settled = helix::read_print_health_sample(display);

    lv_refr_now(display); // a refresh with nothing to draw
    CHECK(helix::read_print_health_sample(display).frames == settled.frames);

    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(display);
    const auto drawn = helix::read_print_health_sample(display);
    CHECK(drawn.frames == settled.frames + 1);
    CHECK(drawn.render_ns > settled.render_ns);
}

TEST_CASE("decide_preparing_exit_action: what each way a start ends reports and cools",
          "[print_completion][preparing][preparing_cancel]") {
    using helix::PreparingExit;
    struct Row {
        const char* name;
        PreparingExit exit;
        bool cancelled;
        bool failed;
        bool cool_down;
    };
    // A pre-start block heats to print temperature, so a start that no print follows
    // drops the heaters. A timeout is a failure: nothing downstream would report it.
    const Row rows[] = {
        {"user cancel", PreparingExit::Cancelled, true, false, true},
        {"failed", PreparingExit::Failed, false, true, true},
        {"timed out", PreparingExit::TimedOut, false, true, true},
        // The printer took the job and ended it: the completion observer reports it,
        // and its end G-code owns the heaters.
        {"ended by the printer", PreparingExit::EndedByPrinter, false, false, false},
        {"confirmed", PreparingExit::Confirmed, false, false, false},
        // Another print is now running and owns the printer.
        {"superseded", PreparingExit::Superseded, false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto a = helix::decide_preparing_exit_action(row.exit);
        CHECK(a.notify_cancelled == row.cancelled);
        CHECK(a.notify_failure == row.failed);
        CHECK(a.cool_down == row.cool_down);
    }
}

TEST_CASE("should_notify_print_ended fires only when an active print reaches a terminal state",
          "[print_completion][lifecycle]") {
    using S = PrintState;
    using O = PrintOutcome;
    struct Row {
        S prev;
        S current;
        O outcome;
        bool notify;
    };
    const Row rows[] = {
        {S::Printing, S::Complete, O::COMPLETE, true},
        {S::Printing, S::Cancelled, O::CANCELLED, true},
        {S::Printing, S::Error, O::ERROR, true},
        {S::Paused, S::Cancelled, O::CANCELLED, true},
        // A firmware-side PRINT_START sits at Preparing while print_stats already
        // says printing, so a fault or cancel there goes straight to terminal.
        {S::Preparing, S::Error, O::ERROR, true},
        {S::Preparing, S::Cancelled, O::CANCELLED, true},
        {S::Preparing, S::Complete, O::COMPLETE, true},
        // During a host-side block print_stats still holds the previous job's end;
        // only the outcome, cleared to NONE, tells it from a real ending.
        {S::Preparing, S::Complete, O::NONE, false},
        {S::Preparing, S::Cancelled, O::NONE, false},
        {S::Preparing, S::Error, O::NONE, false},
        // Booting into a terminal state: nothing ended on our watch.
        {S::Idle, S::Complete, O::COMPLETE, false},
        {S::Idle, S::Cancelled, O::CANCELLED, false},
        {S::Printing, S::Paused, O::NONE, false},
        {S::Paused, S::Printing, O::NONE, false},
        {S::Printing, S::Idle, O::NONE, false},
        // Moonraker reports standby after a terminal state.
        {S::Complete, S::Idle, O::COMPLETE, false},
        {S::Cancelled, S::Idle, O::CANCELLED, false},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.prev), static_cast<int>(row.current),
                static_cast<int>(row.outcome));
        CHECK(helix::should_notify_print_ended(row.prev, row.current, row.outcome) == row.notify);
    }
}
