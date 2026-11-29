// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/crash_handler.h"
#include "system/crash_record.h"

#include <chrono>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace fs = std::filesystem;
namespace cr = helix::crash_record;

namespace {

constexpr const char* kMeminfo = "MemTotal:         997180 kB\n"
                                 "MemFree:           41232 kB\n"
                                 "MemAvailable:      61344 kB\n"
                                 "Buffers:            1024 kB\n";

constexpr const char* kPressure = "some avg10=41.27 avg60=12.05 avg300=3.10 total=91234567\n"
                                  "full avg10=30.02 avg60=8.71 avg300=2.00 total=71234567\n";

class KillRecordDir {
  public:
    KillRecordDir() {
        dir_ = fs::temp_directory_path() /
               ("helix_kill_record_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
    }
    ~KillRecordDir() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    [[nodiscard]] std::string path() const {
        return (dir_ / "crash.txt").string();
    }
    [[nodiscard]] std::string contents() const {
        std::ifstream in(path());
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

  private:
    fs::path dir_;
};

} // namespace

TEST_CASE("Kill record: a SIGKILL names signal 9 and the memory numbers, with no OOM claim",
          "[crash][kill_record]") {
    cr::KillEvidence ev;
    ev.uptime_sec = 42;
    ev.peak_rss_kb = 412345;
    ev.meminfo = kMeminfo;
    ev.pressure = kPressure;
    ev.at_start = {3, 0};
    ev.at_death = {3, 0};

    CHECK(cr::format_kill_record(ev, "1.2.3", 1707350400, "watchdog") ==
          "signal:9\n"
          "name:SIGKILL\n"
          "version:1.2.3\n"
          "timestamp:1707350400\n"
          "recorded_by:watchdog\n"
          "uptime:42\n"
          "kill_cause:unknown\n"
          "kill_oom_kills_cgroup:0\n"
          "kill_oom_kills_system:0\n"
          "kill_mem_total_kb:997180\n"
          "kill_mem_available_kb:61344\n"
          "kill_mem_psi_some_avg10:41.27\n"
          "kill_mem_psi_full_avg10:30.02\n"
          "kill_peak_rss_kb:412345\n");
}

TEST_CASE("Kill record: kill_cause names the OOM killer only when a counter moved",
          "[crash][kill_record]") {
    cr::KillEvidence ev;

    SECTION("a kill in the app's cgroup") {
        ev.at_start = {3, 0};
        ev.at_death = {4, 1};
        const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
        CHECK(r.find("kill_cause:oom_kill_in_cgroup\n") != std::string::npos);
        CHECK(r.find("kill_oom_kills_cgroup:1\n") != std::string::npos);
    }
    SECTION("a kill elsewhere on the machine") {
        ev.at_start = {3, -1};
        ev.at_death = {5, -1};
        const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
        CHECK(r.find("kill_cause:oom_kill_on_system\n") != std::string::npos);
        CHECK(r.find("kill_oom_kills_system:2\n") != std::string::npos);
        CHECK(r.find("kill_oom_kills_cgroup") == std::string::npos);
    }
    SECTION("no counter readable: nothing but the signal and the cause") {
        CHECK(cr::format_kill_record(ev, "1.2.3", 1, "watchdog") == "signal:9\n"
                                                                    "name:SIGKILL\n"
                                                                    "version:1.2.3\n"
                                                                    "timestamp:1\n"
                                                                    "recorded_by:watchdog\n"
                                                                    "kill_cause:unknown\n");
    }
}

TEST_CASE("Kill record: reads back through the crash reader as a SIGKILL", "[crash][kill_record]") {
    KillRecordDir dir;
    cr::KillEvidence ev;
    ev.uptime_sec = 42;
    ev.meminfo = kMeminfo;
    REQUIRE(cr::write_record_if_absent(
        dir.path(), cr::format_kill_record(ev, "1.2.3", 1707350400, "watchdog"), 0));

    const auto result = crash_handler::read_crash_file(dir.path());
    REQUIRE_FALSE(result.is_null());
    CHECK(result["signal"] == 9);
    CHECK(result["signal_name"] == "SIGKILL");
    CHECK(result["app_version"] == "1.2.3");
    CHECK(result["recorded_by"] == "watchdog");
    CHECK(result["uptime_sec"] == 42);
}

TEST_CASE("Kill record: a crash-signal record keeps its exact bytes", "[crash][kill_record]") {
    KillRecordDir dir;
    REQUIRE(cr::write_external(dir.path(), SIGILL, "1.2.3", 1707350400, "watchdog", 0));
    CHECK(dir.contents() == "signal:4\n"
                            "name:SIGILL\n"
                            "version:1.2.3\n"
                            "timestamp:1707350400\n"
                            "recorded_by:watchdog\n");
}

TEST_CASE("Kill record: a record too long to format still clears a previous run's leftover",
          "[crash][kill_record]") {
    KillRecordDir dir;
    { std::ofstream(dir.path()) << "signal:11\nname:SIGSEGV\n"; }
    REQUIRE(fs::exists(dir.path()));

    const std::string long_version(300, '9');
    const long started = static_cast<long>(time(nullptr)) + 60;
    CHECK_FALSE(
        cr::write_external(dir.path(), SIGILL, long_version.c_str(), 1, "watchdog", started));
    CHECK_FALSE(fs::exists(dir.path()));
}

TEST_CASE("Kill record: which deaths the supervisor records", "[crash][kill_record]") {
    using cr::DeathRecord;
    auto classify = [](bool signaled, int sig, bool stop, bool update, bool test_child) {
        cr::DeathFacts f;
        f.was_signaled = signaled;
        f.signal = sig;
        f.stop_requested = stop;
        f.update_restart = update;
        f.test_child = test_child;
        return cr::classify_death(f);
    };

    CHECK(classify(true, SIGKILL, false, false, false) == DeathRecord::Killed);
    CHECK(classify(true, SIGKILL, true, false, false) == DeathRecord::None);
    CHECK(classify(true, SIGKILL, false, true, false) == DeathRecord::None);
    CHECK(classify(true, SIGKILL, false, false, true) == DeathRecord::None);
    CHECK(classify(true, SIGTERM, false, false, false) == DeathRecord::None);
    CHECK(classify(true, SIGINT, false, false, false) == DeathRecord::None);
    CHECK(classify(false, 0, false, false, false) == DeathRecord::None);
    CHECK(classify(true, SIGSEGV, false, false, false) == DeathRecord::CrashSignal);
    CHECK(classify(true, SIGSEGV, true, true, false) == DeathRecord::CrashSignal);
    CHECK(classify(true, SIGSEGV, false, false, true) == DeathRecord::None);
}

TEST_CASE("Kill record: the /proc and cgroup readers", "[crash][kill_record]") {
    SECTION("counters match the whole key") {
        const char* vmstat = "oom_kill_extra 99\noom_kill 7\npgfault 123\n";
        CHECK(cr::parse_counter(vmstat, "oom_kill") == 7);
        CHECK(cr::parse_counter("low 0\nhigh 0\nmax 2\noom 1\noom_kill 1", "oom_kill") == 1);
        CHECK(cr::parse_counter("oom 1\n", "oom_kill") == -1);
        CHECK(cr::parse_counter("oom_kill x\n", "oom_kill") == -1);
        CHECK(cr::parse_counter("", "oom_kill") == -1);
    }
    SECTION("pressure avg10 is a plain decimal or nothing") {
        CHECK(cr::parse_psi_avg10(kPressure, "some") == "41.27");
        CHECK(cr::parse_psi_avg10(kPressure, "full") == "30.02");
        CHECK(cr::parse_psi_avg10("some avg10=1e9 avg60=0.00\n", "some").empty());
        CHECK(cr::parse_psi_avg10("some avg60=0.00\n", "some").empty());
        CHECK(cr::parse_psi_avg10("", "full").empty());
    }
    SECTION("the cgroup v2 entry, and only it") {
        CHECK(cr::cgroup_v2_dir("12:memory:/legacy\n0::/system.slice/helixscreen.service\n") ==
              "/sys/fs/cgroup/system.slice/helixscreen.service");
        CHECK(cr::cgroup_v2_dir("0::/\n") == "/sys/fs/cgroup");
        CHECK(cr::cgroup_v2_dir("4:memory:/\n1:cpu:/\n").empty());
        CHECK(cr::cgroup_v2_dir("0::/a/../../etc\n").empty());
    }
}
