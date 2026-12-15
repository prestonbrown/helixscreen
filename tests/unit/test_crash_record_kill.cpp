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
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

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
          "recorded_by:watchdog\n" +
              std::string(cr::boot_id_line()) +
              "uptime:42\n"
              "kill_cause:unknown\n"
              "kill_oom_kills_cgroup:0\n"
              "kill_oom_kills_system:0\n"
              "kill_mem_total_kb:997180\n"
              "kill_mem_available_kb:61344\n"
              "kill_mem_free_kb:41232\n"
              "kill_mem_psi_some_avg10:41.27\n"
              "kill_mem_psi_full_avg10:30.02\n"
              "kill_peak_rss_kb:412345\n");
}

TEST_CASE("Kill record: kill_cause names the OOM killer only when a counter moved",
          "[crash][kill_record]") {
    cr::KillEvidence ev;

    SECTION("a kill in the app's cgroup, whose limit was hit") {
        ev.at_start = {3, 0, 0};
        ev.at_death = {4, 1, 1};
        const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
        CHECK(r.find("kill_cause:oom_kill_in_cgroup\n") != std::string::npos);
        CHECK(r.find("kill_oom_kills_cgroup:1\n") != std::string::npos);
    }
    SECTION("a machine-wide kill of the app, which its cgroup counts too") {
        ev.at_start = {3, 0, 0};
        ev.at_death = {4, 1, 0};
        const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
        CHECK(r.find("kill_cause:oom_kill_on_system\n") != std::string::npos);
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
        CHECK(cr::format_kill_record(ev, "1.2.3", 1, "watchdog") ==
              std::string("signal:9\n"
                          "name:SIGKILL\n"
                          "version:1.2.3\n"
                          "timestamp:1\n"
                          "recorded_by:watchdog\n") +
                  cr::boot_id_line() + "kill_cause:unknown\n");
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
    CHECK(dir.contents() == std::string("signal:4\n"
                                        "name:SIGILL\n"
                                        "version:1.2.3\n"
                                        "timestamp:1707350400\n"
                                        "recorded_by:watchdog\n") +
                                cr::boot_id_line());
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
    SECTION("memory.events: members killed, and limit hits") {
        cr::OomCounters c;
        cr::read_memory_events("low 0\nhigh 0\nmax 9\noom 2\noom_kill 3\noom_group_kill 0\n", c);
        CHECK(c.cgroup == 3);
        CHECK(c.cgroup_limit == 2);
    }
    SECTION("memory.peak: bytes to kB, or nothing") {
        CHECK(cr::parse_memory_peak_kb("67104768\n") == 65532);
        CHECK(cr::parse_memory_peak_kb("max\n") == -1);
        CHECK(cr::parse_memory_peak_kb("12x\n") == -1);
        CHECK(cr::parse_memory_peak_kb("") == -1);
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
    // Every OOM kill moves /proc/vmstat and the victim's cgroup oom_kill alike.
    cr::KillEvidence ev;
    ev.at_start = {3, 0, 0};
    ev.at_death = {4, 1, 0};
    SECTION("no report: the cgroup's limit-hit counter decides") {
        CHECK(cr::oom_scope(ev) == cr::OomScope::System);
        CHECK(cr::killed_by_system_oom(ev));
        ev.at_death.cgroup_limit = 1;
        CHECK(cr::oom_scope(ev) == cr::OomScope::Cgroup);
        CHECK_FALSE(cr::killed_by_system_oom(ev));
    }
    SECTION("the report's constraint decides over the counters") {
        ev.at_death.cgroup_limit = 1;
        ev.oom = cr::OomInvocation{"python3", "", 0, "CONSTRAINT_NONE"};
        CHECK(cr::oom_scope(ev) == cr::OomScope::System);
        CHECK(cr::format_kill_record(ev, "1.2.3", 1, "watchdog")
                  .find("kill_cause:oom_kill_on_system\n") != std::string::npos);
        ev.at_death.cgroup_limit = 0;
        ev.oom->constraint = "CONSTRAINT_MEMCG";
        CHECK(cr::oom_scope(ev) == cr::OomScope::Cgroup);
        CHECK_FALSE(cr::killed_by_system_oom(ev));
        CHECK(cr::format_kill_record(ev, "1.2.3", 1, "watchdog")
                  .find("kill_cause:oom_kill_in_cgroup\n") != std::string::npos);
    }
    SECTION("not the OOM killer: no scope") {
        ev.at_death = ev.at_start;
        CHECK(cr::oom_scope(ev) == cr::OomScope::None);
        CHECK_FALSE(cr::killed_by_system_oom(ev));
    }
}

namespace {

/// A memory cgroup's OOM report (prestonbrown/helixscreen#2326): python3 in a 64M
/// service cgroup hits its limit and the app, which shares that cgroup, is the victim.
std::string memcg_oom_report(long victim_pid, bool with_oom_kill_line = true) {
    std::string log =
        "[  9112.200100] python3 invoked oom-killer: gfp_mask=0xcc0(GFP_KERNEL), order=0, "
        "oom_score_adj=0\n"
        "[  9112.200120] Call trace:\n"
        "[  9112.200121]  dump_backtrace+0xdc/0x130\n"
        "[  9112.200122]  oom_kill_process+0x2b0/0x2b4\n"
        "[  9112.200123]  out_of_memory+0xe8/0x35c\n"
        "[  9112.200124]  mem_cgroup_out_of_memory+0x134/0x150\n"
        "[  9112.200125]  try_charge_memcg+0x5d8/0x6a4\n"
        "[  9112.200126]  charge_memcg+0x48/0x100\n"
        "[  9112.200200] memory: usage 65536kB, limit 65536kB, failcnt 812\n"
        "[  9112.200201] memory+swap: usage 65536kB, limit 9007199254740988kB, failcnt 0\n"
        "[  9112.200202] Memory cgroup stats for /ext/firmware-config:\n";
    if (with_oom_kill_line) {
        log += "[  9112.200400] oom-kill:constraint=CONSTRAINT_MEMCG,nodemask=(null),cpuset=/,"
               "mems_allowed=0,oom_memcg=/ext/firmware-config,task_memcg=/ext/firmware-config,"
               "task=helix-screen,pid=" +
               std::to_string(victim_pid) + ",uid=0\n";
    }
    log += "[  9112.200401] Memory cgroup out of memory: Killed process " +
           std::to_string(victim_pid) + " (helix-screen) total-vm:1104800kB, anon-rss:23192kB\n";
    return log;
}

} // namespace

TEST_CASE("Kill record: the report says whether a memory cgroup's limit bounded the OOM",
          "[crash][kill_record][oom_invocation]") {
    SECTION("a memory cgroup's report names the cgroup and its limit") {
        const auto inv = scan_kernel_log(memcg_oom_report(4075), 4075);
        REQUIRE(inv);
        CHECK(inv->invoker == "python3");
        CHECK(inv->function == "try_charge_memcg");
        CHECK(inv->constraint == "CONSTRAINT_MEMCG");
        CHECK(inv->memcg == "/ext/firmware-config");
        CHECK(inv->memcg_limit_kb == 65536);
    }
    SECTION("a machine-wide report names no cgroup") {
        const auto inv = scan_kernel_log(usbnet_oom_report(30015), 30015);
        REQUIRE(inv);
        CHECK(inv->constraint == "CONSTRAINT_NONE");
        CHECK(inv->memcg.empty());
        CHECK(inv->memcg_limit_kb == -1);
    }
    SECTION("a kernel without the oom-kill line says it in the kill line") {
        const auto inv = scan_kernel_log(memcg_oom_report(4075, false), 4075);
        REQUIRE(inv);
        CHECK(inv->constraint == "CONSTRAINT_MEMCG");
        CHECK(inv->memcg.empty());
        CHECK(inv->memcg_limit_kb == 65536);
    }
}

TEST_CASE("Kill record: the cgroup the OOM was bounded by reaches the record and reads back",
          "[crash][kill_record][oom_invocation]") {
    KillRecordDir dir;
    cr::KillEvidence ev;
    ev.at_start = {3, 0, 0};
    ev.at_death = {4, 1, 1};
    ev.oom = scan_kernel_log(memcg_oom_report(4075), 4075);
    ev.cgroup_mem_peak_kb = 65532;
    REQUIRE(ev.oom);
    const std::string r = cr::format_kill_record(ev, "1.2.3", 1707350400, "watchdog");
    REQUIRE(cr::write_record_if_absent(dir.path(), r, 0));

    const auto result = crash_handler::read_crash_file(dir.path());
    REQUIRE_FALSE(result.is_null());
    CHECK(result.value("kill_cause", "") == "oom_kill_in_cgroup");
    CHECK(result.value("kill_oom_constraint", "") == "CONSTRAINT_MEMCG");
    CHECK(result.value("kill_oom_memcg", "") == "/ext/firmware-config");
    CHECK(result.value("kill_oom_memcg_limit_kb", -1LL) == 65536);
    CHECK(result.value("kill_cgroup_mem_peak_kb", -1LL) == 65532);
}

TEST_CASE("Kill record: a cgroup path outside the record's charset is left out",
          "[crash][kill_record][oom_invocation]") {
    cr::KillEvidence ev;
    ev.oom = cr::OomInvocation{"python3", "", 0, "CONSTRAINT_MEMCG", "/a\nsignal:11"};
    std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_oom_memcg") == std::string::npos);
    CHECK(r.find("\nsignal:11") == std::string::npos);
    ev.oom->memcg = "relative/path";
    r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_oom_memcg") == std::string::npos);
    ev.oom->memcg = "/user.slice/user@1000.service";
    r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_oom_memcg:/user.slice/user@1000.service\n") != std::string::npos);
}

// The evidence that tells a full machine from free memory a kernel allocation could not
// use: CMA counts in MemAvailable, and GPU buffers are outside the app's RSS (#2314).

TEST_CASE("Kill record: meminfo's CMA, shmem and anon lines reach the record and read back",
          "[crash][kill_record][oom_evidence]") {
    KillRecordDir dir;
    cr::KillEvidence ev;
    ev.meminfo = "MemTotal:         747836 kB\n"
                 "MemFree:          401000 kB\n"
                 "MemAvailable:     432700 kB\n"
                 "Shmem:              9000 kB\n"
                 "AnonPages:        120000 kB\n"
                 "CmaTotal:         262144 kB\n"
                 "CmaFree:               0 kB\n";
    const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_mem_free_kb:401000\n") != std::string::npos);
    CHECK(r.find("kill_mem_cma_total_kb:262144\n") != std::string::npos);
    CHECK(r.find("kill_mem_cma_free_kb:0\n") != std::string::npos);
    CHECK(r.find("kill_mem_shmem_kb:9000\n") != std::string::npos);
    CHECK(r.find("kill_mem_anon_kb:120000\n") != std::string::npos);

    REQUIRE(cr::write_record_if_absent(dir.path(), r, 0));
    const auto result = crash_handler::read_crash_file(dir.path());
    REQUIRE_FALSE(result.is_null());
    CHECK(result.value("kill_mem_cma_free_kb", -1) == 0);
    CHECK(result.value("kill_mem_cma_total_kb", -1) == 262144);
    CHECK(result.value("kill_mem_anon_kb", -1) == 120000);
}

TEST_CASE("Kill record: a kernel without CMA leaves the CMA lines out",
          "[crash][kill_record][oom_evidence]") {
    cr::KillEvidence ev;
    ev.meminfo = kMeminfo;
    const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_mem_cma") == std::string::npos);
    CHECK(r.find("kill_mem_shmem_kb") == std::string::npos);
}

TEST_CASE("Kill record: a DRM client's memory from its fdinfo", "[crash][kill_record][gpu_mem]") {
    SECTION("drm-resident- summed over regions, preferred to drm-total-") {
        const auto c = cr::parse_drm_fdinfo("drm-driver:\tv3d\n"
                                            "drm-client-id:\t7\n"
                                            "drm-total-memory:\t96 MiB\n"
                                            "drm-resident-memory:\t90 MiB\n"
                                            "drm-resident-sys:\t1 GiB\n");
        REQUIRE(c);
        CHECK(c->total_kb == 90 * 1024 + 1024 * 1024);
    }
    SECTION("drm-total- summed over regions, in each unit, when nothing is resident-counted") {
        const auto c = cr::parse_drm_fdinfo("pos:\t0\n"
                                            "flags:\t02100002\n"
                                            "drm-driver:\tv3d\n"
                                            "drm-client-id:\t7\n"
                                            "drm-total-memory:\t96 MiB\n"
                                            "drm-total-gtt:\t512 KiB\n"
                                            "drm-total-sys:\t2048\n");
        REQUIRE(c);
        CHECK(c->driver == "v3d");
        CHECK(c->client_id == 7);
        CHECK(c->total_kb == 96 * 1024 + 512 + 2);
    }
    SECTION("the older drm-memory- only when no drm-total- is printed") {
        const auto c = cr::parse_drm_fdinfo("drm-driver:\tpanfrost\n"
                                            "drm-memory-vram:\t4 MiB\n");
        REQUIRE(c);
        CHECK(c->total_kb == 4096);
        const auto both = cr::parse_drm_fdinfo("drm-driver:\tpanfrost\n"
                                               "drm-memory-vram:\t4 MiB\n"
                                               "drm-total-vram:\t1 MiB\n");
        REQUIRE(both);
        CHECK(both->total_kb == 1024);
    }
    SECTION("a driver that prints no memory says so") {
        const auto c = cr::parse_drm_fdinfo("drm-driver:\tvc4\ndrm-client-id:\t3\n");
        REQUIRE(c);
        CHECK(c->driver == "vc4");
        CHECK(c->total_kb == -1);
    }
    SECTION("an fd that is not a DRM node is none") {
        CHECK_FALSE(cr::parse_drm_fdinfo("pos:\t0\nflags:\t02\nmnt_id:\t25\nino:\t1234\n"));
    }
}

TEST_CASE("Kill record: a process's DRM clients fold into one sample",
          "[crash][kill_record][gpu_mem]") {
    const auto s = cr::sum_drm_clients({{"vc4", 3, -1},
                                        {"v3d", 7, 1000},
                                        {"v3d", 7, 1000}, // a dup of fd 7's client
                                        {"v3d", 8, 500}});
    CHECK(s.drivers == "v3d vc4");
    CHECK(s.total_kb == 1500);
    CHECK(cr::sum_drm_clients({{"vc4", 3, -1}}).total_kb == -1);
    CHECK(cr::sum_drm_clients({}).drivers.empty());
}

TEST_CASE("Kill record: the GPU samples keep the last and the largest",
          "[crash][kill_record][gpu_mem]") {
    KillRecordDir dir;
    cr::KillEvidence ev;
    cr::note_gpu_sample(ev, {"v3d vc4", 4000});
    cr::note_gpu_sample(ev, {"v3d vc4", 9000});
    cr::note_gpu_sample(ev, {"v3d vc4", 6000});
    cr::note_gpu_sample(ev, {"", -1}); // a sample /proc refused leaves the readings
    CHECK(ev.gpu_drivers == "v3d vc4");
    CHECK(ev.gpu_mem_kb == 6000);
    CHECK(ev.gpu_mem_peak_kb == 9000);

    const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_gpu_drivers:v3d vc4\n") != std::string::npos);
    CHECK(r.find("kill_gpu_mem_kb:6000\n") != std::string::npos);
    CHECK(r.find("kill_gpu_mem_peak_kb:9000\n") != std::string::npos);
    REQUIRE(cr::write_record_if_absent(dir.path(), r, 0));
    const auto result = crash_handler::read_crash_file(dir.path());
    CHECK(result.value("kill_gpu_drivers", "") == "v3d vc4");
    CHECK(result.value("kill_gpu_mem_kb", -1) == 6000);
    CHECK(result.value("kill_gpu_mem_peak_kb", -1) == 9000);
}

TEST_CASE("Kill record: a process's DRM clients read from its /proc fd links and fdinfo",
          "[crash][kill_record][gpu_mem]") {
    const fs::path root =
        fs::temp_directory_path() /
        ("helix_fake_proc_" + std::to_string(::getpid()) + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "123" / "fd");
    fs::create_directories(root / "123" / "fdinfo");
    fs::create_directories(root / "456" / "fd");
    auto fd = [&](const char* pid, const char* n, const char* target, const char* info) {
        fs::create_symlink(target, root / pid / "fd" / n);
        if (info != nullptr) {
            std::ofstream(root / pid / "fdinfo" / n) << info;
        }
    };
    fd("123", "3", "/dev/dri/renderD128",
       "pos:\t0\ndrm-driver:\tv3d\ndrm-client-id:\t9\ndrm-resident-memory:\t8 MiB\n");
    fd("123", "4", "/dev/dri/renderD128",
       "pos:\t0\ndrm-driver:\tv3d\ndrm-client-id:\t9\ndrm-resident-memory:\t8 MiB\n");
    fd("123", "5", "/dev/dri/card1", "pos:\t0\nflags:\t02\n"); // no DRM fdinfo stats
    fd("123", "6", "/dev/null", "drm-driver:\tforged\ndrm-resident-memory:\t1 GiB\n");
    fd("456", "0", "/dev/null", nullptr);

    const auto s = cr::read_gpu_memory(123, root.string());
    CHECK(s.drivers == "card1 v3d");
    CHECK(s.total_kb == 8 * 1024);

    const auto none = cr::read_gpu_memory(456, root.string());
    CHECK(none.drivers.empty());
    CHECK(none.total_kb == -1);
    CHECK(cr::read_gpu_memory(789, root.string()).drivers.empty());

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST_CASE("Kill record: a driver name keeps only the charset the crash worker accepts",
          "[crash][kill_record][gpu_mem]") {
    CHECK(cr::driver_token("v3d") == "v3d");
    CHECK(cr::driver_token("evil drv|[x](http://a)") == "evildrvxhttpa");
    CHECK(cr::sum_drm_clients({{"a b", 1, -1}, {"c:d", 2, -1}}).drivers == "ab cd");
}

namespace {

std::string pi_oom_report(long victim, int task_rows) {
    std::string r = "[ 1530.100000] kthreadd invoked oom-killer: gfp_mask=0xcc0(GFP_KERNEL), "
                    "order=0, oom_score_adj=0\n"
                    "[ 1530.100010] Call trace:\n"
                    "[ 1530.100011]  __alloc_frozen_pages_noprof+0x1/0x2\n"
                    "[ 1530.100020] Mem-Info:\n"
                    "[ 1530.100021] active_anon:30000 inactive_anon:0 free_cma:62000\n"
                    "[ 1530.100030] Tasks state (memory values in pages):\n";
    for (int i = 0; i < task_rows; ++i) {
        r += "[ 1530.100100] [  " + std::to_string(1000 + i) + "]  1000  " +
             std::to_string(1000 + i) + "  1000  100  0  0  0  0  0  task\n";
    }
    r += "[ 1530.100900] oom-kill:constraint=CONSTRAINT_NONE,task=helix-screen,pid=" +
         std::to_string(victim) + "\n";
    r += "[ 1530.100901] Out of memory: Killed process " + std::to_string(victim) +
         " (helix-screen) total-vm:1kB\n";
    return r;
}

std::vector<std::string> scan_report_lines(const std::string& log, long victim) {
    cr::OomReportScanner scanner(victim);
    std::istringstream in(log);
    std::string line;
    while (std::getline(in, line)) {
        scanner.feed(line);
    }
    return scanner.report_lines();
}

} // namespace

TEST_CASE("Kill record: the scanner keeps the report that killed the child, header to kill",
          "[crash][kill_record][oom_report]") {
    SECTION("ours, whole") {
        const auto lines = scan_report_lines(pi_oom_report(1708, 5), 1708);
        REQUIRE(lines.size() == 6 + 5 + 2);
        CHECK(lines.front().find("kthreadd invoked oom-killer") != std::string::npos);
        CHECK(lines[4].find("free_cma:62000") != std::string::npos);
        CHECK(lines.back().find("Killed process 1708 (helix-screen)") != std::string::npos);
    }
    SECTION("another process's report is not ours, and a later one of ours replaces nothing") {
        CHECK(scan_report_lines(pi_oom_report(810, 5), 1708).empty());
        const auto lines = scan_report_lines(pi_oom_report(1708, 2) + pi_oom_report(810, 5), 1708);
        REQUIRE(lines.size() == 6 + 2 + 2);
        CHECK(lines.back().find("Killed process 1708") != std::string::npos);
    }
    SECTION("past the cap the middle goes, a note says how much, and the kill line stays") {
        const auto lines = scan_report_lines(
            pi_oom_report(1708, static_cast<int>(cr::kOomReportMaxLines) + 10), 1708);
        REQUIRE(lines.size() == cr::kOomReportMaxLines + 1 + cr::kOomReportTailLines);
        const size_t total = 6 + cr::kOomReportMaxLines + 10 + 2;
        const size_t omitted = total - cr::kOomReportMaxLines - cr::kOomReportTailLines;
        CHECK(lines[cr::kOomReportMaxLines] ==
              "[helix] " + std::to_string(omitted) + " lines of this OOM report not kept");
        CHECK(lines.back().find("Killed process 1708") != std::string::npos);
        CHECK(lines[lines.size() - 2].find("oom-kill:constraint") != std::string::npos);
    }
}

TEST_CASE("Kill record: the OOM report rides in the record, and the reader ignores it",
          "[crash][kill_record][oom_report]") {
    KillRecordDir dir;
    cr::KillEvidence ev;
    ev.at_start = {3, -1};
    ev.at_death = {4, -1};
    ev.oom_victim_logged = 1;
    ev.oom_report = scan_report_lines(pi_oom_report(1708, 3), 1708);
    ev.oom_report.push_back("[ 1.0] evil\rkill_cause:forged\x01");
    const std::string r = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    CHECK(r.find("kill_oom_report:[ 1530.100000] kthreadd invoked oom-killer") !=
          std::string::npos);
    CHECK(r.find("kill_oom_report:[ 1530.100901] Out of memory: Killed process 1708") !=
          std::string::npos);
    // A control character cannot end the line and open a forged key.
    CHECK(r.find("\nkill_cause:forged") == std::string::npos);
    CHECK(r.find("\r") == std::string::npos);

    REQUIRE(cr::write_record_if_absent(dir.path(), r, 0));
    const auto result = crash_handler::read_crash_file(dir.path());
    REQUIRE_FALSE(result.is_null());
    CHECK(result.value("kill_cause", "") == "oom_kill_on_system");
    CHECK_FALSE(result.contains("kill_oom_report"));
}

// The supervisor's wait: it reaps the child, samples it while it runs, and sees a stop
// request even when the request lands during a sample.

namespace {

pid_t fork_child(int exit_code, int sleep_ms) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::usleep(static_cast<useconds_t>(sleep_ms) * 1000);
        ::_exit(exit_code);
    }
    return pid;
}

/// A child that exits with @p exit_code once the returned fd is closed: the test, not a
/// sleep, decides when it dies.
std::pair<pid_t, int> fork_child_until_closed(int exit_code) {
    int fds[2];
    if (::pipe(fds) != 0) {
        return {-1, -1};
    }
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::close(fds[1]);
        char c;
        while (::read(fds[0], &c, 1) > 0) {
        }
        ::_exit(exit_code);
    }
    ::close(fds[0]);
    return {pid, fds[1]};
}

int real_pidfd(pid_t pid) {
#ifdef SYS_pidfd_open
    return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
#else
    (void)pid;
    return -1;
#endif
}

bool pidfd_supported() {
    const int fd = real_pidfd(::getpid());
    if (fd < 0) {
        return false;
    }
    ::close(fd);
    return true;
}

} // namespace

