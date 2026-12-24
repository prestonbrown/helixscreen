// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// helix::logs, the log tail CrashReporter and DebugBundleCollector share. The real journalctl
// path is checked on a device.

#include "system/log_collector.h"
#include "test_helpers/flashforge_layout_fixture.h"
#include "test_helpers/unique_temp_dir.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

using helix::test::make_flashforge_layout;

namespace {

struct TempDirGuard {
    fs::path path;
    TempDirGuard() {
        path = helix::test::unique_temp_dir("helix-logs-test");
        fs::create_directories(path);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
        out.push_back(line);
    return out;
}

TEST_CASE("helix::logs::tail_syslog_from returns every line intact across chunk boundaries",
          "[log_collector][syslog_tail]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    constexpr int kEntries = 4000;
    {
        std::ofstream ofs(path);
        for (int i = 0; i < kEntries; ++i)
            ofs << "Apr 18 03:48:31 host helix-screen[7]: entry-" << i << "-end\n";
    }

    const auto lines = split_lines(helix::logs::tail_syslog_from({path.string()}, kEntries));

    REQUIRE(lines.size() == static_cast<size_t>(kEntries));
    for (int i = 0; i < kEntries; ++i) {
        const std::string want = "helix-screen[7]: entry-" + std::to_string(i) + "-end";
        REQUIRE(lines[static_cast<size_t>(i)].find(want) != std::string::npos);
        REQUIRE(lines[static_cast<size_t>(i)].find("Apr 18") == 0);
    }
}

TEST_CASE("helix::logs::tail_syslog_from keeps a line longer than a chunk whole",
          "[log_collector][syslog_tail]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    const std::string payload(200 * 1024, 'p');
    {
        std::ofstream ofs(path);
        ofs << "Apr 18 03:48:31 host helix-screen[7]: first\n"
            << "Apr 18 03:48:32 host helix-screen[7]: " << payload << "\n"
            << "Apr 18 03:48:33 host helix-screen[7]: last"; // no trailing newline
    }

    const auto lines = split_lines(helix::logs::tail_syslog_from({path.string()}, 10));

    REQUIRE(lines.size() == 3);
    CHECK(lines[1] == "Apr 18 03:48:32 host helix-screen[7]: " + payload);
    CHECK(lines[2].find("last") != std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_before stops at the end of a large file",
          "[log_collector][syslog_tail][slow]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "2026-12-12T00:00:01+00:00 host helix-screen[7]: ancient-entry\n";
        const std::string filler(120, 'x');
        for (int i = 0; i < 120000; ++i)
            ofs << "2026-12-12T00:00:02+00:00 host kernel: " << filler << "\n";
        ofs << "2026-12-12T00:00:03+00:00 host helix-screen[7]: recent-entry\n";
    }
    const long long now = static_cast<long long>(std::time(nullptr));

    const auto result = helix::logs::tail_syslog_before({path.string()}, 50, now, now);

    CHECK(result.find("recent-entry") != std::string::npos);
    CHECK(result.find("ancient-entry") == std::string::npos);
}

TEST_CASE("helix::logs::default_file_paths gates the AD5X mod_data logs on the layout",
          "[log_collector]") {
    // The mod_data cascade entries (app log + init-script stdout redirect, in
    // both bind-mount spellings) belong on hosts that carry an AD5X mod tree —
    // ZMOD or Forge-X — and nowhere else. On a plain host they were dead stat
    // probes pointing at paths no helix install ever wrote.
    constexpr std::array<const char*, 4> mod_data_paths = {
        "/opt/config/mod_data/log/helix.log",
        "/usr/data/config/mod_data/log/helix.log",
        "/opt/config/mod_data/log/helixscreen.log",
        "/usr/data/config/mod_data/log/helixscreen.log",
    };
    auto has_all = [&](const std::vector<std::string>& paths) {
        for (const char* want : mod_data_paths) {
            if (std::find(paths.begin(), paths.end(), want) == paths.end())
                return false;
        }
        return true;
    };

    TempDirGuard tmp;
    REQUIRE(has_all(
        helix::logs::default_file_paths(make_flashforge_layout(tmp.path, "zmod-prog").string())));
    REQUIRE(has_all(
        helix::logs::default_file_paths(make_flashforge_layout(tmp.path, "zmod-marker").string())));
    REQUIRE(has_all(
        helix::logs::default_file_paths(make_flashforge_layout(tmp.path, "forgex").string())));

    auto plain =
        helix::logs::default_file_paths(make_flashforge_layout(tmp.path, "plain").string());
    for (const char* absent : mod_data_paths) {
        REQUIRE(std::find(plain.begin(), plain.end(), absent) == plain.end());
    }
    // Everything a plain host legitimately has is still there.
    REQUIRE(std::find(plain.begin(), plain.end(), "/var/log/helix-screen.log") != plain.end());
    REQUIRE(std::find(plain.begin(), plain.end(), "/tmp/helixscreen.log") != plain.end());
}

TEST_CASE("helix::logs::default_file_paths honors XDG_DATA_HOME when set", "[log_collector]") {
    setenv("XDG_DATA_HOME", "/custom/xdg", 1);
    auto paths = helix::logs::default_file_paths();
    unsetenv("XDG_DATA_HOME");

    bool found = false;
    for (const auto& p : paths) {
        if (p == "/custom/xdg/helix-screen/helix.log") {
            found = true;
            break;
        }
    }
    REQUIRE(found);
}

TEST_CASE("helix::logs::tail_syslog_from can leave out the processes it is given",
          "[log_collector][oom_kill]") {
    // After the OOM killer took the app, the restarted one's bundle carries the
    // dead run's lines: its own are already in the ring-buffer log tail.
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "Dec  4 15:00:01 host helix-screen[30015]: [PrintHealth] rss=33MB\n"
            << "Dec  4 15:33:01 host helix-watchdog[30014]: Child killed by signal 9\n"
            << "Dec  4 15:33:30 host helix-screen[1696]: [Watchdog] Launching\n"
            << "Dec  4 15:33:31 host helix-screen[5570]: [Application] init\n"
            << "Dec  4 15:33:32 host helix-screen[55700]: other run\n"
            << "Dec  4 15:33:33 host systemd[1]: Started helix-screen.service\n"
            << "Dec  4 15:33:34 host sudo: user : COMMAND=/usr/bin/helix-screen-tool\n";
    }

