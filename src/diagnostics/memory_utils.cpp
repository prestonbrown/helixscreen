// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "memory_utils.h"

#include "app_globals.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "env_knobs.h"
#include "gcode_layer_cache.h"
#include "gcode_layer_index.h"
#include "platform_capabilities.h"
#include "system/helix_paths.h"

#include <lvgl/lvgl.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <string>

#if HELIX_HAS_MALLOC_TRIM || defined(HELIX_HAS_MALLINFO2) || defined(HELIX_HAS_MALLINFO)
#include <malloc.h>
#endif

#if defined(HELIX_PLATFORM_ESP32)
#include <esp_heap_caps.h>
#endif

#ifdef __linux__
#include <dirent.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/task_info.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

namespace tio = helix::text_io;

namespace helix {

#ifdef __APPLE__
// Track peak memory on macOS (mach doesn't provide HWM)
static int64_t g_macos_peak_rss_kb = 0;
#endif

std::optional<int> read_open_fd_count() {
#if defined(__linux__)
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) {
        return std::nullopt;
    }
    int count = 0;
    while (const dirent* entry = readdir(dir)) {
        if (entry->d_name[0] != '.') {
            ++count;
        }
    }
    closedir(dir);
    // The directory stream's own descriptor is listed while it is open.
    return std::max(0, count - 1);
#else
    return std::nullopt;
#endif
}

std::optional<int> read_thread_count() {
#if defined(__linux__)
    tio::LineReader status("/proc/self/status");
    if (!status) {
        return std::nullopt;
    }
    std::string line;
    while (status.next(line)) {
        if (line.compare(0, 8, "Threads:") == 0) {
            return tio::parse_leading<int>(line.substr(8));
        }
    }
#endif
    return std::nullopt;
}

bool read_memory_stats(int64_t& rss_kb, int64_t& hwm_kb) {
    rss_kb = 0;
    hwm_kb = 0;

#ifdef __linux__
    tio::LineReader status("/proc/self/status");
    if (!status)
        return false;

    std::string line;
    while (status.next(line)) {
        if (line.compare(0, 6, "VmRSS:") == 0) {
            rss_kb = tio::parse_leading<long long>(line.substr(6)).value_or(0);
        } else if (line.compare(0, 6, "VmHWM:") == 0) {
            hwm_kb = tio::parse_leading<long long>(line.substr(6)).value_or(0);
        }
    }
    return rss_kb > 0;

#elif defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) ==
        KERN_SUCCESS) {
        rss_kb = static_cast<int64_t>(info.resident_size / 1024);
        // Track peak ourselves since macOS doesn't provide HWM
        if (rss_kb > g_macos_peak_rss_kb) {
            g_macos_peak_rss_kb = rss_kb;
        }
        hwm_kb = g_macos_peak_rss_kb;
        return true;
    }
    return false;

#else
    return false;
#endif
}

bool read_private_dirty(int64_t& private_dirty_kb) {
    private_dirty_kb = 0;

#ifdef __linux__
    tio::LineReader smaps("/proc/self/smaps_rollup");
    if (!smaps)
        return false;

    std::string line;
    while (smaps.next(line)) {
        if (line.compare(0, 14, "Private_Dirty:") == 0) {
            private_dirty_kb = tio::parse_leading<long long>(line.substr(14)).value_or(0);
            return true;
        }
    }
#endif
    // macOS: private dirty not easily available
    return false;
}

bool read_smaps_rollup(SmapsRollup& rollup) {
    rollup = {};

#ifdef __linux__
    tio::LineReader smaps("/proc/self/smaps_rollup");
    if (!smaps)
        return false;

    int fields_found = 0;
    std::string line;
    while (smaps.next(line)) {
        // Fields in smaps_rollup: "FieldName:     1234 kB"
        if (line.compare(0, 4, "Rss:") == 0) {
            rollup.rss_kb = tio::parse_leading<long long>(line.substr(4)).value_or(0);
            ++fields_found;
        } else if (line.compare(0, 4, "Pss:") == 0) {
            rollup.pss_kb = tio::parse_leading<long long>(line.substr(4)).value_or(0);
            ++fields_found;
        } else if (line.compare(0, 14, "Private_Dirty:") == 0) {
            rollup.private_dirty_kb = tio::parse_leading<long long>(line.substr(14)).value_or(0);
            ++fields_found;
        } else if (line.compare(0, 14, "Private_Clean:") == 0) {
            rollup.private_clean_kb = tio::parse_leading<long long>(line.substr(14)).value_or(0);
            ++fields_found;
        } else if (line.compare(0, 13, "Shared_Clean:") == 0) {
            rollup.shared_clean_kb = tio::parse_leading<long long>(line.substr(13)).value_or(0);
            ++fields_found;
        } else if (line.compare(0, 13, "Shared_Dirty:") == 0) {
            rollup.shared_dirty_kb = tio::parse_leading<long long>(line.substr(13)).value_or(0);
            ++fields_found;
        } else if (line.compare(0, 8, "SwapPss:") == 0) {
            rollup.swap_pss_kb = tio::parse_leading<long long>(line.substr(8)).value_or(0);
            ++fields_found;
        } else if (line.compare(0, 5, "Swap:") == 0) {
            rollup.swap_kb = tio::parse_leading<long long>(line.substr(5)).value_or(0);
            ++fields_found;
        }
    }
    return fields_found > 0;

#else
    return false;
#endif
}

