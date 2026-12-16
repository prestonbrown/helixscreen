// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests for helix::logs — the unified log-tail helper shared by CrashReporter
// and DebugBundleCollector. Covers file reads, syslog filtering, the cascade
// ordering (file → syslog → journal), and empty-source fallback. Does not
// exercise the real journalctl path — that's validated on-device.

#include "system/log_collector.h"
#include "test_helpers/flashforge_layout_fixture.h"
#include "test_helpers/unique_temp_dir.h"

#include <algorithm>
#include <array>
#include <chrono>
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

void write_lines(const fs::path& p, int n, const std::string& prefix = "line") {
    std::ofstream ofs(p);
    for (int i = 1; i <= n; ++i) {
        ofs << prefix << " " << i << "\n";
    }
}

} // namespace

// tail_file()

TEST_CASE("helix::logs::tail_file returns last N lines", "[log_collector]") {
    TempDirGuard tmp;
    auto log = tmp.path / "helix.log";
    write_lines(log, 100);

    auto result = helix::logs::tail_file({log.string()}, 10);
    REQUIRE_FALSE(result.empty());
    REQUIRE(result.find("line 100") != std::string::npos);
    REQUIRE(result.find("line 91") != std::string::npos);
    // First-ten should not leak in
    REQUIRE(result.find("line 10\n") == std::string::npos);
}

TEST_CASE("helix::logs::tail_file handles file shorter than N", "[log_collector]") {
    TempDirGuard tmp;
    auto log = tmp.path / "small.log";
    write_lines(log, 3);

    auto result = helix::logs::tail_file({log.string()}, 50);
    REQUIRE(result.find("line 1") != std::string::npos);
    REQUIRE(result.find("line 3") != std::string::npos);
}

TEST_CASE("helix::logs::tail_file tries paths in order", "[log_collector]") {
    TempDirGuard tmp;
    auto fallback = tmp.path / "fallback.log";
    write_lines(fallback, 5, "fb");

    // First path missing, second present — function should use the second.
    auto result =
        helix::logs::tail_file({(tmp.path / "missing.log").string(), fallback.string()}, 10);
    REQUIRE(result.find("fb 1") != std::string::npos);
    REQUIRE(result.find("fb 5") != std::string::npos);
}

TEST_CASE("helix::logs::tail_file returns empty when no path readable", "[log_collector]") {
    auto result = helix::logs::tail_file({"/nonexistent/one.log", "/nonexistent/two.log"}, 10);
    REQUIRE(result.empty());
}

TEST_CASE("helix::logs::tail_file picks newest mtime, not list order", "[log_collector]") {
    // Regression for #981: an AD5X debug bundle shipped a month-old log because
    // a stale leftover sat at a higher-priority path and won by list position.
    // Freshness must decide, not order.
    TempDirGuard tmp;
    auto stale = tmp.path / "stale.log";
    auto fresh = tmp.path / "fresh.log";
    write_lines(stale, 5, "stale");
    write_lines(fresh, 5, "fresh");

    auto now = fs::file_time_type::clock::now();
    fs::last_write_time(stale, now - std::chrono::hours(48));
    fs::last_write_time(fresh, now);

    // `stale` is FIRST in the list but must lose to the fresher file.
    helix::logs::TailSource source;
    auto result = helix::logs::tail_file({stale.string(), fresh.string()}, 10, &source);
    REQUIRE(result.find("fresh 5") != std::string::npos);
    REQUIRE(result.find("stale") == std::string::npos);
    // The caller is told which file it got, to label a fallback log.
    CHECK(source.path == fresh.string());
    CHECK(source.modified > 0);
}

TEST_CASE("helix::logs::tail_file falls through unreadable newest to next freshest",
          "[log_collector]") {
    // The freshest path exists but is empty (size 0); selection must skip it and
    // fall back to the next-freshest file with real content rather than return
    // empty.
    TempDirGuard tmp;
    auto older = tmp.path / "older.log";
    auto empty_fresh = tmp.path / "empty.log";
    write_lines(older, 4, "older");
    { std::ofstream ofs(empty_fresh); } // newest mtime, zero bytes

    auto now = fs::file_time_type::clock::now();
    fs::last_write_time(older, now - std::chrono::hours(2));
    fs::last_write_time(empty_fresh, now);

    auto result = helix::logs::tail_file({empty_fresh.string(), older.string()}, 10);
    REQUIRE(result.find("older 4") != std::string::npos);
}

TEST_CASE("helix::logs::tail_file returns empty when file is empty", "[log_collector]") {
    TempDirGuard tmp;
    auto empty = tmp.path / "empty.log";
    { std::ofstream ofs(empty); }
    auto result = helix::logs::tail_file({empty.string()}, 10);
    REQUIRE(result.empty());
}

