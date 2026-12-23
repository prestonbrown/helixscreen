// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "memory_utils.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;

// A streaming render allocates the layer index (a 40-byte entry per layer, one layer per 500 bytes
// of G-code), the layer cache at the RAM tier's budget (2MB constrained, 16MB normal, 32MB good),
// an ARGB8888 ghost buffer the size of the display, a 3MB margin, and the file itself when the
// cache directory is RAM-backed. The totals are worked out by hand.
TEST_CASE("2D streaming is safe only with more free RAM than it allocates",
          "[memory][streaming][edge]") {
    constexpr size_t kMb = 1024 * 1024;
    constexpr size_t kSmall = 128 * 1024; // total kB: constrained tier
    constexpr size_t kNormal = 384 * 1024;
    constexpr size_t kGood = 1024 * 1024;

    struct Row {
        size_t file, free_kb, total_kb;
        int w, h;
        bool ram_disk, safe;
    };
    const Row rows[] = {
        // AD5M: a real print, caching to /data.
        {12800 * 1024, 38 * 1024, 47 * 1024, 800, 480, false, true},
        // 100MB of G-code: index 8191 + cache 2048 + ghost 1500 + margin 3072 = 14811.
        {100 * kMb, 14811, kSmall, 800, 480, false, false},
        {100 * kMb, 14812, kSmall, 800, 480, false, true},
        // The cache term by tier: 4572 + 2048, 16384, 32768.
        {0, 6620, kSmall, 800, 480, false, false},
        {0, 6621, kSmall, 800, 480, false, true},
        {0, 6621, kSmall, 800, 480, true, true}, // an empty file spills nothing
        {0, 20956, kNormal, 800, 480, false, false},
        {0, 20957, kNormal, 800, 480, false, true},
        {0, 37340, kGood, 800, 480, false, false},
        {0, 37341, kGood, 800, 480, false, true},
        // A RAM-backed cache directory charges the 10240KB file too.
        {10 * kMb, 7440, kSmall, 800, 480, false, true},
        {10 * kMb, 17679, kSmall, 800, 480, true, false},
        {10 * kMb, 17680, kSmall, 800, 480, true, true},
        // The ghost buffer follows the display: 1500KB against 8100KB.
        {5 * kMb, 10 * 1024, kSmall, 800, 480, false, true},
        {5 * kMb, 10 * 1024, kSmall, 1920, 1080, false, false},
        // 6MB on a 128MB board with a 480x272 panel: 12212 on tmpfs, 6117 on flash.
        {6241553, 12212, kSmall, 480, 272, true, false},
        {6241553, 12213, kSmall, 480, 272, true, true},
        {6241553, 6117, kSmall, 480, 272, false, false},
        {6241553, 6118, kSmall, 480, 272, false, true},
    };
    for (const auto& r : rows) {
        INFO("file=" << r.file << " free=" << r.free_kb << " total=" << r.total_kb << " " << r.w
                     << "x" << r.h << " ram_disk=" << r.ram_disk);
        CHECK(is_gcode_2d_streaming_safe_impl(r.file, r.free_kb, r.total_kb, r.w, r.h,
                                              r.ram_disk) == r.safe);
    }
}

TEST_CASE("MemoryInfo: low memory is under 64MB available", "[memory]") {
    MemoryInfo info;
    info.available_kb = 63 * 1024;
    CHECK(info.is_low_memory());
    info.available_kb = 64 * 1024;
    CHECK_FALSE(info.is_low_memory());
}

// oom_score_adj
//
// helix-launcher.sh exports HELIX_OOM_SCORE_ADJ only when Klipper is co-hosted;
// helix-screen applies it to itself so that under memory pressure the kernel
// kills the UI (which helix-watchdog restarts) instead of Klipper (which
// cannot be restarted mid-print).

TEST_CASE("parse_oom_score_adj accepts a non-zero number, clamped to the kernel range",
          "[memory][oom]") {
    constexpr int kUntouched = -12345;
    struct Row {
        const char* text;
        bool accepted;
        int value;
    };
    const Row rows[] = {
        {nullptr, false, kUntouched}, {"", false, kUntouched},
        {"0", false, kUntouched}, // the documented disable spelling
        {"300", true, 300},           {"-500", true, -500},
        {"2000", true, 1000},         {"-2000", true, -1000},
        {"abc", false, kUntouched},   {"300x", false, kUntouched},
        {"+", false, kUntouched},
    };
    for (const auto& r : rows) {
        INFO("text: " << (r.text ? r.text : "(null)"));
        int adj = kUntouched;
        CHECK(parse_oom_score_adj(r.text, adj) == r.accepted);
        CHECK(adj == r.value);
    }
}

