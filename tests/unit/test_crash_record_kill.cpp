// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/crash_handler.h"
#include "system/crash_record.h"

#include <chrono>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <optional>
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

namespace {

/// An arm64 kernel's OOM report, a kworker refilling a USB NIC's receive ring
/// (the shape of the Snapmaker U1's reports), cut to the lines the scanner reads.
std::string usbnet_oom_report(long victim_pid, const char* victim = "helix-screen") {
    return "[144335.510547] kworker/0:1 invoked oom-killer: "
           "gfp_mask=0xc2cc0(GFP_KERNEL|__GFP_NOWARN|__GFP_COMP|__GFP_NOMEMALLOC), order=3, "
           "oom_score_adj=0\n"
           "[144335.510662] COMPACTION is disabled!!!\n"
           "[144335.510674] CPU: 0 PID: 23365 Comm: kworker/0:1 Tainted: G O 6.1.99 #1\n"
           "[144335.510703] Workqueue: events usbnet_deferred_kevent\n"
           "[144335.510730] Call trace:\n"
           "[144335.510741]  dump_backtrace+0xdc/0x130\n"
           "[144335.510759]  show_stack+0x1c/0x30\n"
           "[144335.510810]  oom_kill_process+0x2b0/0x2b4\n"
           "[144335.510825]  out_of_memory+0xe8/0x35c\n"
           "[144335.510837]  __alloc_pages+0xa30/0xb80\n"
           "[144335.510850]  __kmalloc_large_node+0x80/0x150\n"
           "[144335.510874]  kmalloc_reserve+0x80/0xf0\n"
           "[144335.510888]  __alloc_skb+0x8c/0x194\n"
           "[144335.510914]  rx_submit+0x44/0x30c\n"
           "[144335.510925]  usbnet_deferred_kevent+0x318/0x44c\n"
           "[144335.511022] Mem-Info:\n"
           "[144335.513122] oom-kill:constraint=CONSTRAINT_NONE,nodemask=(null),cpuset=/,"
           "mems_allowed=0,global_oom,task_memcg=/,task=x,pid=1,uid=0\n"
           "[144335.513288] Out of memory: Killed process " +
           std::to_string(victim_pid) + " (" + victim +
           ") total-vm:1104800kB, anon-rss:23192kB, file-rss:9880kB, shmem-rss:600kB, UID:0 "
           "pgtables:268kB oom_score_adj:300\n";
}

std::optional<cr::OomInvocation> scan_kernel_log(const std::string& log, long pid) {
    cr::OomReportScanner scanner(pid);
    std::istringstream in(log);
    std::string line;
    while (std::getline(in, line)) {
        scanner.feed(line);
    }
    return scanner.result();
}

} // namespace

TEST_CASE("Kill record: the OOM report that killed the child names its invoker and order",
          "[crash][kill_record][oom_invocation]") {
    SECTION("a kworker reports the work it ran") {
        const auto inv = scan_kernel_log(usbnet_oom_report(30015), 30015);
        REQUIRE(inv);
        CHECK(inv->invoker == "kworker/0:1");
        CHECK(inv->function == "usbnet_deferred_kevent");
        CHECK(inv->order == 3);
    }
    SECTION("a report that killed another process says nothing about ours") {
        CHECK_FALSE(scan_kernel_log(usbnet_oom_report(1442, "python3"), 30015));
    }
    SECTION("the latest report that killed the child wins") {
        const std::string first =
            "[52982.093087] unisrv invoked oom-killer: gfp_mask=0x140cca(GFP_HIGHUSER_MOVABLE|"
            "__GFP_COMP), order=0, oom_score_adj=0\n"
            "[52982.093100] Call trace:\n"
            "[52982.093101]  dump_backtrace+0xdc/0x130\n"
            "[52982.093102]  __alloc_pages+0xa30/0xb80\n"
            "[52982.093103]  __folio_alloc+0x18/0x20\n"
            "[52982.093104]  __filemap_get_folio+0x214/0x41c\n"
            "[52982.093105]  filemap_fault+0x4bc/0x904\n"
            "[52982.095379] Out of memory: Killed process 30015 (helix-screen) total-vm:1kB\n";
        const auto inv = scan_kernel_log(usbnet_oom_report(1442, "python3") + first, 30015);
        REQUIRE(inv);
        CHECK(inv->invoker == "unisrv");
        CHECK(inv->function == "__filemap_get_folio");
        CHECK(inv->order == 0);
        CHECK(scan_kernel_log(first + usbnet_oom_report(30015), 30015)->invoker == "kworker/0:1");
    }
    SECTION("a 32-bit ARM trace names its frames in parentheses") {
        const std::string arm =
            "[  812.100000] python3 invoked oom-killer: gfp_mask=0xcc0(GFP_KERNEL), order=2, "
            "oom_score_adj=0\n"
            "[  812.100010] [<c010f9a8>] (unwind_backtrace) from [<c010c4c0>] "
            "(show_stack+0x10/0x14)\n"
            "[  812.100011] [<c0254000>] (__alloc_pages) from [<c0255000>] (copy_process+0x1/0x2)\n"
            "[  812.100012] [<c0255000>] (copy_process) from [<c0256000>] (kernel_clone+0x1/0x2)\n"
            "[  812.100500] Out of memory: Killed process 77 (helix-screen) total-vm:1kB\n";
        const auto inv = scan_kernel_log(arm, 77);
        REQUIRE(inv);
        CHECK(inv->invoker == "python3");
        CHECK(inv->function == "copy_process");
        CHECK(inv->order == 2);
    }
    SECTION("a pid that only shares a prefix with the victim's is not it") {
        CHECK_FALSE(scan_kernel_log(usbnet_oom_report(300150), 30015));
    }
}