TEST_CASE("Kill record: wait_for_child reaps the child and samples it while it runs",
          "[crash][kill_record][child_wait]") {
    int samples = 0;
    cr::ChildWaitHooks hooks;
    hooks.open_pidfd = real_pidfd;
    hooks.sample = [&] {
        ++samples;
        return true;
    };
    hooks.stop_requested = [] { return false; };
    hooks.sample_interval_ms = 2;
    pid_t splash = 0;

    SECTION("a normal exit, after the samples taken while it ran") {
        if (!pidfd_supported()) {
            SKIP("no pidfd here: nothing samples");
        }
        const auto forked = fork_child_until_closed(3);
        const pid_t child = forked.first;
        const int release = forked.second;
        hooks.sample = [&samples, release] {
            if (++samples == 2) {
                ::close(release);
            }
            return true;
        };
        const auto r = cr::wait_for_child(child, splash, hooks);
        REQUIRE(r.outcome == cr::ChildWaitOutcome::Exited);
        CHECK(WIFEXITED(r.status));
        CHECK(WEXITSTATUS(r.status) == 3);
        CHECK(samples >= 2);
    }
    SECTION("a SIGKILL during the run") {
        const pid_t child = fork_child(0, 10000);
        hooks.sample = [&] {
            if (++samples == 2) {
                ::kill(child, SIGKILL);
            }
            return true;
        };
        if (!pidfd_supported()) {
            SKIP("no pidfd here: nothing samples, so nothing sends the kill");
        }
        const auto r = cr::wait_for_child(child, splash, hooks);
        REQUIRE(r.outcome == cr::ChildWaitOutcome::Exited);
        CHECK(WIFSIGNALED(r.status));
        CHECK(WTERMSIG(r.status) == SIGKILL);
    }
    SECTION("the splash exits first and is reaped while the child runs") {
        if (!pidfd_supported()) {
            SKIP("no pidfd here: the splash is reaped by the blocking wait instead");
        }
        splash = fork_child(0, 0);
        const auto forked = fork_child_until_closed(5);
        const pid_t child = forked.first;
        const int release = forked.second;
        bool reaped_while_running = false;
        hooks.sample = [&samples, &splash, &reaped_while_running, release] {
            // The splash, gone since the start, is reaped without waiting for the
            // child's end; a second of samples bounds the wait for it.
            if (!reaped_while_running && (splash == 0 || ++samples == 500)) {
                reaped_while_running = splash == 0;
                ::close(release);
            }
            return true;
        };
        const auto r = cr::wait_for_child(child, splash, hooks);
        REQUIRE(r.outcome == cr::ChildWaitOutcome::Exited);
        CHECK(WEXITSTATUS(r.status) == 5);
        CHECK(splash == 0);
        CHECK(reaped_while_running);
    }
    SECTION("no pidfd: the wait blocks and takes no samples") {
        hooks.open_pidfd = [](pid_t) { return -1; };
        const pid_t child = fork_child(7, 5);
        const auto r = cr::wait_for_child(child, splash, hooks);
        REQUIRE(r.outcome == cr::ChildWaitOutcome::Exited);
        CHECK(WEXITSTATUS(r.status) == 7);
        CHECK(samples == 0);
    }
    SECTION("a pidfd that cannot be polled falls back to the blocking wait") {
        hooks.open_pidfd = [](pid_t) { return 1 << 20; }; // past any open fd
        const pid_t child = fork_child(9, 5);
        const auto r = cr::wait_for_child(child, splash, hooks);
        REQUIRE(r.outcome == cr::ChildWaitOutcome::Exited);
        CHECK(WEXITSTATUS(r.status) == 9);
        CHECK(samples == 0);
    }
    SECTION("a stop request that lands during a sample ends the wait") {
        if (!pidfd_supported()) {
            SKIP("no pidfd here: nothing samples");
        }
        bool stop = false;
        hooks.sample = [&] {
            stop = true; // a SIGTERM's handler running while /proc is read
            return true;
        };
        hooks.stop_requested = [&] { return stop; };
        const pid_t child = fork_child(0, 10000);
        const auto r = cr::wait_for_child(child, splash, hooks);
        CHECK(r.outcome == cr::ChildWaitOutcome::StopRequested);
        ::kill(child, SIGKILL);
        int st = 0;
        ::waitpid(child, &st, 0);
    }
    SECTION("sampling stops when the sampler says so, and the wait still ends") {
        hooks.sample = [&] {
            ++samples;
            return false;
        };
        const pid_t child = fork_child(4, 20);
        const auto r = cr::wait_for_child(child, splash, hooks);
        REQUIRE(r.outcome == cr::ChildWaitOutcome::Exited);
        CHECK(WEXITSTATUS(r.status) == 4);
        CHECK(samples <= 1);
    }
}

