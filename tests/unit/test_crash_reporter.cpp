// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_crash_reporter.cpp
 * @brief Tests for CrashReporter - crash report collection,
 *        formatting, GitHub URL generation, and file lifecycle.
 *
 * Written TDD-style before implementation. Tests WILL FAIL if CrashReporter
 * is removed or its interface changes.
 */

#include "system/crash_history.h"
#include "system/crash_record.h"
#include "system/crash_reporter.h"
#include "system/diagnostics.h"
#include "test_helpers/scoped_board.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

// ============================================================================
// Fixture: isolated temp directory and its own CrashReporter
// ============================================================================

// Friend-class access pattern (L065): keep test-only knobs out of the
// production CrashReporter API.
class CrashReporterTestAccess {
  public:
    static void set_isolated_log_paths(CrashReporter& cr, bool v) {
        cr.isolated_log_paths_ = v;
    }
};

class CrashReporterTestFixture {
  public:
    CrashReporterTestFixture() {
        temp_dir_ = fs::temp_directory_path() /
                    ("helix_crash_reporter_test_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(temp_dir_);

        cr.init(temp_dir_.string());
        // Prevent dev-host system logs (journalctl, /var/log) from bleeding
        // into assertions that expect an empty log tail.
        CrashReporterTestAccess::set_isolated_log_paths(cr, true);
    }

    ~CrashReporterTestFixture() {
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    void write_crash_file(int signal = 11, const std::string& name = "SIGSEGV",
                          const std::string& version = "0.9.9",
                          const std::vector<std::string>& bt = {"0x400abc", "0x400def"}) {
        std::string crash_path = (temp_dir_ / "crash.txt").string();
        std::ofstream ofs(crash_path);
        ofs << "signal:" << signal << "\n";
        ofs << "name:" << name << "\n";
        ofs << "version:" << version << "\n";
        ofs << "timestamp:1707350400\n";
        ofs << "uptime:3600\n";
        for (const auto& addr : bt) {
            ofs << "bt:" << addr << "\n";
        }
    }

    void write_log_file(const std::string& content, const std::string& filename = "helix.log") {
        std::ofstream ofs((temp_dir_ / filename).string());
        ofs << content;
    }

    fs::path temp_dir_;
    CrashReporter cr;
};

// ============================================================================
// Detection Tests [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: has_crash_report returns true when crash.txt exists",
                 "[crash_reporter]") {
    write_crash_file();
    REQUIRE(cr.has_crash_report());
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: has_crash_report returns false when no crash.txt",
                 "[crash_reporter]") {
    REQUIRE_FALSE(cr.has_crash_report());
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: has_crash_report returns false after consume_crash_file",
                 "[crash_reporter]") {
    write_crash_file();
    REQUIRE(cr.has_crash_report());

    cr.consume_crash_file();
    REQUIRE_FALSE(cr.has_crash_report());
}

// ============================================================================
// Report Collection [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report parses signal from crash.txt", "[crash_reporter]") {
    write_crash_file(6, "SIGABRT");
    auto report = cr.collect_report();
    REQUIRE(report.signal == 6);
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: collect_report parses signal name",
                 "[crash_reporter]") {
    write_crash_file(11, "SIGSEGV");
    auto report = cr.collect_report();
    REQUIRE(report.signal_name == "SIGSEGV");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report parses backtrace addresses", "[crash_reporter]") {
    std::vector<std::string> bt = {"0x400abc", "0x400def", "0x401000"};
    write_crash_file(11, "SIGSEGV", "0.9.9", bt);
    auto report = cr.collect_report();

    REQUIRE(report.backtrace.size() == 3);
    REQUIRE(report.backtrace[0] == "0x400abc");
    REQUIRE(report.backtrace[1] == "0x400def");
    REQUIRE(report.backtrace[2] == "0x401000");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report handles missing optional fields gracefully",
                 "[crash_reporter]") {
    // Write a minimal crash file with only required fields
    std::ofstream ofs((temp_dir_ / "crash.txt").string());
    ofs << "signal:11\n";
    ofs << "name:SIGSEGV\n";
    ofs << "version:0.9.9\n";
    ofs << "timestamp:1707350400\n";
    ofs << "uptime:3600\n";
    ofs.close();

    auto report = cr.collect_report();

    // Required fields parsed correctly
    REQUIRE(report.signal == 11);
    REQUIRE(report.signal_name == "SIGSEGV");
    REQUIRE(report.app_version == "0.9.9");

    // Optional fields have sensible defaults
    REQUIRE(report.backtrace.empty());
    REQUIRE(report.printer_model.empty());
    REQUIRE(report.klipper_version.empty());
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: a watchdog-written record says so in the report",
                 "[crash_reporter]") {
    REQUIRE(helix::crash_record::write_external((temp_dir_ / "crash.txt").string(), SIGILL, "1.2.3",
                                                1707350400, "watchdog", 0));

    auto report = cr.collect_report();
    CHECK(report.signal_name == "SIGILL");
    CHECK(report.recorded_by == "watchdog");
    CHECK(cr.report_to_json(report)["recorded_by"] == "watchdog");
    CHECK(cr.report_to_text(report).find("by the watchdog") != std::string::npos);
    CHECK(cr.generate_github_url(report).find("watchdog") != std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: an OOM kill is reported as one, with the kernel's account",
                 "[crash_reporter][oom_kill]") {
    namespace cr_rec = helix::crash_record;
    cr_rec::KillEvidence ev;
    ev.uptime_sec = 16720;
    ev.peak_rss_kb = 48072;
    ev.meminfo = "MemTotal:         984740 kB\nMemAvailable:     127100 kB\n";
    ev.at_start = {3, -1};
    ev.at_death = {4, -1};
    ev.oom = cr_rec::OomInvocation{"kworker/0:1", "usbnet_deferred_kevent", 3};
    REQUIRE(cr_rec::write_record_if_absent(
        (temp_dir_ / "crash.txt").string(),
        cr_rec::format_kill_record(ev, "1.2.3", 1707350400, "watchdog"), 0));

    auto report = cr.collect_report();
    CHECK(report.kill.cause == "oom_kill_on_system");
    CHECK(report.kill.is_oom());

    const auto j = cr.report_to_json(report);
    CHECK(j.value("kill_cause", "") == "oom_kill_on_system");
    CHECK(j.value("kill_oom_invoker", "") == "kworker/0:1");
    CHECK(j.value("kill_oom_function", "") == "usbnet_deferred_kevent");
    CHECK(j.value("kill_oom_order", -1) == 3);
    CHECK(j.value("kill_peak_rss_kb", -1) == 48072);
    CHECK(j.value("kill_mem_total_kb", -1) == 984740);
    CHECK(j.value("kill_mem_available_kb", -1) == 127100);

    const std::string summary = "Killed by the kernel OOM killer (invoked by kworker/0:1 in "
                                "usbnet_deferred_kevent, order 3)";
    CHECK(cr.report_to_text(report).find(summary) != std::string::npos);
    CHECK(cr.generate_github_url(report).find("Killed+by+the+kernel+OOM+killer") !=
          std::string::npos);

    // Without meminfo the text names only what it has.
    report.kill.mem_total_kb = -1;
    report.kill.mem_available_kb = -1;
    const std::string text = cr.report_to_text(report);
    CHECK(text.find("Peak RSS:  48072 kB\n") != std::string::npos);
    CHECK(text.find("-1") == std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: an OOM kill says which memory cgroup's limit bounded it",
                 "[crash_reporter][oom_kill]") {
    namespace cr_rec = helix::crash_record;
    cr_rec::KillEvidence ev;
    ev.at_start = {3, 0, 0};
    ev.at_death = {4, 1, 1};
    ev.oom = cr_rec::OomInvocation{"python3",          "try_charge_memcg",     0,
                                   "CONSTRAINT_MEMCG", "/ext/firmware-config", 65536};
    REQUIRE(cr_rec::write_record_if_absent(
        (temp_dir_ / "crash.txt").string(),
        cr_rec::format_kill_record(ev, "1.2.3", 1707350400, "watchdog"), 0));

    auto report = cr.collect_report();
    CHECK(report.kill.cause == "oom_kill_in_cgroup");
    const auto j = cr.report_to_json(report);
    CHECK(j.value("kill_oom_constraint", "") == "CONSTRAINT_MEMCG");
    CHECK(j.value("kill_oom_memcg", "") == "/ext/firmware-config");
    CHECK(j.value("kill_oom_memcg_limit_kb", -1LL) == 65536);

    const std::string scope = "memory cgroup `/ext/firmware-config`, limit 65536 kB";
    CHECK(cr.oom_scope_summary(report) == scope);
    CHECK(cr.report_to_text(report).find("OOM scope: " + scope) != std::string::npos);

    // A path GitHub would turn into a mention or a link stays inside the code span.
    for (const std::string path : {"/@x", "/www.evil.example"}) {
        report.kill.oom_memcg = path;
        CHECK(cr.oom_scope_summary(report).rfind("memory cgroup `" + path + "`", 0) == 0);
    }

    report.kill.oom_constraint = "CONSTRAINT_NONE";
    CHECK(cr.oom_scope_summary(report) == "the whole machine");
    report.kill.cgroup_mem_peak_kb = 65532;
    CHECK(cr.oom_scope_summary(report) == "the whole machine; the app's cgroup peaked at 65532 kB");
    CHECK(cr.report_to_json(report).value("kill_cgroup_mem_peak_kb", -1LL) == 65532);
    report.kill.oom_constraint.clear();
    CHECK(cr.oom_scope_summary(report).empty());
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: an OOM kill carries the CMA and GPU memory the watchdog read",
                 "[crash_reporter][oom_kill]") {
    namespace cr_rec = helix::crash_record;
    cr_rec::KillEvidence ev;
    ev.peak_rss_kb = 175008;
    ev.meminfo = "MemTotal:         747836 kB\nMemFree:          401000 kB\n"
                 "MemAvailable:     432700 kB\nShmem:              9000 kB\n"
                 "AnonPages:        120000 kB\nCmaTotal:         262144 kB\n"
                 "CmaFree:          250000 kB\n";
    ev.at_start = {3, -1};
    ev.at_death = {4, -1};
    cr_rec::note_gpu_sample(ev, {"v3d vc4", 131072});
    cr_rec::note_gpu_sample(ev, {"v3d vc4", 98304});
    REQUIRE(cr_rec::write_record_if_absent(
        (temp_dir_ / "crash.txt").string(),
        cr_rec::format_kill_record(ev, "1.2.3", 1707350400, "watchdog"), 0));

    auto report = cr.collect_report();
    const auto j = cr.report_to_json(report);
    CHECK(j.value("kill_mem_free_kb", -1) == 401000);
    CHECK(j.value("kill_mem_cma_total_kb", -1) == 262144);
    CHECK(j.value("kill_mem_cma_free_kb", -1) == 250000);
    CHECK(j.value("kill_mem_shmem_kb", -1) == 9000);
    CHECK(j.value("kill_mem_anon_kb", -1) == 120000);
    CHECK(j.value("kill_gpu_drivers", "") == "v3d vc4");
    CHECK(j.value("kill_gpu_mem_kb", -1) == 98304);
    CHECK(j.value("kill_gpu_mem_peak_kb", -1) == 131072);

    const std::string text = cr.report_to_text(report);
    CHECK(text.find("CMA free:  250000 kB of 262144 kB after the kill\n") != std::string::npos);
    CHECK(text.find("GPU:       v3d vc4, 98304 kB at the last sample, peak 131072 kB\n") !=
          std::string::npos);

    // A driver that prints no memory: the drivers alone, no -1.
    report.kill.gpu_mem_kb = -1;
    report.kill.gpu_mem_peak_kb = -1;
    const std::string bare = cr.report_to_text(report);
    CHECK(bare.find("GPU:       v3d vc4\n") != std::string::npos);
    CHECK(bare.find("-1") == std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: a SIGKILL no OOM counter explains is not called an OOM kill",
                 "[crash_reporter][oom_kill]") {
    namespace cr_rec = helix::crash_record;
    cr_rec::KillEvidence ev;
    REQUIRE(cr_rec::write_record_if_absent(
        (temp_dir_ / "crash.txt").string(),
        cr_rec::format_kill_record(ev, "1.2.3", 1707350400, "watchdog"), 0));

    auto report = cr.collect_report();
    CHECK(report.kill.cause == "unknown");
    CHECK_FALSE(report.kill.is_oom());
    CHECK(cr.report_to_json(report).value("kill_cause", "") == "unknown");
    CHECK(cr.report_to_text(report).find("OOM killer") == std::string::npos);
}

// Regression: bundle CHUQCNAE (2026-05-05, AD5X v0.99.53) shipped a crash.txt
// containing only "signal:\n" — the signal handler was killed mid-write before
// the signum or any other field landed. Application::run still showed the
// crash dialog, the user clicked Send, and the resulting bundle had no
// actionable data. read_crash_file() returns null in this case (signal_name
// missing), so collect_report() yields a default-constructed CrashReport with
// signal_name == "". The Application::run gate keys on that to suppress the
// dialog; this test pins the contract.
TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report yields empty signal_name for truncated crash file",
                 "[crash_reporter]") {
    std::ofstream ofs((temp_dir_ / "crash.txt").string());
    ofs << "signal:";
    ofs.close();

    auto report = cr.collect_report();

    REQUIRE(report.signal_name.empty());
    REQUIRE(report.signal == 0);
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: collect_report includes platform key",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();

    // Platform should be detected at runtime (e.g. "linux-arm64", "darwin-x86_64")
    REQUIRE_FALSE(report.platform.empty());
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report includes RAM and CPU info", "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();

    // RAM and CPU should be non-negative (0 is acceptable if detection fails)
    REQUIRE(report.ram_total_mb >= 0);
    REQUIRE(report.cpu_cores >= 0);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report sources system context from diagnostics",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();
    const helix::diagnostics::Diagnostics diag = helix::diagnostics::collect();

    // Every startup-context field must equal the producer's value, so a
    // separate lookup cannot quietly drift back in.
    CHECK(report.platform == diag.identity.platform_key);
    CHECK(report.printer_model == diag.identity.printer_model);
    CHECK(report.mod_flavor == diag.identity.mod_flavor);
    CHECK(report.config_dir == diag.paths.config_dir);
    CHECK(report.cache_dir == diag.paths.cache_dir);
    CHECK(report.cache_tier == diag.paths.cache_tier);
    CHECK(report.ram_total_mb == static_cast<int>(diag.machine.mem_total_kb / 1024));
    CHECK(report.cpu_cores == diag.machine.cpu_cores);

    // mod_flavor is "none" at minimum. config_dir stays "" until Config
    // initializes, which this bare fixture never does; the equality checks
    // above are what pin it.
    REQUIRE_FALSE(report.mod_flavor.empty());

    // The JSON payload carries the new fields; cache_tier is present even when
    // the cascade fell through to a rung with no name.
    json j = cr.report_to_json(report);
    CHECK(j.contains("mod_flavor"));
    CHECK(j.contains("config_dir"));
    CHECK(j.contains("cache_dir"));
    CHECK(j.contains("cache_tier"));
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: crash reports carry the board",
                 "[crash_reporter]") {
    helix::test::ScopedBoard board(helix::board::Board::Creator5Pro);
    write_crash_file();
    auto report = cr.collect_report();

    CHECK(report.board == "creator5-pro");
    CHECK(cr.report_to_json(report)["board"] == "creator5-pro");
    CHECK(cr.report_to_text(report).find(report.platform + " / creator5-pro") != std::string::npos);
}

// ============================================================================
// Log Tail [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: get_log_tail returns last 50 lines",
                 "[crash_reporter]") {
    // Write 100 lines
    std::string content;
    for (int i = 1; i <= 100; i++) {
        content += "line " + std::to_string(i) + "\n";
    }
    write_log_file(content);

    std::string tail = cr.get_log_tail(50);

    // Should contain line 51 through line 100
    REQUIRE(tail.find("line 51") != std::string::npos);
    REQUIRE(tail.find("line 100") != std::string::npos);
    // Should NOT contain line 1
    REQUIRE(tail.find("line 1\n") == std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: get_log_tail handles files shorter than 50 lines",
                 "[crash_reporter]") {
    std::string content;
    for (int i = 1; i <= 10; i++) {
        content += "short line " + std::to_string(i) + "\n";
    }
    write_log_file(content);

    std::string tail = cr.get_log_tail(50);

    // Should contain all 10 lines
    REQUIRE(tail.find("short line 1") != std::string::npos);
    REQUIRE(tail.find("short line 10") != std::string::npos);
}

// Missing-file / empty-file fallback is now handled by helix::logs::tail_best,
// which cascades file → syslog → journal. Hermetic coverage of the file-source
// contract lives in test_log_collector.cpp; this layer can't meaningfully
// assert empty when syslog/journal are real system sources.

// Crash report #827: the new session that reports a crash writes its own boot
// lines to syslog/journal before collecting the log tail. A small tail (50
// lines) ended up showing only post-crash startup noise, with the pre-crash
// context pushed off the top. The fix: collect a larger buffer and filter
// lines whose timestamp is after the crash time. These tests pin the
// filter's contract — pre-crash kept, post-crash dropped, unparseable kept.
TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report filters post-crash lines from log tail",
                 "[crash_reporter][log_tail]") {
    // Crash file uses unix epoch 1707350400 → ISO 2024-02-08T00:00:00Z
    write_crash_file();
    // File-log format: "[YYYY-MM-DD HH:MM:SS..." — parsed via mktime (local time)
    // but 2020 vs 2030 is unambiguous regardless of timezone.
    std::string content;
    content += "[2020-01-01 00:00:00.000] [info] pre_crash_early\n";
    content += "[2024-02-07 12:00:00.000] [info] pre_crash_recent\n";
    content += "a log line without any parseable timestamp\n";
    content += "[2030-12-31 00:00:00.000] [info] post_crash_noise\n";
    content += "[2030-12-31 00:00:01.000] [info] post_crash_more_noise\n";
    write_log_file(content);

    auto report = cr.collect_report();

    REQUIRE(report.log_tail.find("pre_crash_early") != std::string::npos);
    REQUIRE(report.log_tail.find("pre_crash_recent") != std::string::npos);
    REQUIRE(report.log_tail.find("without any parseable timestamp") != std::string::npos);
    REQUIRE(report.log_tail.find("post_crash_noise") == std::string::npos);
    REQUIRE(report.log_tail.find("post_crash_more_noise") == std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report keeps full tail when filter would drop everything",
                 "[crash_reporter][log_tail]") {
    // Crash time is 2024-02-08, but all log lines are stamped AFTER. Rather
    // than return empty, the collector falls back to the unfiltered tail so
    // triage always sees something.
    write_crash_file();
    std::string content;
    content += "[2030-12-31 00:00:00.000] [info] only_post_crash_1\n";
    content += "[2030-12-31 00:00:01.000] [info] only_post_crash_2\n";
    write_log_file(content);

    auto report = cr.collect_report();

    REQUIRE(report.log_tail.find("only_post_crash_1") != std::string::npos);
    REQUIRE(report.log_tail.find("only_post_crash_2") != std::string::npos);
}

// ============================================================================
// Report Formatting [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json includes all required fields", "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();
    json j = cr.report_to_json(report);

    REQUIRE(j.contains("signal"));
    REQUIRE(j.contains("signal_name"));
    REQUIRE(j.contains("app_version"));
    REQUIRE(j.contains("timestamp"));
    REQUIRE(j.contains("uptime_seconds"));
    REQUIRE(j.contains("backtrace"));
    REQUIRE(j.contains("platform"));
    REQUIRE(j.contains("display_backend"));
    REQUIRE(j.contains("ram_mb"));
    REQUIRE(j.contains("cpu_cores"));
    REQUIRE(j.contains("printer_model"));
    REQUIRE(j.contains("klipper_version"));
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json log_tail is array of lines", "[crash_reporter]") {
    write_crash_file();
    write_log_file("line one\nline two\nline three\n");
    auto report = cr.collect_report();
    json j = cr.report_to_json(report);

    REQUIRE(j.contains("log_tail"));
    REQUIRE(j["log_tail"].is_array());
    REQUIRE(j["log_tail"].size() == 3);
    REQUIRE(j["log_tail"][0] == "line one");
    REQUIRE(j["log_tail"][1] == "line two");
    REQUIRE(j["log_tail"][2] == "line three");
}

// Empty-log_tail omission is now dependent on helix::logs::tail_best — when
// syslog/journal are real system sources they may supply content. File-source
// contract is covered by test_log_collector.cpp.

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json round-trips debug_bundle_share_code",
                 "[crash_reporter][bundle]") {
    write_crash_file();
    auto report = cr.collect_report();
    report.debug_bundle_share_code = "ZYZCAT4L";
    json j = cr.report_to_json(report);

    REQUIRE(j.contains("debug_bundle_share_code"));
    REQUIRE(j["debug_bundle_share_code"] == "ZYZCAT4L");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json omits debug_bundle_share_code when empty",
                 "[crash_reporter][bundle]") {
    write_crash_file();
    auto report = cr.collect_report();
    // Explicitly leave share_code empty — the worker should then render no
    // bundle link (and the client must not send a falsy field either).
    REQUIRE(report.debug_bundle_share_code.empty());
    json j = cr.report_to_json(report);
    REQUIRE_FALSE(j.contains("debug_bundle_share_code"));
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json backtrace is array of strings",
                 "[crash_reporter]") {
    write_crash_file(11, "SIGSEGV", "0.9.9", {"0xaaa", "0xbbb"});
    auto report = cr.collect_report();
    json j = cr.report_to_json(report);

    REQUIRE(j["backtrace"].is_array());
    REQUIRE(j["backtrace"].size() == 2);
    REQUIRE(j["backtrace"][0].is_string());
    REQUIRE(j["backtrace"][1].is_string());
    REQUIRE(j["backtrace"][0] == "0xaaa");
    REQUIRE(j["backtrace"][1] == "0xbbb");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_text is human-readable with signal info",
                 "[crash_reporter]") {
    write_crash_file(11, "SIGSEGV", "1.0.0");
    auto report = cr.collect_report();
    std::string text = cr.report_to_text(report);

    REQUIRE(text.find("SIGSEGV") != std::string::npos);
    REQUIRE(text.find("11") != std::string::npos);
    REQUIRE(text.find("1.0.0") != std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: report_to_text includes section headers",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();
    std::string text = cr.report_to_text(report);

    // Should have identifiable sections for readability
    // Check for common section markers (e.g. headers, separators)
    REQUIRE(text.find("Signal") != std::string::npos);
    REQUIRE(text.find("Backtrace") != std::string::npos);
    REQUIRE(text.find("Version") != std::string::npos);
}

// ============================================================================
// GitHub URL Generation [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: the GitHub issue body names the board",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();
    report.board = "creator5-pro";
    CHECK(cr.generate_github_url(report).find("creator5-pro") != std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: generate_github_url produces valid URL",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();
    std::string url = cr.generate_github_url(report);

    REQUIRE(url.find("https://github.com") == 0);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: generate_github_url stays under 2000 chars", "[crash_reporter]") {
    // Create a report with a large backtrace
    std::vector<std::string> large_bt;
    for (int i = 0; i < 100; i++) {
        large_bt.push_back("0x" + std::to_string(0x400000 + i * 0x100));
    }
    write_crash_file(11, "SIGSEGV", "0.9.9", large_bt);

    auto report = cr.collect_report();
    std::string url = cr.generate_github_url(report);

    // GitHub URLs over ~2000 chars get rejected by browsers
    REQUIRE(url.size() <= 2000);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: generate_github_url includes signal and version in title",
                 "[crash_reporter]") {
    write_crash_file(6, "SIGABRT", "1.2.3");
    auto report = cr.collect_report();
    std::string url = cr.generate_github_url(report);

    // URL-encoded title should contain signal name and version
    REQUIRE(url.find("SIGABRT") != std::string::npos);
    REQUIRE(url.find("1.2.3") != std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: generate_github_url truncates long backtraces",
                 "[crash_reporter]") {
    // Create a report with a very large backtrace
    std::vector<std::string> huge_bt;
    for (int i = 0; i < 200; i++) {
        huge_bt.push_back("0x" + std::to_string(0x400000 + i));
    }
    write_crash_file(11, "SIGSEGV", "0.9.9", huge_bt);

    auto report = cr.collect_report();
    std::string url = cr.generate_github_url(report);

    // URL must be valid length even with huge backtrace
    REQUIRE(url.size() <= 2000);
    // Should still start with the GitHub URL
    REQUIRE(url.find("https://github.com") == 0);
}

// ============================================================================
// File Save [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: save_to_file creates crash_report.txt in config dir",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();
    cr.save_to_file(report);

    REQUIRE(fs::exists(temp_dir_ / "crash_report.txt"));
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: save_to_file content matches report_to_text", "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();

    std::string expected_text = cr.report_to_text(report);
    cr.save_to_file(report);

    // Read the saved file
    std::ifstream ifs((temp_dir_ / "crash_report.txt").string());
    std::string saved_content((std::istreambuf_iterator<char>(ifs)),
                              std::istreambuf_iterator<char>());

    REQUIRE(saved_content == expected_text);
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: save_to_file returns true on success",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();

    REQUIRE(cr.save_to_file(report) == true);
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: save_to_file returns false on bad path",
                 "[crash_reporter]") {
    // root bypasses the permission bits this case depends on, so the bad path is still writable
    // and the assertion below would be asserting the opposite of the point.
    if (::geteuid() == 0) {
        SKIP("Test requires non-root euid - root bypasses permission bits");
    }
    // Re-init with a non-existent directory that cannot be created
    cr.shutdown();
    cr.init("/nonexistent/path/that/should/not/exist");

    CrashReporter::CrashReport report;
    report.signal = 11;
    report.signal_name = "SIGSEGV";
    report.app_version = "0.9.9";

    REQUIRE(cr.save_to_file(report) == false);

    // Re-init back to temp dir for fixture cleanup
    cr.shutdown();
    cr.init(temp_dir_.string());
}

// ============================================================================
// Singleton Lifecycle [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: init with config_dir sets crash file path", "[crash_reporter]") {
    // Write crash file and verify it is detected via the configured path
    write_crash_file();
    REQUIRE(cr.has_crash_report());
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: re-init resets state cleanly",
                 "[crash_reporter]") {
    write_crash_file();
    REQUIRE(cr.has_crash_report());

    // Create a second temp directory
    fs::path temp_dir_2 =
        fs::temp_directory_path() /
        ("helix_crash_reporter_test2_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(temp_dir_2);

    // Re-init with new dir (no crash file there)
    cr.shutdown();
    cr.init(temp_dir_2.string());
    REQUIRE_FALSE(cr.has_crash_report());

    // Cleanup second temp dir
    cr.shutdown();
    std::error_code ec;
    fs::remove_all(temp_dir_2, ec);

    // Restore original init for fixture teardown
    cr.init(temp_dir_.string());
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: shutdown clears state",
                 "[crash_reporter]") {
    write_crash_file();
    REQUIRE(cr.has_crash_report());

    cr.shutdown();

    // After shutdown, has_crash_report should return false (no config dir set)
    REQUIRE_FALSE(cr.has_crash_report());

    // Re-init for fixture teardown
    cr.init(temp_dir_.string());
}

// ============================================================================
// Fingerprint & Deduplication [crash_reporter]
// ============================================================================

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: fingerprint matches server-side formula",
                 "[crash_reporter]") {
    write_crash_file(11, "SIGSEGV", "0.9.9", {"0x400abc", "0x400def"});
    auto report = cr.collect_report();
    std::string fp = CrashReporter::fingerprint(report);
    REQUIRE(fp == "SIGSEGV/0.9.9/0x400abc");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: fingerprint uses no-bt when backtrace is empty",
                 "[crash_reporter]") {
    // Write crash file with no backtrace
    std::ofstream ofs((temp_dir_ / "crash.txt").string());
    ofs << "signal:11\nname:SIGSEGV\nversion:1.0.0\ntimestamp:1707350400\nuptime:3600\n";
    ofs.close();

    auto report = cr.collect_report();
    std::string fp = CrashReporter::fingerprint(report);
    REQUIRE(fp == "SIGSEGV/1.0.0/no-bt");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: is_duplicate returns false with empty history",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();

    // Initialize CrashHistory to a fresh temp dir
    helix::CrashHistory::instance().shutdown();
    helix::CrashHistory::instance().init(temp_dir_.string());

    REQUIRE_FALSE(cr.is_duplicate(report));

    helix::CrashHistory::instance().shutdown();
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: is_duplicate returns true when fingerprint matches history",
                 "[crash_reporter]") {
    write_crash_file(11, "SIGSEGV", "0.9.9", {"0x400abc", "0x400def"});
    auto report = cr.collect_report();

    helix::CrashHistory::instance().shutdown();
    helix::CrashHistory::instance().init(temp_dir_.string());

    // Add matching entry to history
    helix::CrashHistoryEntry entry;
    entry.fingerprint = "SIGSEGV/0.9.9/0x400abc";
    entry.signal_name = "SIGSEGV";
    entry.app_version = "0.9.9";
    entry.sent_via = "crash_reporter";
    helix::CrashHistory::instance().add_entry(entry);

    REQUIRE(cr.is_duplicate(report));

    helix::CrashHistory::instance().shutdown();
}