TEST_CASE("write_oom_score_adj writes the value, and reports an unwritable path", "[memory][oom]") {
    const auto path = std::filesystem::temp_directory_path() /
                      ("helix_oom_score_adj_" + std::to_string(::getpid()));
    REQUIRE(write_oom_score_adj(300, path.string().c_str()));
    std::string contents;
    std::ifstream in(path);
    std::getline(in, contents);
    CHECK(contents == "300");
    // A path under a file can never be opened for writing.
    CHECK_FALSE(write_oom_score_adj(300, (path / "oom_score_adj").string().c_str()));
    std::filesystem::remove(path);
}

TEST_CASE("resonance memory check refuses on headroom, warns on total", "[memory][resonance]") {
    auto mb = [](size_t total, size_t avail, size_t swap) {
        helix::MemoryInfo m;
        m.total_kb = total * 1024;
        m.available_kb = avail * 1024;
        m.swap_free_kb = swap * 1024;
        return m;
    };
    using helix::ResonanceMemory;
    // CC1 as measured: 114 MB, no swap, 25 MB available -> wedged klippy.
    CHECK(helix::resonance_memory_check(mb(114, 25, 0)) == ResonanceMemory::REFUSE);
    // AD5M as measured: less RAM, but swap brings headroom to ~74 MB -> survived.
    CHECK(helix::resonance_memory_check(mb(107, 10, 64)) == ResonanceMemory::WARN);
    // Swap counts; the floor is exclusive at 64.
    CHECK(helix::resonance_memory_check(mb(150, 30, 33)) == ResonanceMemory::REFUSE);
    CHECK(helix::resonance_memory_check(mb(150, 30, 34)) == ResonanceMemory::WARN);
    // A big host with plenty free starts without asking.
    CHECK(helix::resonance_memory_check(mb(1024, 600, 0)) == ResonanceMemory::OK);
    // A big host that is nearly out is still refused: the floor is about headroom.
    CHECK(helix::resonance_memory_check(mb(1024, 40, 0)) == ResonanceMemory::REFUSE);
    // Unreadable memory info never blocks.
    CHECK(helix::resonance_memory_check(helix::MemoryInfo{}) == ResonanceMemory::OK);
}

TEST_CASE("Heap trim: the first trim is always due, later ones hold a 30 s floor",
          "[memory][heap-trim]") {
    struct Case {
        uint32_t now;
        std::optional<uint32_t> last;
        bool want;
    };
    const Case cases[] = {
        {0, std::nullopt, true},
        {5000, std::nullopt, true},
        {10000, 10000, false},
        {39999, 10000, false},
        {40000, 10000, true},
        {100000, 10000, true},
        // The tick wraps at 2^32 ms; elapsed time is measured across it.
        {0x00001000u, 0xFFFFF000u, false},
        {0x00007000u, 0xFFFF9000u, true},
    };
    for (const auto& c : cases) {
        INFO("now=" << c.now << " last=" << (c.last ? std::to_string(*c.last) : "none"));
        CHECK(heap_trim_due(c.now, c.last) == c.want);
    }
}