TEST_CASE("Kill record: a record too big for the filesystem keeps its core without the report",
          "[crash][kill_record][oom_report]") {
    KillRecordDir dir;
    cr::KillEvidence ev;
    ev.meminfo = kMeminfo;
    ev.at_start = {3, -1};
    ev.at_death = {4, -1};
    ev.oom_victim_logged = 1;
    for (int i = 0; i < 300; ++i) {
        ev.oom_report.push_back("[ 1530.1] [  " + std::to_string(1000 + i) +
                                "]  1000  1000  300000  43752  200000  0  100 some-task");
    }
    const std::string record = cr::format_kill_record(ev, "1.2.3", 1, "watchdog");
    REQUIRE(record.size() > 8192);

    // A file size limit stands in for a full overlay: writes past it fail with EFBIG.
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::signal(SIGXFSZ, SIG_IGN);
        struct rlimit lim {
            4096, 4096
        };
        ::setrlimit(RLIMIT_FSIZE, &lim);
        ::_exit(cr::write_record_if_absent(dir.path(), record, 0) ? 0 : 1);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    const std::string kept = dir.contents();
    CHECK(kept.find("kill_cause:oom_kill_on_system\n") != std::string::npos);
    CHECK(kept.find("kill_mem_available_kb:61344\n") != std::string::npos);
    CHECK(kept.find("kill_oom_report:") == std::string::npos);
    CHECK(kept == record.substr(0, record.find("kill_oom_report:")));
}