TEST_CASE("Kill record: the OOM invocation reaches the record and reads back",
          "[crash][kill_record][oom_invocation]") {
    KillRecordDir dir;
    cr::KillEvidence ev;
    ev.at_start = {3, -1};
    ev.at_death = {4, -1};
    ev.peak_rss_kb = 48072;
    ev.meminfo = kMeminfo;
    ev.oom = cr::OomInvocation{"kworker/0:1", "usbnet_deferred_kevent", 3};
    const std::string r = cr::format_kill_record(ev, "1.2.3", 1707350400, "watchdog");
    CHECK(r.find("kill_oom_invoker:kworker/0:1\n") != std::string::npos);
    CHECK(r.find("kill_oom_function:usbnet_deferred_kevent\n") != std::string::npos);
    CHECK(r.find("kill_oom_order:3\n") != std::string::npos);
    REQUIRE(cr::write_record_if_absent(dir.path(), r, 0));

    const auto result = crash_handler::read_crash_file(dir.path());
    REQUIRE_FALSE(result.is_null());
    // value(), not [], so a missing key fails its check instead of aborting the run.
    CHECK(result.value("kill_cause", "") == "oom_kill_on_system");
    CHECK(result.value("kill_oom_invoker", "") == "kworker/0:1");
    CHECK(result.value("kill_oom_function", "") == "usbnet_deferred_kevent");
    CHECK(result.value("kill_oom_order", -1) == 3);
    CHECK(result.value("kill_peak_rss_kb", -1) == 48072);
    CHECK(result.value("kill_mem_total_kb", -1) == 997180);
    CHECK(result.value("kill_mem_available_kb", -1) == 61344);
}

TEST_CASE("Kill record: a task name cannot forge record lines",
          "[crash][kill_record][oom_invocation]") {
    cr::KillEvidence ev;
    ev.oom = cr::OomInvocation{"evil\nsignal:11|x`y", "fn\nname:SIGSEGV", 99};
    const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("\nsignal:11") == std::string::npos);
    CHECK(r.find("\nname:SIGSEGV") == std::string::npos);
    CHECK(r.find("kill_oom_invoker:evilsignal:11xy\n") != std::string::npos);
    CHECK(r.find("kill_oom_order") == std::string::npos);
}

TEST_CASE("Kill record: whether a kill was the OOM killer's", "[crash][kill_record]") {
    cr::KillEvidence ev;
    CHECK_FALSE(cr::killed_by_oom(ev));
    ev.at_start = {3, -1};
    ev.at_death = {3, -1};
    CHECK_FALSE(cr::killed_by_oom(ev));
    ev.at_death = {4, -1};
    CHECK(cr::killed_by_oom(ev));
    ev.at_start = {4, 0};
    ev.at_death = {4, 1};
    CHECK(cr::killed_by_oom(ev));
}