    const auto result = helix::logs::tail_syslog_from({path.string()}, 100, {5570, 1696});
    CHECK(result.find("helix-screen[30015]") != std::string::npos);
    CHECK(result.find("helix-watchdog[30014]") != std::string::npos);
    CHECK(result.find("helix-screen[55700]") != std::string::npos);
    CHECK(result.find("helix-screen[5570]:") == std::string::npos);
    CHECK(result.find("[1696]:") == std::string::npos);
    // Only our processes' own lines, not other daemons' lines about them.
    CHECK(result.find("systemd[1]") == std::string::npos);
    CHECK(result.find("sudo") == std::string::npos);
}

TEST_CASE("helix::logs::dead_run_boot goes by boot_id, the clock only without one",
          "[log_collector][oom_kill]") {
    using helix::logs::DeadRun;
    const char* a = "0f2c1b8e-1111-4222-8333-944455556666";
    const char* b = "7d9e0a1c-aaaa-4bbb-8ccc-dddddddddddd";
    struct Row {
        const char* name;
        const char* record;
        const char* current;
        long long crash, now;
        double uptime;
        DeadRun want;
    };
    const Row rows[] = {
        // NTP after a board without an RTC came up with last shutdown's time.
        {"same boot, clock stepped back", a, a, 1797030013, 1797029000, 30.0, DeadRun::ThisBoot},
        {"another boot, crash after its start by the clock", a, b, 1797030113, 1797030120, 30.0,
         DeadRun::PreviousBoot},
        {"record without boot_id, before this boot", "", b, 1797030013, 1797030120, 30.0,
         DeadRun::PreviousBoot},
        {"record without boot_id, this boot", "", b, 1797030013, 1797030120, 1600.0,
         DeadRun::ThisBoot},
        {"no boot_id here", a, "", 1797030013, 1797030120, 30.0, DeadRun::PreviousBoot},
        {"crash time unknown", "", b, -1, 1797030120, 30.0, DeadRun::ThisBoot},
        {"uptime unknown", "", b, 1797030013, 1797030120, -1.0, DeadRun::ThisBoot},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::logs::dead_run_boot(row.record, row.current, row.crash, row.now, row.uptime) ==
              row.want);
    }
}