bool parse_proc_stat(const std::string& line, ProcStat& out) {
    const auto open = line.find('(');
    const auto close = line.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) {
        return false;
    }
    // Fields after comm, from field 3 (state) on: majflt is field 12, starttime field 22,
    // rss field 24.
    constexpr size_t kStateIndex = 3 - 3;
    constexpr size_t kMajfltIndex = 12 - 3;
    constexpr size_t kStartIndex = 22 - 3;
    constexpr size_t kRssIndex = 24 - 3;
    std::vector<std::string> fields;
    size_t pos = close + 1;
    while (fields.size() <= kRssIndex) {
        pos = line.find_first_not_of(' ', pos);
        if (pos == std::string::npos) {
            return false;
        }
        const auto end = line.find(' ', pos);
        fields.push_back(
            line.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
        pos = end;
    }
    const auto majflt = tio::parse_leading<unsigned long long>(fields[kMajfltIndex]);
    const auto start = tio::parse_leading<unsigned long long>(fields[kStartIndex]);
    const auto rss = tio::parse_leading<long long>(fields[kRssIndex]);
    if (!majflt || !start || !rss) {
        return false;
    }
    out.comm = line.substr(open + 1, close - open - 1);
    out.state = fields[kStateIndex];
    out.major_faults = *majflt;
    out.rss_pages = *rss;
    out.start_ticks = *start;
    return true;
}

namespace {

/// python, python3, python3.11: digits and dots after "python", nothing else.
bool is_python(const std::string& comm) {
    if (comm.compare(0, 6, "python") != 0) {
        return false;
    }
    return std::all_of(comm.begin() + 6, comm.end(),
                       [](char c) { return (c >= '0' && c <= '9') || c == '.'; });
}

bool is_interpreter(const std::string& comm) {
    if (is_python(comm)) {
        return true;
    }
    for (const char* name : {"node", "bash", "sh", "dash", "ash"}) {
        if (comm == name) {
            return true;
        }
    }
    return false;
}

/// Programs telemetry names by their comm: HelixScreen, the Klipper stack,
/// camera streamers, stock vendor UIs and the daemons of printer-host images.
/// A comm is whatever the binary's builder chose, so anything else is "other".
constexpr const char* kKnownPrograms[] = {
    // HelixScreen
    "helix-screen", "helix-splash", "helix-watchdog",
    // Klipper stack, and the UIs and services beside it
    "klippy", "klipper", "klipper_mcu", "moonraker", "KlipperScreen", "crowsnest",
    // Cameras
    "ustreamer", "camera-streamer", "mjpg_streamer", "go2rtc", "janus", "webcamd",
    // Stock vendor UIs and services
    "gui", "lmd", "unisrv", "display-server", "master-server", "app-server", "audio-server",
    "wifi-server", "upgrade-server", "web-server", "firmwareExe",
    // Web servers
    "nginx", "lighttpd", "httpd", "mosquitto",
    // Display
    "Xorg", "X", "Xwayland", "weston", "cage", "lightdm", "chromium", "chromium-browser",
    // Remote access
    "dropbear", "sshd",
    // System daemons
    "init", "systemd", "systemd-journald", "systemd-logind", "systemd-udevd", "systemd-networkd",
    "systemd-resolved", "systemd-timesyncd", "udevd", "dbus-daemon", "avahi-daemon",
    "NetworkManager", "ModemManager", "wpa_supplicant", "hostapd", "dhcpcd", "dnsmasq", "udhcpc",
    "connmand", "rsyslogd", "syslogd", "klogd", "cron", "crond", "polkitd", "bluetoothd", "chronyd",
    "ntpd", "containerd", "dockerd", "snapd", "smbd", "nmbd", "getty", "agetty", "login", "busybox",
    "irqbalance", "haveged", "rngd"};

/// The kernel keeps the first 15 characters of a program's name as its comm.
constexpr size_t kCommLen = 15;

const char* known_program(const std::string& comm) {
    if (comm.empty()) {
        return nullptr;
    }
    for (const char* name : kKnownPrograms) {
        if (std::string_view(name).substr(0, kCommLen) == comm) {
            return name;
        }
    }
    return nullptr;
}

/// Printer-host services an interpreter runs, by a lowercase substring of one
/// of its arguments. First match wins, so a name that contains another
/// (moonraker-obico) comes before it.
struct InterpretedService {
    const char* needle;
    const char* label;
};
constexpr InterpretedService kInterpretedServices[] = {
    {"obico", "obico"},         {"klipperscreen", "klipperscreen"}, {"klippy", "klipper"},
    {"moonraker", "moonraker"}, {"crowsnest", "crowsnest"},         {"octoapp", "octoapp"},
    {"spoolman", "spoolman"},
};

const char* interpreted_service(std::string_view cmdline) {
    // Arguments after argv[0]: the interpreter's own path, often a venv
    // named after whatever it runs, says nothing about this process.
    const auto first_end = cmdline.find('\0');
    if (first_end == std::string_view::npos) {
        return nullptr;
    }
    std::string args(cmdline.substr(first_end + 1));
    for (char& c : args) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const auto& service : kInterpretedServices) {
        if (args.find(service.needle) != std::string::npos) {
            return service.label;
        }
    }
    return nullptr;
}

} // namespace