// tail_syslog_from() — the filter logic under test. tail_syslog() itself just
// forwards to tail_syslog_from with /var/log/{messages,syslog} — an integration
// detail we don't try to exercise from unit tests.

TEST_CASE("helix::logs::tail_syslog_from keeps only helix-screen lines", "[log_collector]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "Apr 18 03:48:30 host kernel: unrelated kernel message\n"
            << "Apr 18 03:48:31 host systemd[1]: Started helix-screen.service\n"
            << "Apr 18 03:48:32 host helix-screen[1234]: [Application] init\n"
            << "Apr 18 03:48:33 host sshd[1200]: accepted login\n"
            << "Apr 18 03:48:34 host helix-watchdog[99]: restart\n"
            << "Apr 18 03:48:35 host helix-splash[42]: shown\n";
    }

    auto result = helix::logs::tail_syslog_from({path.string()}, 100);

    REQUIRE(result.find("helix-screen[1234]") != std::string::npos);
    REQUIRE(result.find("helix-watchdog[99]") != std::string::npos);
    REQUIRE(result.find("helix-splash[42]") != std::string::npos);
    // "helix-screen.service" mentions the identifier via systemd — that's
    // intentional (startup/stop events are useful context).
    REQUIRE(result.find("Started helix-screen.service") != std::string::npos);
    REQUIRE(result.find("unrelated kernel message") == std::string::npos);
    REQUIRE(result.find("sshd") == std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_from bounds output to num_lines", "[log_collector]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        for (int i = 1; i <= 50; ++i) {
            ofs << "Apr 18 03:48:" << i << " host helix-screen[1]: entry " << i << "\n";
        }
    }

    auto result = helix::logs::tail_syslog_from({path.string()}, 5);

    // Last 5 helix-screen entries: 46, 47, 48, 49, 50
    REQUIRE(result.find("entry 50") != std::string::npos);
    REQUIRE(result.find("entry 46") != std::string::npos);
    REQUIRE(result.find("entry 45") == std::string::npos);
    REQUIRE(result.find("entry 1\n") == std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_from falls through missing files", "[log_collector]") {
    TempDirGuard tmp;
    auto real = tmp.path / "syslog";
    {
        std::ofstream ofs(real);
        ofs << "Apr 18 10:00:00 host helix-screen[1]: present\n";
    }

    auto result =
        helix::logs::tail_syslog_from({(tmp.path / "missing.log").string(), real.string()}, 10);
    REQUIRE(result.find("present") != std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_from returns empty when no path readable", "[log_collector]") {
    auto result = helix::logs::tail_syslog_from({"/nonexistent/a", "/nonexistent/b"}, 10);
    REQUIRE(result.empty());
}

TEST_CASE("helix::logs::tail_syslog_from returns empty when no matching lines", "[log_collector]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "Apr 18 03:48:31 host kernel: nothing to see\n"
            << "Apr 18 03:48:32 host sshd: login\n";
    }
    auto result = helix::logs::tail_syslog_from({path.string()}, 10);
    REQUIRE(result.empty());
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
        out.push_back(line);
    return out;
}

TEST_CASE("helix::logs::tail_syslog_from finds the last lines of a large file",
          "[log_collector][syslog_tail]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        for (int i = 0; i < 20000; ++i)
            ofs << "Apr 18 03:48:31 host kernel: filler line number " << i << "\n";
        for (int i = 1; i <= 3; ++i)
            ofs << "Apr 18 03:50:0" << i << " host helix-screen[7]: tail " << i << "\n";
    }

    const auto lines = split_lines(helix::logs::tail_syslog_from({path.string()}, 10));

    REQUIRE(lines.size() == 3);
    CHECK(lines[0].find("tail 1") != std::string::npos);
    CHECK(lines[1].find("tail 2") != std::string::npos);
    CHECK(lines[2].find("tail 3") != std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_from does not read matches far beyond its byte budget",
          "[log_collector][syslog_tail][slow]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "Apr 18 03:00:00 host helix-screen[7]: ancient-entry\n";
        const std::string filler(120, 'x');
        // Far more than any sensible scan budget.
        for (int i = 0; i < 120000; ++i)
            ofs << "Apr 18 03:48:31 host kernel: " << filler << "\n";
        ofs << "Apr 18 04:00:00 host helix-screen[7]: recent-entry\n";
    }

    const auto result = helix::logs::tail_syslog_from({path.string()}, 50);

    CHECK(result.find("recent-entry") != std::string::npos);
    CHECK(result.find("ancient-entry") == std::string::npos);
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
            << "Apr 18 03:48:33 host helix-screen[7]: last\n";
    }

    const auto lines = split_lines(helix::logs::tail_syslog_from({path.string()}, 10));

    REQUIRE(lines.size() == 3);
    CHECK(lines[1] == "Apr 18 03:48:32 host helix-screen[7]: " + payload);
}