TEST_CASE("should_trim_heap_periodically trims stranded free space, at most once per floor",
          "[memory][heap-trim][2215]") {
    constexpr size_t kMb = 1024 * 1024;
    constexpr size_t T = kHeapTrimFreeThresholdBytes;
    constexpr size_t C = kHeapTrimFreeThresholdConstrainedBytes; // a small device's own
    constexpr uint32_t F = kHeapTrimMinIntervalMs;
    constexpr uint32_t kWrap = 0xFFFFF000u;
    constexpr auto kNone = std::nullopt;
    // What should_trim_heap_periodically() is told when no RSS rise called for the read.
    constexpr auto Q = HeapReadReason::kBackstop;
    constexpr auto R = HeapReadReason::kRssRose;
    REQUIRE(C < T);

    struct Reading {
        const char* story; // a new name starts from fresh state
        std::optional<size_t> free;
        uint32_t now;
        HeapReadReason reason;
        bool trims;
        std::optional<size_t> low; // the lowest free count remembered afterwards
        size_t threshold = kHeapTrimFreeThresholdBytes;
    };
    const Reading readings[] = {
        {"unreadable", kNone, 0, Q, false, kNone},
        {"under the threshold", T - 1, 0, Q, false, kNone},
        {"unreadable after a trim", 50 * kMb, 1000, Q, true, 50 * kMb},
        {"unreadable after a trim", kNone, F + 1000, Q, false, 50 * kMb},
        // Dropping under the threshold forgets the low; the floor still counts from the trim.
        {"under after a trim", 50 * kMb, 1000, Q, true, 50 * kMb},
        {"under after a trim", T - 1, 2000, Q, false, kNone},
        {"under after a trim", 50 * kMb, 1000 + F - 1, Q, false, kNone},
        {"under after a trim", 50 * kMb, 1000 + F, Q, true, 50 * kMb},

        {"the threshold is enough at first", T, 0, Q, true, T},
        {"a held level is no rise", 60 * kMb, 0, Q, true, 60 * kMb},
        {"a held level is no rise", 60 * kMb, F, Q, false, 60 * kMb},
        {"a held level is no rise", 60 * kMb + T - 1, 10 * F, Q, false, 60 * kMb},
        {"a rise of the threshold", 60 * kMb, 0, Q, true, 60 * kMb},
        {"a rise of the threshold", 60 * kMb + T, F, Q, true, 60 * kMb + T},

        {"a wide swing", 300 * kMb, 0, Q, true, 300 * kMb},
        {"a wide swing", 100 * kMb, F, Q, false, 100 * kMb},
        {"a wide swing", 300 * kMb, 2 * F, Q, true, 300 * kMb},
        {"a narrow swing", 300 * kMb, 0, Q, true, 300 * kMb},
        {"a narrow swing", 290 * kMb, F, Q, false, 290 * kMb},
        {"a narrow swing", 300 * kMb, 2 * F, Q, false, 290 * kMb},
        {"the low follows down inside the floor", 100 * kMb, 0, Q, true, 100 * kMb},
        {"the low follows down inside the floor", 40 * kMb, 1000, Q, false, 40 * kMb},
        {"the low follows down inside the floor", 80 * kMb, F, Q, true, 80 * kMb},

        {"the floor consumes no sample", 50 * kMb, 7000, Q, true, 50 * kMb},
        {"the floor consumes no sample", 50 * kMb + T, 7000 + F - 1, Q, false, 50 * kMb},
        {"the floor consumes no sample", 50 * kMb + T, 7000 + F, Q, true, 50 * kMb + T},
        {"the floor across the wrap", 50 * kMb, kWrap, Q, true, 50 * kMb},
        {"the floor across the wrap", 50 * kMb + T, 0x1000, Q, false, 50 * kMb},
        {"the floor across the wrap", 50 * kMb + T, 0x7000, Q, true, 50 * kMb + T},

        // An RSS rise means trimmed chunks were refaulted, whatever the free count's low.
        {"an RSS rise", 192 * kMb, 0, Q, true, 192 * kMb},
        {"an RSS rise", 192 * kMb, F, R, true, 192 * kMb},
        {"an RSS rise", 192 * kMb, 2 * F, Q, false, 192 * kMb}, // the trim answered it
        {"an RSS rise under the threshold", 192 * kMb, 0, Q, true, 192 * kMb},
        {"an RSS rise under the threshold", T - 1, F, R, false, kNone},
        {"an RSS rise inside the floor", 192 * kMb, 0, Q, true, 192 * kMb},
        {"an RSS rise inside the floor", 192 * kMb, F - 1, R, false, 192 * kMb},
        {"an RSS rise inside the floor", 192 * kMb, F, Q, true, 192 * kMb},

        {"a device's own threshold", C - 1, 0, Q, false, kNone, C},
        {"a device's own threshold", C, 1000, Q, true, C, C},
        {"a device's own threshold", 2 * C - 1, 1000 + F, Q, false, C, C},
        {"a device's own threshold", 2 * C, 1000 + F, Q, true, 2 * C, C},
    };
    HeapTrimState state;
    std::string story;
    int step = 0;
    for (const auto& r : readings) {
        if (story != r.story) {
            story = r.story;
            state = HeapTrimState{};
            step = 0;
        }
        INFO(story << ", reading " << step++);
        CHECK(should_trim_heap_periodically(state, r.free, r.now, r.reason, r.threshold) ==
              r.trims);
        CHECK(state.lowest_free == r.low);
    }
}