std::string telemetry_process_name(const std::string& comm, std::string_view cmdline) {
    if (is_interpreter(comm)) {
        const char* label = interpreted_service(cmdline);
        return label ? label : comm;
    }
    const char* known = known_program(comm);
    return known ? known : "other";
}

std::vector<ProcessRss> top_processes_by_rss(size_t count, const char* proc_root,
                                             long page_size_kb) {
    std::vector<ProcessRss> all;
#ifdef __linux__
    DIR* dir = opendir(proc_root);
    if (!dir) {
        return all;
    }
    const std::string root(proc_root);
    while (dirent* entry = readdir(dir)) {
        const char* pid = entry->d_name;
        if (pid[0] < '0' || pid[0] > '9') {
            continue;
        }
        // A process that exits between readdir() and here leaves nothing to read.
        const auto line = tio::read_file(root + "/" + pid + "/stat");
        ProcStat st;
        if (!line || !parse_proc_stat(*line, st) || st.rss_pages <= 0) {
            continue;
        }
        // Only an interpreter's arguments are read, and only to pick a fixed label.
        std::string cmdline;
        if (is_interpreter(st.comm)) {
            cmdline = tio::read_file(root + "/" + pid + "/cmdline", 4096).value_or("");
        }
        all.push_back(
            {telemetry_process_name(st.comm, cmdline), st.rss_pages * page_size_kb / 1024});
    }
    closedir(dir);
    std::sort(all.begin(), all.end(),
              [](const ProcessRss& a, const ProcessRss& b) { return a.rss_mb > b.rss_mb; });
    if (all.size() > count) {
        all.resize(count);
    }
#else
    (void)count;
    (void)proc_root;
    (void)page_size_kb;
#endif
    return all;
}

std::vector<ProcessRss> top_processes_by_rss(size_t count) {
#ifdef __linux__
    return top_processes_by_rss(count, "/proc", sysconf(_SC_PAGESIZE) / 1024);
#else
    (void)count;
    return {};
#endif
}

std::optional<ProcStat> read_proc_stat(const char* stat_path) {
#ifdef __linux__
    const auto line = tio::read_file(stat_path);
    ProcStat st;
    if (line && parse_proc_stat(*line, st)) {
        return st;
    }
#else
    (void)stat_path;
#endif
    return std::nullopt;
}

namespace {

/// A kernel symbol name as kallsyms spells it: a letter or '_' first, then
/// letters, digits, '_' and '.'.
bool is_kernel_symbol(std::string_view name) {
    const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    if (name.empty() || !(letter(name.front()) || name.front() == '_')) {
        return false;
    }
    return std::all_of(name.begin() + 1, name.end(), [&](char c) {
        return letter(c) || (c >= '0' && c <= '9') || c == '_' || c == '.';
    });
}

} // namespace

