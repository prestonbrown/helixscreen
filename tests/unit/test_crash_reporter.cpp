// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_crash_reporter.cpp
 * @brief Tests for CrashReporter - crash report collection,
 *        formatting, GitHub URL generation, and file lifecycle.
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

// Friend access keeps test-only knobs out of the CrashReporter API.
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
                          const std::vector<std::string>& bt = {"0x400abc", "0x400def"},
                          long timestamp = 1707350400) {
        std::string crash_path = (temp_dir_ / "crash.txt").string();
        std::ofstream ofs(crash_path);
        ofs << "signal:" << signal << "\n";
        ofs << "name:" << name << "\n";
        ofs << "version:" << version << "\n";
        ofs << "timestamp:" << timestamp << "\n";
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

/// A record with fault info, registers, stack dump and memory map
void write_full_crash_file(const fs::path& dir) {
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
                 "CrashReporter: has_crash_report returns false after consume_crash_file",
                 "[crash_reporter]") {
    write_crash_file();
    REQUIRE(cr.has_crash_report());

    cr.consume_crash_file();
    REQUIRE_FALSE(cr.has_crash_report());
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: a full record parses into every field",
                 "[crash_reporter]") {
    write_full_crash_file(temp_dir_);
    auto report = cr.collect_report();

    CHECK(report.signal == 11);
    CHECK(report.signal_name == "SIGSEGV");
    CHECK(report.app_version == "0.98.6");
    CHECK(report.backtrace ==
          std::vector<std::string>{"0xb1e9b2ec", "0xb1ddd180", "0x14508a", "0x52d990"});
    CHECK(report.fault_addr == "0x62");
    CHECK(report.fault_code == 1);
    CHECK(report.fault_code_name == "SEGV_MAPERR");
    CHECK(report.reg_pc == "0xb1e9b2ec");
    CHECK(report.reg_sp == "0xb1c6b070");
    CHECK(report.reg_lr == "0xb1ddd180");
    CHECK(report.stack_base == "0xb1c6b070");
    REQUIRE(report.stack_dump.size() == 4);
    CHECK(report.stack_dump[0] == "0x009a1234");
    CHECK(report.stack_dump[1] == "0x00144bd0");
    bool found_r0 = false;
    for (const auto& [name, value] : report.extra_registers) {
        if (name == "r0") {
            found_r0 = true;
            CHECK(value == "0x00000000");
        }
    }
    CHECK(found_r0);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: a short record leaves the missing fields empty",
                 "[crash_reporter]") {
    write_crash_file(6, "SIGABRT", "0.9.9", {});
    auto report = cr.collect_report();

    CHECK(report.signal == 6);
    CHECK(report.signal_name == "SIGABRT");
    CHECK(report.app_version == "0.9.9");
    CHECK(report.backtrace.empty());
    CHECK(report.printer_model.empty());
    CHECK(report.klipper_version.empty());
    CHECK(report.fault_addr.empty());
    CHECK(report.fault_code == 0);
    CHECK(report.fault_code_name.empty());
    CHECK(report.reg_pc.empty());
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

// A handler killed mid-write leaves only "signal:". An empty signal_name is what
// keeps Application::run from showing the crash dialog for it.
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

// The session that reports a crash writes its own boot lines to syslog before it
// collects the log tail, so lines stamped after the crash are dropped and
// unparseable lines are kept.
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

// A syslog line carries no year. Each line takes the year that puts it nearest
// the crash. Every line below sits a day or more from the crash, so no timezone
// moves one across it.
TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: syslog lines take the year nearest the crash",
                 "[crash_reporter][log_tail]") {
    struct Row {
        const char* name;
        long crash_time;
        const char* log;
        std::vector<std::string> kept;
        std::vector<std::string> dropped;
    };
    const Row rows[] = {
        {"a January crash keeps December",
         1767326136, // 2026-01-02T03:55:36Z
         "Dec 31 23:59:59 printer helix-screen[100]: pre_crash_december\n"
         "Jan  1 00:00:01 printer helix-screen[100]: pre_crash_january\n"
         "Jan  3 00:00:00 printer helix-screen[100]: post_crash_after_restart\n",
         {"pre_crash_december", "pre_crash_january"},
         {"post_crash_after_restart"}},
        {"a December crash drops January",
         1767096000, // 2025-12-30T12:00:00Z
         "Dec 29 00:00:00 printer helix-screen[100]: pre_crash_december\n"
         "Jan  2 00:00:00 printer helix-screen[100]: post_crash_after_restart\n",
         {"pre_crash_december"},
         {"post_crash_after_restart"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        write_crash_file(11, "SIGSEGV", "0.9.9", {"0x400abc"}, row.crash_time);
        write_log_file(row.log);

        const auto report = cr.collect_report();

        for (const auto& line : row.kept) {
            CHECK(report.log_tail.find(line) != std::string::npos);
        }
        for (const auto& line : row.dropped) {
            CHECK(report.log_tail.find(line) == std::string::npos);
        }
    }
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: the JSON of a full record",
                 "[crash_reporter][bundle]") {
    write_full_crash_file(temp_dir_);
    write_log_file("line one\nline two\nline three\n");
    auto report = cr.collect_report();
    report.debug_bundle_share_code = "ZYZCAT4L";
    const json j = cr.report_to_json(report);

    for (const char* key :
         {"signal", "signal_name", "app_version", "timestamp", "uptime_seconds", "platform",
          "display_backend", "ram_mb", "cpu_cores", "printer_model", "klipper_version"}) {
        INFO(key);
        CHECK(j.contains(key));
    }
    CHECK(j["backtrace"] == json{"0xb1e9b2ec", "0xb1ddd180", "0x14508a", "0x52d990"});
    CHECK(j["log_tail"] == json{"line one", "line two", "line three"});
    CHECK(j["debug_bundle_share_code"] == "ZYZCAT4L");
    CHECK(j["fault_addr"] == "0x62");
    CHECK(j["fault_code"] == 1);
    CHECK(j["fault_code_name"] == "SEGV_MAPERR");
    CHECK(j["registers"]["pc"] == "0xb1e9b2ec");
    CHECK(j["stack_base"] == "0xb1c6b070");
    CHECK(j["stack_dump"].size() == 4);
    CHECK(j["extra_registers"]["r0"] == "0x00000000");
    // Every map line is kept, not only the executable ones.
    CHECK(j["memory_map"].size() == 3);
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: the JSON of a short record omits the optional keys",
                 "[crash_reporter][bundle]") {
    write_crash_file();
    const json j = cr.report_to_json(cr.collect_report());

    CHECK_FALSE(j.contains("debug_bundle_share_code"));
    CHECK_FALSE(j.contains("fault_addr"));
    CHECK_FALSE(j.contains("fault_code"));
    CHECK_FALSE(j.contains("registers"));
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: the text of a full record is readable",
                 "[crash_reporter]") {
    write_full_crash_file(temp_dir_);
    const std::string text = cr.report_to_text(cr.collect_report());

    for (const char* part : {"Signal", "Backtrace", "Version", "SIGSEGV", "11", "0.98.6",
                             "SEGV_MAPERR", "0x62", "0xb1e9b2ec"}) {
        INFO(part);
        CHECK(text.find(part) != std::string::npos);
    }
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: the GitHub URL stays short and names the crash",
                 "[crash_reporter]") {
    std::vector<std::string> huge_bt;
    for (int i = 0; i < 200; i++) {
        huge_bt.push_back("0x" + std::to_string(0x400000 + i));
    }
    write_crash_file(6, "SIGABRT", "1.2.3", huge_bt);
    std::ofstream((temp_dir_ / "crash.txt").string(), std::ios::app)
        << "fault_addr:0x62\nfault_code_name:SEGV_MAPERR\n";
    auto report = cr.collect_report();
    report.board = "creator5-pro";
    const std::string url = cr.generate_github_url(report);

    CHECK(url.find("https://github.com") == 0);
    // Longer URLs are rejected by browsers and QR codes.
    CHECK(url.size() <= 2000);
    for (const char* part : {"SIGABRT", "1.2.3", "SEGV_MAPERR", "creator5-pro"}) {
        INFO(part);
        CHECK(url.find(part) != std::string::npos);
    }
}

TEST_CASE_METHOD(CrashReporterTestFixture, "CrashReporter: save_to_file writes the report text",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();
    const std::string expected_text = cr.report_to_text(report);

    REQUIRE(cr.save_to_file(report));

    std::ifstream ifs((temp_dir_ / "crash_report.txt").string());
    const std::string saved((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
    CHECK(saved == expected_text);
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

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: a report is a duplicate once history holds its fingerprint",
                 "[crash_reporter]") {
    write_crash_file();
    auto report = cr.collect_report();

    helix::CrashHistory::instance().shutdown();
    helix::CrashHistory::instance().init(temp_dir_.string());
    CHECK_FALSE(cr.is_duplicate(report));

    helix::CrashHistoryEntry entry;
    entry.fingerprint = "SIGSEGV/0.9.9/0x400abc";
    entry.signal_name = "SIGSEGV";
    entry.app_version = "0.9.9";
    entry.sent_via = "crash_reporter";
    helix::CrashHistory::instance().add_entry(entry);
    CHECK(cr.is_duplicate(report));

    helix::CrashHistory::instance().shutdown();
}

// The snapshot is taken by the running process, so its age can never exceed the
// process uptime. The raw stamps it derives from ship with it.

TEST_CASE("heap_snapshot_age_is_plausible: an age cannot exceed the process uptime",
          "[crash_reporter][heap_clock]") {
    struct Row {
        long long age_ms;
        long uptime_sec;
        bool plausible;
    };
    const Row rows[] = {
        {17, 35390, true},
        {0, 1, true},
        {120036989, 35390, false},
        // uptime is whole seconds, so a shade over uptime*1000 is rounding
        {10 * 1000 + 1999, 10, true},
        {10 * 1000 + 2001, 10, false},
        {-1, 3600, false},
        // no uptime to contradict
        {120036989, 0, true},
        {500, -1, true},
    };
    for (const Row& row : rows) {
        CAPTURE(row.age_ms, row.uptime_sec);
        CHECK(heap_snapshot_age_is_plausible(row.age_ms, row.uptime_sec) == row.plausible);
    }
}

TEST_CASE_METHOD(CrashReporterTestFixture,
                 "CrashReporter: an impossible heap age is called out with its cause",
                 "[crash_reporter][heap_clock]") {
    struct Row {
        const char* name;
        const char* uptime;
        long age_ms;
        long ts_ms;
        long now_ms;
        bool plausible;
        const char* cause; // nullptr: no warning
    };
    const Row rows[] = {
        // ts ahead of the crash clock is only reachable by the low 32 bits folding.
        {"wrap", "35390", 120036989, 4288155000L, 113190736, false, "monotonic wrap"},
        {"the 10s refresh stopped", "100", 500000, 1000, 501000, false, "refresh stalled"},
        {"healthy", "35390", 17, 113190719, 113190736, true, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        {
            std::ofstream ofs((temp_dir_ / "crash.txt").string());
            ofs << "signal:6\nname:SIGABRT\nversion:0.99.100\ntimestamp:1785539401\n";
            ofs << "uptime:" << row.uptime << "\n";
            ofs << "heap_snapshot_age_ms:" << row.age_ms << "\n";
            ofs << "heap_snapshot_ts_ms:" << row.ts_ms << "\n";
            ofs << "heap_mono_ms_now:" << row.now_ms << "\n";
            ofs << "heap_rss_kb:96912\n";
        }
        const auto report = cr.collect_report();
        const std::string text = cr.report_to_text(report);
        INFO(text);
        const json heap = cr.report_to_json(report)["heap"];
        CHECK(heap["age_plausible"] == row.plausible);
        CHECK(heap["snapshot_ts_ms"] == row.ts_ms);
        CHECK(heap["mono_ms_now"] == row.now_ms);
        if (row.cause == nullptr) {
            CHECK(text.find("WARNING") == std::string::npos);
            CHECK(text.find("not trustworthy") == std::string::npos);
            continue;
        }
        CHECK(text.find("WARNING") != std::string::npos);
        CHECK(text.find("exceeds process uptime") != std::string::npos);
        CHECK(text.find(row.cause) != std::string::npos);
        const bool wrap = std::string(row.cause) == "monotonic wrap";
        CHECK(text.find(wrap ? "refresh stalled" : "monotonic wrap") == std::string::npos);
    }
}