TEST_CASE("heap_read_due: the allocator is read once RSS rose by the threshold, or the backstop "
          "elapsed",
          "[memory][heap-trim][2215]") {
    constexpr size_t kMb = 1024; // RSS readings are in kB
    constexpr size_t T = kHeapTrimFreeThresholdBytes / 1024;
    constexpr size_t C = kHeapTrimFreeThresholdConstrainedBytes / 1024;
    constexpr uint32_t B = kHeapTrimReadBackstopMs;
    constexpr uint32_t kWrap = 0xFFFFF000u; // kWrap + B is 0x000483E0
    constexpr auto kNo = HeapReadReason::kNotDue;
    constexpr auto kRose = HeapReadReason::kRssRose;
    constexpr auto kBack = HeapReadReason::kBackstop;

    struct Reading {
        const char* story; // a new name starts from fresh state
        size_t rss_kb;
        uint32_t now;
        HeapReadReason answer;
        size_t threshold = kHeapTrimFreeThresholdBytes;
    };
    const Reading readings[] = {
        {"under the threshold", 50 * kMb, 1000, kBack}, // the first sample reads
        {"under the threshold", 50 * kMb + T - 1, 2000, kNo},
        {"a drop, then a rise", 50 * kMb, 1000, kBack},
        {"a drop, then a rise", 20 * kMb, 2000, kNo},
        {"a drop, then a rise", 20 * kMb + T - 1, 3000, kNo},
        {"a drop, then a rise", 20 * kMb + T, 4000, kRose},
        {"a rise once the backstop elapsed", 50 * kMb, 7000, kBack},
        {"a rise once the backstop elapsed", 50 * kMb + T, 7000 + B, kRose},
        {"the backstop", 50 * kMb, 7000, kBack},
        {"the backstop", 50 * kMb, 7000 + B - 1, kNo},
        {"the backstop", 50 * kMb, 7000 + B, kBack},
        {"the backstop across the wrap", 50 * kMb, kWrap, kBack},
        {"the backstop across the wrap", 50 * kMb, 0x000483DFu, kNo},
        {"the backstop across the wrap", 50 * kMb, 0x000483E0u, kBack},
        {"a device's own threshold", 20 * kMb, 1000, kBack, C * 1024},
        {"a device's own threshold", 20 * kMb + C - 1, 2000, kNo, C * 1024},
        {"a device's own threshold", 20 * kMb + C, 3000, kRose, C * 1024},
    };
    HeapReadGate gate;
    std::string story;
    int step = 0;
    for (const auto& r : readings) {
        if (story != r.story) {
            story = r.story;
            gate = HeapReadGate{};
            step = 0;
        }
        INFO(story << ", reading " << step++);
        CHECK(heap_read_due(gate, r.rss_kb, r.now, r.threshold) == r.answer);
    }
}

// Per-process memory for telemetry [memory][proc_stat]

TEST_CASE("parse_proc_stat reads comm, major faults, start time and resident pages",
          "[memory][proc_stat]") {
    ProcStat st;
    // A comm may hold spaces and parentheses; it ends at the LAST ')'.
    REQUIRE(parse_proc_stat("812 (my (odd) name) D 1 812 812 0 -1 4194560 2000 0 37 0 50 20 0 0 20 "
                            "0 3 0 1500 123456789 9000 18446744073709551615",
                            st));
    CHECK(st.comm == "my (odd) name");
    CHECK(st.state == "D"); // read right after the LAST ')'
    CHECK(st.major_faults == 37);
    CHECK(st.rss_pages == 9000);
    CHECK(st.start_ticks == 1500);

    CHECK_FALSE(parse_proc_stat("", st));
    CHECK_FALSE(parse_proc_stat("812 (truncated) S 1 812", st));
    CHECK_FALSE(parse_proc_stat(
        "812 no-parens S 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21", st));
}