TEST_CASE("helix::logs::tail_syslog_from reads a file with no trailing newline",
          "[log_collector][syslog_tail]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "Apr 18 03:48:31 host helix-screen[7]: one\n"
            << "Apr 18 03:48:32 host helix-screen[7]: two";
    }

    const auto lines = split_lines(helix::logs::tail_syslog_from({path.string()}, 10));

    REQUIRE(lines.size() == 2);
    CHECK(lines[0].find("one") != std::string::npos);
    CHECK(lines[1].find("two") != std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_from skips an empty file for the next path",
          "[log_collector][syslog_tail]") {
    TempDirGuard tmp;
    auto empty = tmp.path / "messages";
    auto next = tmp.path / "syslog";
    { std::ofstream ofs(empty); }
    {
        std::ofstream ofs(next);
        ofs << "Apr 18 03:48:31 host helix-screen[7]: from-next\n";
    }

    const auto result = helix::logs::tail_syslog_from({empty.string(), next.string()}, 10);

    CHECK(result.find("from-next") != std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_from drops a helix line the byte budget cuts in two",
          "[log_collector][syslog_tail][slow]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    // Every line is a helix line of the same length, and the file is longer than any
    // sensible budget, so the scan's start falls inside one of them.
    constexpr size_t kLineBytes = 1000;
    constexpr int kEntries = 12000;
    {
        std::ofstream ofs(path);
        for (int i = 0; i < kEntries; ++i) {
            const std::string head = "Apr 18 03:48:31 host ";
            const std::string tail = "helix-screen[7]: entry-" + std::to_string(i) + "-end\n";
            ofs << head << std::string(kLineBytes - head.size() - tail.size(), '.') << tail;
        }
    }

    const auto lines = split_lines(helix::logs::tail_syslog_from({path.string()}, kEntries));

    REQUIRE(!lines.empty());
    REQUIRE(lines.size() < static_cast<size_t>(kEntries));
    for (const auto& line : lines) {
        REQUIRE(line.size() == kLineBytes - 1);
        REQUIRE(line.rfind("Apr 18", 0) == 0);
    }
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

// tail_best() cascade

TEST_CASE("helix::logs::tail_best uses provided paths first", "[log_collector]") {
    TempDirGuard tmp;
    auto log = tmp.path / "helix.log";
    write_lines(log, 20);

    // Provided paths take precedence over default resolution. The syslog /
    // journal fallbacks should not be consulted when a file is present.
    auto result = helix::logs::tail_best(5, {log.string()});
    REQUIRE_FALSE(result.empty());
    REQUIRE(result.find("line 20") != std::string::npos);
    REQUIRE(result.find("line 16") != std::string::npos);
}

TEST_CASE("helix::logs::tail_best steps over a missing path to the next one", "[log_collector]") {
    // Asserting "empty" for an all-missing list is not safe (a dev box could
    // have journalctl entries), so pin the property that actually matters:
    // the file cascade must SKIP an unreadable path and keep going, not abort
    // at the first miss. Put a real file second and require its content back.
    TempDirGuard tmp;
    auto log = tmp.path / "second.log";
    write_lines(log, 12, "cascade"); // TempDirGuard removes the file on scope exit

    auto result = helix::logs::tail_best(10, {"/nonexistent/a.log", log.string()});

    REQUIRE_FALSE(result.empty());
    REQUIRE(result.find("cascade 12") != std::string::npos);
    REQUIRE(result.find("cascade 3") != std::string::npos);
    // Tail semantics still apply: only the last 10 of 12 lines survive.
    REQUIRE(result.find("cascade 1\n") == std::string::npos);
}

// default_file_paths() composition

TEST_CASE("helix::logs::default_file_paths always includes /var/log and /tmp", "[log_collector]") {
    auto paths = helix::logs::default_file_paths();
    REQUIRE_FALSE(paths.empty());

    // First entry is the legacy system-wide file
    REQUIRE(paths.front() == "/var/log/helix-screen.log");
    // Last entry is the tmp fallback
    REQUIRE(paths.back() == "/tmp/helixscreen.log");
}

// default_file_paths() mod_data gating — AD5X mod-tree recognition (ZMOD or
// Forge-X) is helix::flashforge_mod_tree(); its own tests live
// in test_platform_info.cpp, pinned to the launcher's heap-diag gate
// (tests/shell/test_helix_launcher_env.bats, "heap diag:" cases). Here we pin
// the consumer side: which log paths the cascade gains on each layout.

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

TEST_CASE("helix::logs::tail_syslog_from can leave out the running process",
          "[log_collector][oom_kill]") {
    // After the OOM killer took the app, the restarted one's bundle carries the
    // dead run's lines: its own are already in the ring-buffer log tail.
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "Dec  4 15:00:01 host helix-screen[30015]: [PrintHealth] rss=33MB\n"
            << "Dec  4 15:33:01 host helix-watchdog[30014]: Child killed by signal 9\n"
            << "Dec  4 15:33:31 host helix-screen[5570]: [Application] init\n"
            << "Dec  4 15:33:32 host helix-screen[55700]: other run\n"
            << "Dec  4 15:33:33 host systemd[1]: Started helix-screen.service\n"
            << "Dec  4 15:33:34 host sudo: user : COMMAND=/usr/bin/helix-screen-tool\n";
    }

    const auto result = helix::logs::tail_syslog_from({path.string()}, 100, {5570});
    CHECK(result.find("helix-screen[30015]") != std::string::npos);
    CHECK(result.find("helix-watchdog[30014]") != std::string::npos);
    CHECK(result.find("helix-screen[55700]") != std::string::npos);
    CHECK(result.find("helix-screen[5570]:") == std::string::npos);
    // Only our processes' own lines, not other daemons' lines about them.
    CHECK(result.find("systemd[1]") == std::string::npos);
    CHECK(result.find("sudo") == std::string::npos);
}

TEST_CASE("helix::logs::tail_syslog_from leaves out every process it is given",
          "[log_collector][oom_kill]") {
    TempDirGuard tmp;
    auto path = tmp.path / "messages";
    {
        std::ofstream ofs(path);
        ofs << "Dec 12 00:00:01 host helix-screen[30015]: [PrintHealth] rss=33MB\n"
            << "Dec 12 00:01:51 host helix-screen[1696]: [Watchdog] Launching\n"
            << "Dec 12 00:01:52 host helix-screen[1708]: [Application] init\n"
            << "Dec 12 00:01:53 host helix-screen[16960]: other run\n";
    }
    const auto result = helix::logs::tail_syslog_from({path.string()}, 100, {1708, 1696});
    CHECK(result.find("helix-screen[30015]") != std::string::npos);
    CHECK(result.find("helix-screen[16960]") != std::string::npos);
    CHECK(result.find("[1696]:") == std::string::npos);
    CHECK(result.find("[1708]:") == std::string::npos);
}

TEST_CASE("helix::logs::crash_predates_boot", "[log_collector][oom_kill]") {
    // Booted 30 s before 23:02:00Z; the kill was at 23:00:13Z.
    CHECK(helix::logs::crash_predates_boot(1797030013, 1797030120, 30.0));
    // A kill this boot: the watchdog relaunched the app in place.
    CHECK_FALSE(helix::logs::crash_predates_boot(1797030013, 1797030120, 1533.0 + 120.0));
    CHECK_FALSE(helix::logs::crash_predates_boot(-1, 1797030120, 30.0));
    CHECK_FALSE(helix::logs::crash_predates_boot(1797030013, 1797030120, -1.0));
}

TEST_CASE("helix::logs::dead_run_boot goes by boot_id, the clock only without one",
          "[log_collector][oom_kill]") {
    using helix::logs::DeadRun;
    const char* a = "0f2c1b8e-1111-4222-8333-944455556666";
    const char* b = "7d9e0a1c-aaaa-4bbb-8ccc-dddddddddddd";
    // The same boot, though the clock stepped back past the boot's start (NTP after a
    // board without an RTC came up with last shutdown's time).
    CHECK(helix::logs::dead_run_boot(a, a, 1797030013, 1797029000, 30.0) == DeadRun::ThisBoot);
    // Another boot, though the clock says the crash came after this boot started.
    CHECK(helix::logs::dead_run_boot(a, b, 1797030113, 1797030120, 30.0) == DeadRun::PreviousBoot);
    // An old record without boot_id: the timestamp decides.
    CHECK(helix::logs::dead_run_boot("", b, 1797030013, 1797030120, 30.0) == DeadRun::PreviousBoot);
    CHECK(helix::logs::dead_run_boot("", b, 1797030013, 1797030120, 1600.0) == DeadRun::ThisBoot);
    // No boot_id here (a kernel without one): the timestamp decides too.
    CHECK(helix::logs::dead_run_boot(a, "", 1797030013, 1797030120, 30.0) == DeadRun::PreviousBoot);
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