std::optional<std::string> parse_proc_wchan(const std::string& text) {
    constexpr size_t kMaxLen = 31;
    const auto token = tio::trim(text);
    // The kernel writes "0" for a thread that is not waiting anywhere.
    if (token.empty() || token == "0") {
        return std::nullopt;
    }
    // A kernel with no symbol names prints the channel's address instead.
    if (!is_kernel_symbol(token)) {
        return std::nullopt;
    }
    return std::string(token.substr(0, kMaxLen));
}

std::optional<std::string> read_main_thread_wchan(const char* wchan_path) {
#ifdef __linux__
    const auto text = tio::read_file(wchan_path);
    if (text) {
        return parse_proc_wchan(*text);
    }
#else
    (void)wchan_path;
#endif
    return std::nullopt;
}

MemoryInfo get_system_memory_info() {
    MemoryInfo info;

#ifdef __linux__
    const std::string meminfo = tio::read_file("/proc/meminfo").value_or("");
    info.total_kb = static_cast<size_t>(parse_meminfo_kb(meminfo, "MemTotal"));
    info.available_kb = static_cast<size_t>(parse_meminfo_kb(meminfo, "MemAvailable"));
    info.free_kb = static_cast<size_t>(parse_meminfo_kb(meminfo, "MemFree"));
    info.swap_free_kb = static_cast<size_t>(parse_meminfo_kb(meminfo, "SwapFree"));

    // Fallback: if MemAvailable not present (older kernels), estimate from free
    if (info.available_kb == 0 && info.free_kb > 0) {
        info.available_kb = info.free_kb; // Conservative estimate
    }

#elif defined(HELIX_PLATFORM_ESP32)
    // General allocations (LVGL draw buffers and image decodes included) come
    // from PSRAM, so PSRAM is the memory "available" heuristics are about.
    // Only O(1) counters: the largest free block is not reported, because
    // finding it walks every PSRAM block with interrupts masked for 20-30ms,
    // and the RGB panel's bounce-buffer refill misses for the whole walk.
    info.total_kb = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024;
    info.free_kb = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
    info.available_kb = info.free_kb;

#elif defined(__APPLE__)
    // For available, we use a rough heuristic based on VM stats
    mach_port_t host = mach_host_self();
    vm_size_t page_size;
    host_page_size(host, &page_size);

    vm_statistics64_data_t vm_stats;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm_stats, &count) == KERN_SUCCESS) {
        // Free + inactive pages are roughly "available"
        size_t free_pages = vm_stats.free_count + vm_stats.inactive_count;
        info.free_kb = (vm_stats.free_count * page_size) / 1024;
        info.available_kb = (free_pages * page_size) / 1024;
    }

    int mib[2] = {CTL_HW, HW_MEMSIZE};
    int64_t memsize = 0;
    size_t len = sizeof(memsize);
    if (sysctl(mib, 2, &memsize, &len, nullptr, 0) == 0) {
        info.total_kb = static_cast<size_t>(memsize / 1024);
    }
#endif

    return info;
}

bool is_gcode_3d_render_safe(size_t file_size_bytes) {
    // Environment variable to force memory failure for testing
    // Usage: HELIX_FORCE_GCODE_MEMORY_FAIL=1 ./helix-screen --test
    if (helix::env_flag("HELIX_FORCE_GCODE_MEMORY_FAIL")) {
        spdlog::debug(
            "[memory_utils] HELIX_FORCE_GCODE_MEMORY_FAIL=1 - forcing memory check failure");
        return false;
    }

    MemoryInfo mem = get_system_memory_info();

    // If we can't read memory info, be conservative - allow only small files
    if (mem.available_kb == 0) {
        return file_size_bytes < GCodeMemoryLimits::kMaxFileSizeConstrained;
    }

    if (mem.available_kb < GCodeMemoryLimits::kMinAvailableKb) {
        return false;
    }

    size_t max_file_size = mem.is_low_memory() ? GCodeMemoryLimits::kMaxFileSizeConstrained
                                               : GCodeMemoryLimits::kMaxFileSizeNormal;

    if (file_size_bytes > max_file_size) {
        return false;
    }

    size_t estimated_memory_kb = (file_size_bytes * GCodeMemoryLimits::kExpansionFactor) / 1024;

    // Check if we have enough headroom (need at least 2x the estimated memory as buffer)
    return mem.available_kb > (estimated_memory_kb * 2);
}