TEST_CASE("parse_proc_wchan keeps a kernel symbol name and calls an address or '0' none",
          "[memory][proc_stat]") {
    struct Row {
        const char* text;
        const char* want;
    };
    // 31 characters is the cap: a shorter or equal name stays whole, a longer one is cut to it.
    const Row named[] = {
        {"futex_do_wait", "futex_do_wait"},
        {"poll_schedule_timeout\n", "poll_schedule_timeout"},
        {"__schedule", "__schedule"},
        {"bpf_prog_0123456789abcdef_xdp", "bpf_prog_0123456789abcdef_xdp"},
        {"do_syscall_64_and_then_wait_fo", "do_syscall_64_and_then_wait_fo"},
        {"do_syscall_64_and_then_wait_for", "do_syscall_64_and_then_wait_for"},
        {"do_syscall_64_and_then_wait_for_", "do_syscall_64_and_then_wait_for"},
        {"do_syscall_64_and_then_wait_for_the_disk_to_answer", "do_syscall_64_and_then_wait_for"},
    };
    for (const Row& r : named) {
        INFO("text: " << r.text);
        const auto wchan = parse_proc_wchan(r.text);
        REQUIRE(wchan.has_value());
        CHECK(*wchan == r.want);
    }

    // The kernel writes "0" for a thread that is not waiting anywhere. A kernel with no
    // symbol names writes the channel's address, and only a bare name names a channel.
    for (const char* none : {"0", "", "3223061844", "futex_do_wait+0x8c"}) {
        INFO("text: " << none);
        CHECK_FALSE(parse_proc_wchan(none).has_value());
    }
}

TEST_CASE("telemetry_process_name passes only known program names and listed services",
          "[memory][proc_stat]") {
    using namespace std::string_literals;
    struct Row {
        const char* comm;
        std::string cmdline;
        const char* want;
    };
    const Row rows[] = {
        {"helix-screen", ""s, "helix-screen"},
        {"moonraker", ""s, "moonraker"},
        {"ustreamer", ""s, "ustreamer"},
        {"KlipperScreen", ""s, "KlipperScreen"},
        {"lmd", ""s, "lmd"},
        // The kernel keeps 15 characters of a comm; a longer known name still matches.
        {"systemd-journal", ""s, "systemd-journald"},
        {"python3", ""s, "python3"},
        {"python3.11", ""s, "python3.11"},
        // Free text a binary's builder chose: never sent as is.
        {"jsmith-sync", ""s, "other"},
        {"printer3-cam", ""s, "other"},
        {"python_jsmith", ""s, "other"},
        {"helix-screen2", ""s, "other"},
        {"kworker/0:1H", ""s, "other"},
        {"", ""s, "other"},
        // Interpreter services, named from a fixed list.
        {"python3",
         "/home/pi/klippy-env/bin/python\0/home/pi/klipper/klippy/klippy.py\0"
         "/home/pi/printer_data/config/printer.cfg\0-l\0/tmp/klippy.log\0"s,
         "klipper"},
        {"python",
         "/home/pi/moonraker-env/bin/python\0/home/pi/moonraker/moonraker/moonraker.py\0"
         "-d\0/home/pi/printer_data\0"s,
         "moonraker"},
        {"python3", "python3\0-m\0moonraker\0"s, "moonraker"},
        {"python3",
         "/home/pi/moonraker-obico-env/bin/python3\0-m\0moonraker_obico.app\0"
         "-c\0/home/pi/printer_data/config/moonraker-obico.cfg\0"s,
         "obico"},
        {"python3", "/usr/bin/python3\0/home/pi/KlipperScreen/screen.py\0"s, "klipperscreen"},
        {"bash", "/bin/bash\0/usr/local/bin/crowsnest\0-c\0/home/pi/crowsnest.conf\0"s,
         "crowsnest"},
        {"python3", "python3\0-m\0octoapp\0"s, "octoapp"},
        {"python3.11", "/opt/spoolman/.venv/bin/python\0-m\0uvicorn\0spoolman.main:app\0"s,
         "spoolman"},
        // Not on the allowlist: the bare interpreter, never an argument.
        {"python3", "python3\0/home/pi/secret_project/run.py\0--token\0abc\0"s, "python3"},
        // argv[0] alone names no service, even a venv named after one.
        {"python3", "/home/pi/klippy-env/bin/python3\0"s, "python3"},
        {"node", "node\0/srv/app/server.js\0"s, "node"},
        {"sh", ""s, "sh"},
        // Not an interpreter: its comm, whatever the arguments say.
        {"ustreamer", "/usr/bin/ustreamer\0--host\0moonraker\0"s, "ustreamer"},
        {"helix-screen", "/opt/helix/helix-screen\0klippy.py\0"s, "helix-screen"},
        {"jsmith-sync", "/home/jsmith/bin/jsmith-sync\0moonraker\0"s, "other"},
    };
    for (const Row& r : rows) {
        INFO("comm: " << r.comm);
        CHECK(telemetry_process_name(r.comm, r.cmdline) == r.want);
    }
}