namespace {

std::string syslog_stamp(long long epoch, const char* fmt) {
    const std::time_t t = static_cast<std::time_t>(epoch);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[64];
    std::strftime(buf, sizeof(buf), fmt, &tm);
    return buf;
}

} // namespace

TEST_CASE("helix::logs::syslog_line_epoch reads BSD and RFC 5424 stamps as local time",
          "[log_collector][oom_kill]") {
    const long long now = 1797030120;
    const long long then = now - 3600;
    // strftime's %b follows the C locale the test runs in: English month names.
    CHECK(helix::logs::syslog_line_epoch(syslog_stamp(then, "%b %e %H:%M:%S") + " host x: y",
                                         now) == then);
    CHECK(helix::logs::syslog_line_epoch(
              syslog_stamp(then, "%Y-%m-%dT%H:%M:%S") + ".123456+01:00 host x: y", now) == then);
    // A BSD stamp has no year: one that would be in the future is last year's.
    const long long last_year = now - 200LL * 86400;
    const auto got =
        helix::logs::syslog_line_epoch(syslog_stamp(last_year, "%b %e %H:%M:%S") + " h", now);
    REQUIRE(got);
    CHECK(*got <= now);
    CHECK_FALSE(helix::logs::syslog_line_epoch("[  12.3] kernel line", now));
    CHECK_FALSE(helix::logs::syslog_line_epoch("Dez 12 00:01:51 host x", now));
}

TEST_CASE("helix::logs::tail_syslog_before keeps only lines from before this boot",
          "[log_collector][oom_kill]") {
    // On a sysvinit board pids repeat across boots: the stamp, not the pid, says which
    // boot a line belongs to.
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    const long long boot = 1797030090;
    const long long now = boot + 30;
    {
        std::ofstream ofs(path);
        ofs << syslog_stamp(boot - 90, "%b %e %H:%M:%S") << " host helix-screen[812]: dead run\n"
            << syslog_stamp(boot - 80, "%b %e %H:%M:%S")
            << " host helix-watchdog[811]: Child killed by signal 9\n"
            << syslog_stamp(boot + 5, "%b %e %H:%M:%S") << " host helix-screen[812]: new run\n"
            << "garbage helix-screen[1]: no stamp\n";
    }
    const auto result = helix::logs::tail_syslog_before({path.string()}, 100, boot, now);
    CHECK(result.find("dead run") != std::string::npos);
    CHECK(result.find("Child killed by signal 9") != std::string::npos);
    CHECK(result.find("new run") == std::string::npos);
    CHECK(result.find("no stamp") == std::string::npos);
}

TEST_CASE("helix::logs::run_capture_tail_timed runs the command untimed when timeout refuses it",
          "[log_collector][oom_kill]") {
    TempDirGuard tmp;
    // BusyBox before 1.30: `timeout 5 cmd` is a usage error with nothing on stdout.
    const auto old_timeout = tmp.path / "timeout";
    {
        std::ofstream ofs(old_timeout);
        ofs << "#!/bin/sh\necho 'usage: timeout [-t SECS] PROG ARGS' >&2\nexit 1\n";
    }
    fs::permissions(old_timeout, fs::perms::owner_all);
    CHECK(helix::logs::run_capture_tail_timed(old_timeout.string() + " 5 ", "echo journal line", 10,
                                              "test") == "journal line");

    // A timeout that works is used, and a timed command's own empty answer stands.
    const auto good_timeout = tmp.path / "good_timeout";
    {
        std::ofstream ofs(good_timeout);
        ofs << "#!/bin/sh\nshift\nexec \"$@\"\n";
    }
    fs::permissions(good_timeout, fs::perms::owner_all);
    CHECK(helix::logs::run_capture_tail_timed(good_timeout.string() + " 5 ", "echo timed", 10,
                                              "test") == "timed");
    CHECK(helix::logs::run_capture_tail_timed("", "echo untimed", 10, "test") == "untimed");
}