bool is_gcode_2d_streaming_safe_impl(size_t file_size_bytes, size_t available_kb, size_t total_kb,
                                     int display_width, int display_height,
                                     bool cache_dir_is_ram_backed) {
    // 2D streaming mode memory requirements:
    // 1. Layer index: one StreamingLayerEntry per layer, estimating 1 layer per
    //    500 bytes of G-code. Priced from the struct itself, so the gate cannot
    //    reserve less per layer than GCodeLayerIndex allocates.
    // 2. LRU layer cache: the budget GCodeStreamingController hands this RAM
    //    tier. Adaptive mode may shrink it under pressure, never raise it, so
    //    the tier budget is the ceiling to reserve.
    // 3. Ghost buffer: display_width * display_height * 4 bytes (ARGB8888)
    // 4. Safety margin: 3MB for other allocations
    // 5. Spill: the downloaded file itself when the cache directory is
    //    RAM-backed. tmpfs/ramfs bytes ARE memory and, on a device without
    //    swap, nothing can reclaim them while the file stays cached; on real
    //    storage the download costs no RAM at all.

    const size_t estimated_layers = file_size_bytes / 500;
    const size_t layer_index_kb = (estimated_layers * sizeof(gcode::StreamingLayerEntry)) / 1024;
    const size_t lru_cache_kb =
        gcode::GCodeLayerCache::budget_tier_for_total_ram_kb(total_kb).budget_bytes / 1024;
    const size_t ghost_buffer_kb =
        (static_cast<size_t>(display_width) * static_cast<size_t>(display_height) * 4) / 1024;
    constexpr size_t safety_margin_kb = 3 * 1024;
    const size_t spill_kb = cache_dir_is_ram_backed ? file_size_bytes / 1024 : 0;

    const size_t total_needed_kb =
        layer_index_kb + lru_cache_kb + ghost_buffer_kb + safety_margin_kb + spill_kb;

    spdlog::trace("[memory_utils] 2D streaming: need {}KB (index={}KB, cache={}KB, "
                  "ghost={}KB@{}x{}, margin={}KB, spill={}KB), available={}KB",
                  total_needed_kb, layer_index_kb, lru_cache_kb, ghost_buffer_kb, display_width,
                  display_height, safety_margin_kb, spill_kb, available_kb);

    return available_kb > total_needed_kb;
}

bool is_gcode_2d_streaming_safe(size_t file_size_bytes) {
    if (helix::env_flag("HELIX_FORCE_GCODE_MEMORY_FAIL")) {
        spdlog::debug(
            "[memory_utils] HELIX_FORCE_GCODE_MEMORY_FAIL=1 - forcing memory check failure");
        return false;
    }

    MemoryInfo mem = get_system_memory_info();

    if (mem.available_kb == 0) {
        // Can't read memory - allow files up to 50MB (conservative for streaming)
        return file_size_bytes < 50 * 1024 * 1024;
    }

    int display_width = 800;  // fallback
    int display_height = 480; // fallback
    lv_display_t* disp = lv_display_get_default();
    if (disp) {
        display_width = lv_display_get_horizontal_resolution(disp);
        display_height = lv_display_get_vertical_resolution(disp);
    }

    // Resolved with the creating call, not peek_helix_cache_dir(): a directory
    // that does not exist yet cannot be stat'd, and an unclassifiable path
    // reads as storage — which is exactly the under-count this term exists to
    // prevent. Same subdir the G-code preview downloads into.
    const bool cache_dir_is_ram_backed = paths::is_ram_backed(get_helix_cache_dir("gcode_temp"));

    return is_gcode_2d_streaming_safe_impl(file_size_bytes, mem.available_kb, mem.total_kb,
                                           display_width, display_height, cache_dir_is_ram_backed);
}

// OOM priority

bool parse_oom_score_adj(const char* value, int& out) {
    if (value == nullptr || *value == '\0')
        return false;

    errno = 0;
    char* end = nullptr;
    long parsed = std::strtol(value, &end, 10);

    // Reject trailing garbage ("300x") and overflow outright rather than
    // silently applying a half-understood number to the OOM killer.
    if (errno != 0 || end == value || *end != '\0')
        return false;

    if (parsed == 0)
        return false; // documented "leave this process alone"

    if (parsed > 1000)
        parsed = 1000;
    if (parsed < -1000)
        parsed = -1000;

    out = static_cast<int>(parsed);
    return true;
}