namespace {

/// A fake /proc with one stat file per pid.
struct FakeProc {
    std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("helix_fake_proc_" + std::to_string(::getpid()));
    FakeProc() {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "self");
        std::filesystem::create_directories(root / "sys");
    }
    ~FakeProc() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    void add(const std::string& pid, const std::string& comm, long rss_pages, long majflt = 0) {
        std::filesystem::create_directories(root / pid);
        std::ofstream(root / pid / "stat")
            << pid << " (" << comm << ") S 1 1 1 0 -1 0 10 0 " << majflt
            << " 0 5 5 0 0 20 0 1 0 100 1000000 " << rss_pages << " 18446744073709551615\n";
    }
};

} // namespace

TEST_CASE("top_processes_by_rss lists the largest resident processes, largest first",
          "[memory][proc_stat]") {
    FakeProc proc;
    proc.add("101", "klippy", 51200);                       // 200 MB at 4 KB pages
    proc.add("102", "moonraker", 25600);                    // 100 MB
    proc.add("103", "helix-screen", 12800);                 // 50 MB
    proc.add("104", "jsmith-cam", 2560);                    // 10 MB
    proc.add("2", "kthreadd", 0);                           // kernel threads hold no RSS
    std::filesystem::create_directories(proc.root / "105"); // exited between readdir and open
    proc.add("106", "python3", 1280);                       // 5 MB
    std::ofstream(proc.root / "106" / "cmdline") << std::string("python3\0-m\0moonraker\0", 21);

    const auto top = top_processes_by_rss(3, proc.root.c_str(), 4);
    REQUIRE(top.size() == 3);
    CHECK(top[0].name == "klippy");
    CHECK(top[0].rss_mb == 200);
    CHECK(top[1].name == "moonraker");
    CHECK(top[1].rss_mb == 100);
    CHECK(top[2].name == "helix-screen");
    CHECK(top[2].rss_mb == 50);

    // Fewer processes than asked for: every one with resident memory.
    const auto all = top_processes_by_rss(10, proc.root.c_str(), 4);
    REQUIRE(all.size() == 5);
    CHECK(all[3].name == "other");     // not a known program
    CHECK(all[4].name == "moonraker"); // named from its cmdline, not "python3"
    CHECK(top_processes_by_rss(3, "/nonexistent-proc-root", 4).empty());
}

#ifdef __linux__
TEST_CASE("read_main_thread_wchan reads the main thread's wait channel", "[memory][proc_stat]") {
    FakeProc proc;
    proc.add("self", "helix-screen", 100);
    const auto wchan = (proc.root / "self" / "wchan").string();
    std::ofstream(wchan) << "futex_do_wait";
    const auto channel = read_main_thread_wchan(wchan.c_str());
    REQUIRE(channel.has_value());
    CHECK(*channel == "futex_do_wait");

    // A running thread waits nowhere: the kernel's "0" is none, not a channel named "0".
    std::ofstream(wchan, std::ios::trunc) << "0";
    CHECK_FALSE(read_main_thread_wchan(wchan.c_str()).has_value());

    CHECK_FALSE(read_main_thread_wchan("/nonexistent-proc-root/self/wchan").has_value());
}
#endif

#ifdef __linux__
TEST_CASE("read_proc_stat reads one stat file into its record", "[memory][proc_stat]") {
    FakeProc proc;
    proc.add("self", "helix-screen", 100, 4242);
    const auto stat = (proc.root / "self" / "stat").string();
    const auto record = read_proc_stat(stat.c_str());
    REQUIRE(record.has_value());
    CHECK(record->comm == "helix-screen");
    CHECK(record->state == "S");
    CHECK(record->major_faults == 4242);
    CHECK(record->rss_pages == 100);

    CHECK_FALSE(read_proc_stat("/nonexistent-proc-root/self/stat").has_value());
    // This process's own file is there to be read.
    CHECK(read_proc_stat().has_value());
}
#endif