// ============================================================================
// Phase 2: Fault Info & Register State in CrashReport [crash_reporter]
// ============================================================================

/// Helper to write a V2 crash file with fault/register fields
void write_crash_file_v2(const fs::path& dir, int signal = 11, const std::string& name = "SIGSEGV",
                         const std::string& version = "0.9.18",
                         const std::string& fault_addr = "0x00000000", int fault_code = 1,
                         const std::string& fault_code_name = "SEGV_MAPERR",
                         const std::vector<std::string>& bt = {"0x920bac", "0xf7101290"}) {
    std::string crash_path = (dir / "crash.txt").string();
    std::ofstream ofs(crash_path);
    ofs << "signal:" << signal << "\n";
    ofs << "name:" << name << "\n";
    ofs << "version:" << version << "\n";
    ofs << "timestamp:1707350400\n";
    ofs << "uptime:3174\n";
    if (!fault_addr.empty())
        ofs << "fault_addr:" << fault_addr << "\n";
    if (fault_code >= 0)
        ofs << "fault_code:" << fault_code << "\n";
    if (!fault_code_name.empty())
        ofs << "fault_code_name:" << fault_code_name << "\n";
    ofs << "reg_pc:0x00920bac\n";
    ofs << "reg_sp:0xbe8ff420\n";
    ofs << "reg_lr:0x0091a3c0\n";
    for (const auto& addr : bt) {
        ofs << "bt:" << addr << "\n";
    }
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: collect_report includes fault address",
                 "[crash_reporter]") {
    write_crash_file_v2(temp_dir_);
    auto report = cr.collect_report();
    REQUIRE(report.fault_addr == "0x00000000");
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: collect_report includes fault code info",
                 "[crash_reporter]") {
    write_crash_file_v2(temp_dir_, 11, "SIGSEGV", "0.9.18", "0xdeadbeef", 2, "SEGV_ACCERR");
    auto report = cr.collect_report();
    REQUIRE(report.fault_code == 2);
    REQUIRE(report.fault_code_name == "SEGV_ACCERR");
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: collect_report includes register state",
                 "[crash_reporter]") {
    write_crash_file_v2(temp_dir_);
    auto report = cr.collect_report();
    REQUIRE(report.reg_pc == "0x00920bac");
    REQUIRE(report.reg_sp == "0xbe8ff420");
    REQUIRE(report.reg_lr == "0x0091a3c0");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report handles old format without fault fields",
                 "[crash_reporter]") {
    write_crash_file(); // Old format without fault fields
    auto report = cr.collect_report();
    REQUIRE(report.signal == 11);
    REQUIRE(report.fault_addr.empty());
    REQUIRE(report.fault_code == 0);
    REQUIRE(report.fault_code_name.empty());
    REQUIRE(report.reg_pc.empty());
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json includes fault and register fields",
                 "[crash_reporter]") {
    write_crash_file_v2(temp_dir_);
    auto report = cr.collect_report();
    json j = cr.report_to_json(report);

    REQUIRE(j.contains("fault_addr"));
    REQUIRE(j["fault_addr"] == "0x00000000");
    REQUIRE(j.contains("fault_code"));
    REQUIRE(j["fault_code"] == 1);
    REQUIRE(j.contains("fault_code_name"));
    REQUIRE(j["fault_code_name"] == "SEGV_MAPERR");
    REQUIRE(j.contains("registers"));
    REQUIRE(j["registers"].contains("pc"));
    REQUIRE(j["registers"]["pc"] == "0x00920bac");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json omits fault fields when absent",
                 "[crash_reporter]") {
    write_crash_file(); // Old format
    auto report = cr.collect_report();
    json j = cr.report_to_json(report);

    REQUIRE_FALSE(j.contains("fault_addr"));
    REQUIRE_FALSE(j.contains("fault_code"));
    REQUIRE_FALSE(j.contains("registers"));
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_text includes fault and register info",
                 "[crash_reporter]") {
    write_crash_file_v2(temp_dir_);
    auto report = cr.collect_report();
    std::string text = cr.report_to_text(report);

    REQUIRE(text.find("SEGV_MAPERR") != std::string::npos);
    REQUIRE(text.find("0x00000000") != std::string::npos);
    REQUIRE(text.find("0x00920bac") != std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: generate_github_url includes fault info",
                 "[crash_reporter]") {
    write_crash_file_v2(temp_dir_);
    auto report = cr.collect_report();
    std::string url = cr.generate_github_url(report);

    // URL should mention the fault type
    REQUIRE(url.find("SEGV_MAPERR") != std::string::npos);
    // Still under 2000 chars
    REQUIRE(url.size() <= 2000);
}

// ============================================================================
// Phase 3: Stack Dump, Extra Registers, Full Memory Map [crash_reporter]
// ============================================================================

/// Helper to write a V3 crash file with stack dump, extra registers, and memory map
void write_crash_file_v3(const fs::path& dir) {
    std::string crash_path = (dir / "crash.txt").string();
    std::ofstream ofs(crash_path);
    ofs << "signal:11\n";
    ofs << "name:SIGSEGV\n";
    ofs << "version:0.98.6\n";
    ofs << "timestamp:1710451217\n";
    ofs << "uptime:65\n";
    ofs << "fault_addr:0x62\n";
    ofs << "fault_code:1\n";
    ofs << "fault_code_name:SEGV_MAPERR\n";
    ofs << "reg_pc:0xb1e9b2ec\n";
    ofs << "reg_sp:0xb1c6b070\n";
    ofs << "reg_lr:0xb1ddd180\n";
    ofs << "reg_r0:0x00000000\n";
    ofs << "reg_r1:0x00000062\n";
    ofs << "reg_r4:0x009a1234\n";
    ofs << "reg_fp:0xb1c6b0a0\n";
    ofs << "load_base:0x0\n";
    ofs << "queue_callback:discovery_complete\n";
    ofs << "bt:0xb1e9b2ec\n";
    ofs << "bt:0xb1ddd180\n";
    ofs << "bt:0x14508a\n";
    ofs << "bt:0x52d990\n";
    ofs << "stack_base:0xb1c6b070\n";
    ofs << "stk:0x009a1234\n";
    ofs << "stk:0x00144bd0\n";
    ofs << "stk:0xb1ddd180\n";
    ofs << "stk:0x000be16c\n";
    ofs << "map:00010000-0057c000 r-xp 00000000 b3:02 1234 /opt/helixscreen/helix-screen\n";
    ofs << "map:0057c000-009e9000 rw-p 0056c000 b3:02 1234 /opt/helixscreen/helix-screen\n";
    ofs << "map:b1b6a000-b1f6a000 rw-p 00000000 00:00 0 [stack:1234]\n";
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report extracts stack_dump and stack_base",
                 "[crash_reporter]") {
    write_crash_file_v3(temp_dir_);
    auto report = cr.collect_report();
    REQUIRE(report.stack_base == "0xb1c6b070");
    REQUIRE(report.stack_dump.size() == 4);
    REQUIRE(report.stack_dump[0] == "0x009a1234");
    REQUIRE(report.stack_dump[1] == "0x00144bd0");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report extracts extra ARM32 registers",
                 "[crash_reporter]") {
    write_crash_file_v3(temp_dir_);
    auto report = cr.collect_report();
    REQUIRE_FALSE(report.extra_registers.empty());
    bool found_r0 = false;
    for (const auto& [name, value] : report.extra_registers) {
        if (name == "r0") {
            found_r0 = true;
            REQUIRE(value == "0x00000000");
        }
    }
    REQUIRE(found_r0);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json includes stack_dump and extra_registers",
                 "[crash_reporter]") {
    write_crash_file_v3(temp_dir_);
    auto report = cr.collect_report();
    json j = cr.report_to_json(report);

    REQUIRE(j.contains("stack_base"));
    REQUIRE(j["stack_base"] == "0xb1c6b070");
    REQUIRE(j.contains("stack_dump"));
    REQUIRE(j["stack_dump"].is_array());
    REQUIRE(j["stack_dump"].size() == 4);
    REQUIRE(j.contains("extra_registers"));
    REQUIRE(j["extra_registers"].contains("r0"));
    REQUIRE(j["extra_registers"]["r0"] == "0x00000000");
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: report_to_json includes all memory map lines not just r-xp",
                 "[crash_reporter]") {
    write_crash_file_v3(temp_dir_);
    auto report = cr.collect_report();
    json j = cr.report_to_json(report);

    REQUIRE(j.contains("memory_map"));
    REQUIRE(j["memory_map"].size() == 3);
}

// ============================================================================
// Heap snapshot clock plausibility
// ============================================================================
//
// The snapshot is taken by the running process, so its age can never exceed the
// process uptime. Bundle ED2YC336 reported 120036989ms (33.3h) against a 9.8h
// uptime and those heap figures were read as real data. The age alone cannot be
// diagnosed, so the raw stamps it was derived from now ship alongside it.

TEST_CASE("heap_snapshot_age_is_plausible accepts a normal fresh snapshot",
          "[crash_reporter][heap_clock]") {
    // Refresh runs every 10s, so a real age is small against any uptime.
    REQUIRE(heap_snapshot_age_is_plausible(17, 35390));
    REQUIRE(heap_snapshot_age_is_plausible(9998, 35390));
    REQUIRE(heap_snapshot_age_is_plausible(0, 1));
}

TEST_CASE("heap_snapshot_age_is_plausible rejects an age older than the process",
          "[crash_reporter][heap_clock]") {
    // The ED2YC336 numbers.
    REQUIRE_FALSE(heap_snapshot_age_is_plausible(120036989, 35390));
}

TEST_CASE("heap_snapshot_age_is_plausible tolerates second-truncated uptime",
          "[crash_reporter][heap_clock]") {
    // uptime is whole seconds, so an age a shade over uptime*1000 is rounding,
    // not corruption. Both sides of the slack boundary.
    REQUIRE(heap_snapshot_age_is_plausible(10 * 1000 + 1999, 10));
    REQUIRE_FALSE(heap_snapshot_age_is_plausible(10 * 1000 + 2001, 10));
}

TEST_CASE("heap_snapshot_age_is_plausible rejects a negative age", "[crash_reporter][heap_clock]") {
    REQUIRE_FALSE(heap_snapshot_age_is_plausible(-1, 3600));
}

TEST_CASE("heap_snapshot_age_is_plausible passes when there is no uptime to check",
          "[crash_reporter][heap_clock]") {
    // An absent/zero uptime gives us nothing to contradict — don't cry wolf.
    REQUIRE(heap_snapshot_age_is_plausible(120036989, 0));
    REQUIRE(heap_snapshot_age_is_plausible(500, -1));
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: collect_report parses the raw heap snapshot stamps",
                 "[crash_reporter][heap_clock]") {
    std::ofstream ofs((temp_dir_ / "crash.txt").string());
    ofs << "signal:6\nname:SIGABRT\nversion:0.99.100\ntimestamp:1785539401\nuptime:35390\n";
    ofs << "heap_snapshot_age_ms:120036989\n";
    ofs << "heap_snapshot_ts_ms:4288155000\n";
    ofs << "heap_mono_ms_now:113190736\n";
    ofs << "heap_rss_kb:96912\n";
    ofs.close();

    auto report = cr.collect_report();
    REQUIRE(report.heap.present);
    REQUIRE(report.heap.age_ms == 120036989);
    REQUIRE(report.heap.snapshot_ts_ms == 4288155000L);
    REQUIRE(report.heap.mono_ms_now == 113190736);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: an impossible heap age is called out as a monotonic wrap",
                 "[crash_reporter][heap_clock]") {
    // ts ahead of the crash clock is only reachable by the low 32 bits folding.
    std::ofstream ofs((temp_dir_ / "crash.txt").string());
    ofs << "signal:6\nname:SIGABRT\nversion:0.99.100\ntimestamp:1785539401\nuptime:35390\n";
    ofs << "heap_snapshot_age_ms:120036989\n";
    ofs << "heap_snapshot_ts_ms:4288155000\n";
    ofs << "heap_mono_ms_now:113190736\n";
    ofs << "heap_rss_kb:96912\n";
    ofs.close();

    auto report = cr.collect_report();
    const std::string text = cr.report_to_text(report);
    INFO(text);
    REQUIRE(text.find("WARNING") != std::string::npos);
    REQUIRE(text.find("exceeds process uptime") != std::string::npos);
    REQUIRE(text.find("monotonic wrap") != std::string::npos);
    REQUIRE(text.find("refresh stalled") == std::string::npos);

    const json j = cr.report_to_json(report);
    REQUIRE(j["heap"]["age_plausible"] == false);
    REQUIRE(j["heap"]["snapshot_ts_ms"] == 4288155000L);
    REQUIRE(j["heap"]["mono_ms_now"] == 113190736);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: an impossible heap age with ts behind now reads as a stall",
                 "[crash_reporter][heap_clock]") {
    // Same impossibility, other cause: the 10s refresh simply stopped running.
    std::ofstream ofs((temp_dir_ / "crash.txt").string());
    ofs << "signal:6\nname:SIGABRT\nversion:0.99.100\ntimestamp:1785539401\nuptime:100\n";
    ofs << "heap_snapshot_age_ms:500000\n";
    ofs << "heap_snapshot_ts_ms:1000\n";
    ofs << "heap_mono_ms_now:501000\n";
    ofs << "heap_rss_kb:96912\n";
    ofs.close();

    auto report = cr.collect_report();
    const std::string text = cr.report_to_text(report);
    INFO(text);
    REQUIRE(text.find("refresh stalled") != std::string::npos);
    REQUIRE(text.find("monotonic wrap") == std::string::npos);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: a plausible heap age produces no warning at all",
                 "[crash_reporter][heap_clock]") {
    // The quiet half of the contract — a check that fires on healthy data is
    // worse than no check.
    std::ofstream ofs((temp_dir_ / "crash.txt").string());
    ofs << "signal:6\nname:SIGABRT\nversion:0.99.100\ntimestamp:1785539401\nuptime:35390\n";
    ofs << "heap_snapshot_age_ms:17\n";
    ofs << "heap_snapshot_ts_ms:113190719\n";
    ofs << "heap_mono_ms_now:113190736\n";
    ofs << "heap_rss_kb:96912\n";
    ofs.close();

    auto report = cr.collect_report();
    const std::string text = cr.report_to_text(report);
    INFO(text);
    REQUIRE(text.find("WARNING") == std::string::npos);
    REQUIRE(text.find("not trustworthy") == std::string::npos);
    REQUIRE(cr.report_to_json(report)["heap"]["age_plausible"] == true);
}