bool write_oom_score_adj(int adj, const char* path) {
    return tio::write_file(path, fmt::format("{}", adj));
}

bool apply_oom_score_adj_from_env() {
    int adj = 0;
    if (!parse_oom_score_adj(std::getenv("HELIX_OOM_SCORE_ADJ"), adj))
        return false;

    if (!write_oom_score_adj(adj, "/proc/self/oom_score_adj")) {
        // Never fatal. A kiosk on a non-Linux host has no /proc, and lowering
        // the value without CAP_SYS_RESOURCE is refused.
        spdlog::debug("[Memory] Could not set oom_score_adj to {}", adj);
        return false;
    }

    spdlog::debug("[Memory] oom_score_adj set to {} — helix-screen volunteers as "
                  "the first OOM victim so Klipper survives",
                  adj);
    return true;
}

bool heap_trim_due(uint32_t now_ms, std::optional<uint32_t> last_trim_ms) {
    if (!last_trim_ms)
        return true;
    // Unsigned subtraction is the elapsed time across a tick wrap.
    return static_cast<uint32_t>(now_ms - *last_trim_ms) >= kHeapTrimMinIntervalMs;
}

std::optional<size_t> allocator_free_bytes() {
#if defined(HELIX_HAS_MALLINFO2)
    return static_cast<size_t>(mallinfo2().fordblks);
#elif defined(HELIX_HAS_MALLINFO)
    // The int fields wrap above 2 GB, so a negative reading is unreadable.
    const int free_bytes = mallinfo().fordblks;
    if (free_bytes < 0)
        return std::nullopt;
    return static_cast<size_t>(free_bytes);
#else
    return std::nullopt;
#endif
}

bool should_trim_heap_periodically(HeapTrimState& state, std::optional<size_t> free_bytes,
                                   uint32_t now_ms, HeapReadReason reason, size_t threshold_bytes) {
    if (!free_bytes)
        return false;
    if (*free_bytes < threshold_bytes) {
        state.lowest_free.reset();
        state.rss_rise_pending = false;
        return false;
    }
    if (reason == HeapReadReason::kRssRose)
        state.rss_rise_pending = true;
    // With no low recorded, reaching the threshold is itself the rise.
    const size_t rise = state.lowest_free ? *free_bytes - std::min(*state.lowest_free, *free_bytes)
                                          : threshold_bytes;
    const bool stranded = state.rss_rise_pending || rise >= threshold_bytes;
    if (!stranded || !heap_trim_due(now_ms, state.last_trim_ms)) {
        // Refused, not consumed: the low keeps following the free space down.
        if (state.lowest_free)
            state.lowest_free = std::min(*state.lowest_free, *free_bytes);
        return false;
    }
    state.last_trim_ms = now_ms;
    state.lowest_free = *free_bytes;
    state.rss_rise_pending = false;
    return true;
}

HeapReadReason heap_read_due(HeapReadGate& gate, size_t rss_kb, uint32_t now_ms,
                             size_t threshold_bytes) {
    if (!gate.lowest_rss_kb || rss_kb < *gate.lowest_rss_kb)
        gate.lowest_rss_kb = rss_kb;
    const size_t risen = rss_kb - *gate.lowest_rss_kb;
    const bool backstop =
        !gate.last_read_ms ||
        static_cast<uint32_t>(now_ms - *gate.last_read_ms) >= kHeapTrimReadBackstopMs;
    const bool rose = risen >= threshold_bytes / 1024;
    if (!rose && !backstop)
        return HeapReadReason::kNotDue;
    gate.last_read_ms = now_ms;
    gate.lowest_rss_kb = rss_kb;
    return rose ? HeapReadReason::kRssRose : HeapReadReason::kBackstop;
}

bool release_free_heap(const char* reason) {
#if HELIX_HAS_MALLOC_TRIM
    int64_t rss_before = 0, rss_after = 0, hwm = 0;
    read_memory_stats(rss_before, hwm);
    const auto start = std::chrono::steady_clock::now();
    malloc_trim(0);
    const auto took = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start);
    read_memory_stats(rss_after, hwm);
    spdlog::debug("[Memory] Heap trim{}: RSS {} -> {} kB ({} kB returned) in {} us",
                  reason ? fmt::format(" ({})", reason) : std::string(), rss_before, rss_after,
                  rss_before - rss_after, took.count());
    return true;
#else
    (void)reason;
    return false;
#endif
}

} // namespace helix