TEST_CASE("Kill record: a work function printed with its module or a description is still the "
          "function",
          "[crash][kill_record][oom_invocation]") {
    auto with_workqueue = [](const std::string& wq) {
        std::string log = usbnet_oom_report(30015);
        const std::string built_in = "Workqueue: events usbnet_deferred_kevent\n";
        log.replace(log.find(built_in), built_in.size(), wq + "\n");
        return scan_kernel_log(log, 30015);
    };
    CHECK(with_workqueue("Workqueue: events usbnet_deferred_kevent [usbnet]")->function ==
          "usbnet_deferred_kevent");
    CHECK(with_workqueue("Workqueue: writeback wb_workfn (flush-8:0)")->function == "wb_workfn");
}

TEST_CASE("Kill record: a caller-id stamp is not part of the invoker",
          "[crash][kill_record][oom_invocation]") {
    const std::string log =
        "[  812.100000][ T1234] kworker/0:1 invoked oom-killer: gfp_mask=0xcc0(GFP_KERNEL), "
        "order=3, oom_score_adj=0\n"
        "[  812.100001][ T1234] Workqueue: events usbnet_deferred_kevent\n"
        "[  812.100500][ T1234] Out of memory: Killed process 77 (helix-screen) total-vm:1kB\n";
    const auto inv = scan_kernel_log(log, 77);
    REQUIRE(inv);
    CHECK(inv->invoker == "kworker/0:1");
    CHECK(inv->function == "usbnet_deferred_kevent");
}

TEST_CASE("Kill record: a report header too old to be our kill's is not credited to it",
          "[crash][kill_record][oom_invocation]") {
    // A report whose closing line never came, then, much later, a rate-limited
    // kill of ours that logged only its closing line.
    const std::string log =
        "[  100.000000] python3 invoked oom-killer: gfp_mask=0xcc0(GFP_KERNEL), order=2, "
        "oom_score_adj=0\n"
        "[ 5000.000000] Out of memory: Killed process 77 (helix-screen) total-vm:1kB\n";
    cr::OomReportScanner scanner(77);
    std::istringstream in(log);
    std::string line;
    while (std::getline(in, line)) {
        scanner.feed(line);
    }
    CHECK_FALSE(scanner.result());
    CHECK(scanner.victim_killed());
}

TEST_CASE("Kill record: the scanner says whether the kernel logged killing the child",
          "[crash][kill_record][oom_invocation]") {
    cr::OomReportScanner ours(30015);
    cr::OomReportScanner other(1442);
    std::istringstream in(usbnet_oom_report(30015));
    std::string line;
    while (std::getline(in, line)) {
        ours.feed(line);
        other.feed(line);
    }
    CHECK(ours.victim_killed());
    CHECK_FALSE(other.victim_killed());
}

TEST_CASE("Kill record: an OOM kill elsewhere during the run is not our cause of death",
          "[crash][kill_record]") {
    cr::KillEvidence ev;
    ev.at_start = {3, -1};
    ev.at_death = {4, -1};
    ev.oom_victim_logged = 0; // the log was readable and never named the child
    CHECK_FALSE(cr::killed_by_oom(ev));
    const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_cause:unknown\n") != std::string::npos);
    CHECK(r.find("kill_oom_victim_logged:0\n") != std::string::npos);

    ev.oom_victim_logged = 1;
    CHECK(cr::killed_by_oom(ev));
    CHECK(cr::format_kill_record(ev, "1.2.3", 1, "watchdog")
              .find("kill_cause:oom_kill_on_system\n") != std::string::npos);

    ev.oom_victim_logged = -1; // unreadable log: the counters decide alone
    CHECK(cr::killed_by_oom(ev));
}

TEST_CASE("Kill record: only a kill on the machine starts an OOM episode", "[crash][kill_record]") {
    cr::KillEvidence ev;
    ev.at_start = {3, 0};
    ev.at_death = {3, 1};
    CHECK(cr::killed_by_oom(ev));
    CHECK_FALSE(cr::killed_by_system_oom(ev));
    ev.at_death = {4, 1};
    CHECK(cr::killed_by_system_oom(ev));
}
