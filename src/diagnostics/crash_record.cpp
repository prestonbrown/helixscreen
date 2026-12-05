// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/crash_record.h"

#include "core/file_io.h"
#include "core/text_io.h"
#include "platform_capabilities.h"
#include "system/kernel_log.h"

#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace helix::crash_record {

bool is_crash_signal(int sig) {
    for (const int s : kCrashSignals) {
        if (s == sig) {
            return true;
        }
    }
    return false;
}

const char* signal_name(int sig) {
    switch (sig) {
    case SIGSEGV:
        return "SIGSEGV";
    case SIGABRT:
        return "SIGABRT";
    case SIGBUS:
        return "SIGBUS";
    case SIGFPE:
        return "SIGFPE";
    case SIGILL:
        return "SIGILL";
    case SIGTRAP:
        return "SIGTRAP";
    case SIGSYS:
        return "SIGSYS";
    case SIGKILL:
        return "SIGKILL";
    default:
        return "UNKNOWN";
    }
}

bool write_record_if_absent(const std::string& path, std::string_view record,
                            long process_started) {
    struct stat st {};
    if (stat(path.c_str(), &st) == 0 && static_cast<long>(st.st_mtime) < process_started) {
        unlink(path.c_str());
    }
    // O_EXCL: a record that survived the check above is the dying process's own.
    const int fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0) {
        return false;
    }
    const auto n = static_cast<ssize_t>(record.size());
    const bool ok = n > 0 && write(fd, record.data(), record.size()) == n;
    close(fd);
    if (!ok) {
        unlink(path.c_str());
    }
    return ok;
}

bool write_external(const std::string& path, int sig, const char* version, long timestamp,
                    const char* writer, long process_started) {
    char buf[256];
    const int n = std::snprintf(buf, sizeof(buf),
                                "signal:%d\nname:%s\nversion:%s\ntimestamp:%ld\nrecorded_by:%s\n",
                                sig, signal_name(sig), version, timestamp, writer);
    // An overflowed format still clears a previous run's leftover, then writes nothing:
    // the empty record write_record_if_absent() refuses.
    const size_t len = (n > 0 && n < static_cast<int>(sizeof(buf))) ? static_cast<size_t>(n) : 0;
    return write_record_if_absent(path, std::string_view(buf, len), process_started);
}

DeathRecord classify_death(const DeathFacts& facts) {
    if (!facts.was_signaled || facts.test_child) {
        return DeathRecord::None;
    }
    if (is_crash_signal(facts.signal)) {
        return DeathRecord::CrashSignal;
    }
    if (facts.signal == SIGKILL && !facts.stop_requested && !facts.update_restart) {
        return DeathRecord::Killed;
    }
    return DeathRecord::None;
}

namespace {

/// @p end - @p start for two readings of one counter; -1 when either is unknown or the
/// counter went backwards (a different cgroup, a reset).
long long counter_delta(long long start, long long end) {
    return (start >= 0 && end >= start) ? end - start : -1;
}

/// Each line of @p text in turn, without its '\n'.
template <typename Fn> void for_each_line(std::string_view text, Fn&& fn) {
    while (!text.empty()) {
        const size_t eol = text.find('\n');
        const std::string_view line = text.substr(0, eol);
        if (fn(line)) {
            return;
        }
        if (eol == std::string_view::npos) {
            return;
        }
        text.remove_prefix(eol + 1);
    }
}

bool is_plain_decimal(std::string_view s) {
    if (s.empty() || s.size() > 12) {
        return false;
    }
    int dots = 0;
    for (const char c : s) {
        if (c == '.') {
            ++dots;
        } else if (c < '0' || c > '9') {
            return false;
        }
    }
    return dots <= 1 && s.front() != '.' && s.back() != '.';
}

void add_line(std::string& out, const char* key, std::string_view value) {
    out += key;
    out += ':';
    out += value;
    out += '\n';
}

void add_number(std::string& out, const char* key, long long value) {
    add_line(out, key, std::to_string(value));
}

} // namespace

long long parse_counter(std::string_view text, std::string_view key) {
    long long value = -1;
    for_each_line(text, [&](std::string_view line) {
        if (line.size() <= key.size() || line.compare(0, key.size(), key) != 0 ||
            line[key.size()] != ' ') {
            return false;
        }
        std::string_view rest = line.substr(key.size());
        const auto v = helix::text_io::scan_number<long long>(rest);
        value = (v && *v >= 0 && (rest.empty() || rest.front() == ' ')) ? *v : -1;
        return true;
    });
    return value;
}

std::string parse_psi_avg10(std::string_view pressure, std::string_view kind) {
    std::string value;
    for_each_line(pressure, [&](std::string_view line) {
        if (line.size() <= kind.size() || line.compare(0, kind.size(), kind) != 0 ||
            line[kind.size()] != ' ') {
            return false;
        }
        constexpr std::string_view kField = " avg10=";
        const size_t at = line.find(kField);
        if (at != std::string_view::npos) {
            std::string_view v = line.substr(at + kField.size());
            v = v.substr(0, v.find(' '));
            if (is_plain_decimal(v)) {
                value = std::string(v);
            }
        }
        return true;
    });
    return value;
}

std::string cgroup_v2_dir(std::string_view proc_cgroup) {
    std::string dir;
    for_each_line(proc_cgroup, [&](std::string_view line) {
        constexpr std::string_view kV2 = "0::";
        if (line.compare(0, kV2.size(), kV2) != 0) {
            return false;
        }
        const std::string_view path = line.substr(kV2.size());
        if (!path.empty() && path.front() == '/' && path.find("..") == std::string_view::npos) {
            dir = "/sys/fs/cgroup";
            if (path.size() > 1) {
                dir += path;
            }
        }
        return true;
    });
    return dir;
}

OomCounters read_oom_counters() {
    namespace tio = helix::text_io;
    OomCounters c;
    if (const auto vmstat = tio::read_file("/proc/vmstat", 16384)) {
        c.system = parse_counter(*vmstat, "oom_kill");
    }
    if (const auto self = tio::read_file("/proc/self/cgroup", 4096)) {
        const std::string dir = cgroup_v2_dir(*self);
        if (!dir.empty()) {
            if (const auto events = tio::read_file(dir + "/memory.events", 1024)) {
                c.cgroup = parse_counter(*events, "oom_kill");
            }
        }
    }
    return c;
}

namespace {

/// The text after a dmesg "[  144335.510547] " stamp and, on a kernel built with
/// CONFIG_PRINTK_CALLER, the "[ T1234] " / "[ C1] " caller id after it.
std::string_view strip_kernel_stamp(std::string_view line) {
    if (helix::kernel_log::stamp_seconds(line)) {
        line.remove_prefix(line.find(']') + 1);
        if (line.size() > 3 && line[0] == '[') {
            const size_t close = line.find(']');
            const std::string_view id = close == std::string_view::npos
                                            ? std::string_view{}
                                            : helix::text_io::trim(line.substr(1, close - 1));
            if (id.size() >= 2 && (id[0] == 'T' || id[0] == 'C') &&
                id.find_first_not_of("0123456789", 1) == std::string_view::npos) {
                line.remove_prefix(close + 1);
            }
        }
        line = helix::text_io::trim(line);
    }
    return line;
}

bool is_symbol_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '.';
}

/// The function a call-trace line names: "  rx_submit+0x44/0x30c" (arm64, x86),
/// "[<80123456>] rx_submit+0x44/0x30c" (MIPS), or "[<c010f9a8>] (rx_submit) from
/// [<...>] (...)" (32-bit ARM). "" for anything else, including x86's unreliable
/// "? frame" entries.
std::string_view trace_frame_function(std::string_view text) {
    text = helix::text_io::trim(text);
    if (text.size() > 2 && text[0] == '[' && text[1] == '<') {
        const size_t close = text.find(">]");
        if (close == std::string_view::npos) {
            return {};
        }
        text = helix::text_io::trim(text.substr(close + 2));
    }
    if (!text.empty() && text.front() == '(') {
        text.remove_prefix(1);
    }
    size_t end = 0;
    while (end < text.size() && is_symbol_char(text[end])) {
        ++end;
    }
    if (end == 0 || end > 96) {
        return {};
    }
    const char next = end < text.size() ? text[end] : '\0';
    return (next == '+' || next == ')') ? text.substr(0, end) : std::string_view{};
}

/// Frames every OOM trace shares: the report's own printing, the OOM killer and the
/// page allocator. The first frame past them is what wanted the memory.
bool is_allocator_frame(std::string_view fn) {
    static constexpr std::string_view kParts[] = {"dump_",
                                                  "show_stack",
                                                  "unwind_backtrace",
                                                  "oom",
                                                  "out_of_memory",
                                                  "alloc_pages",
                                                  "folio_alloc",
                                                  "kmalloc",
                                                  "kmem_cache_alloc",
                                                  "get_free_pages",
                                                  "warn_alloc"};
    for (const auto part : kParts) {
        if (fn.find(part) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

/// @p value cut to characters that cannot end or open a record line, at most @p max of
/// them: task names are chosen by whoever runs the task.
std::string record_token(std::string_view value, size_t max) {
    std::string out;
    for (const char c : value) {
        if (out.size() >= max) {
            break;
        }
        if (is_symbol_char(c) || c == '/' || c == ':' || c == '-' || c == '+' || c == ' ') {
            out += c;
        }
    }
    return std::string(helix::text_io::trim(out));
}

/// The victim pid of an OOM killer's "Killed process <pid> (" line; -1 for any other.
long killed_pid(std::string_view text) {
    constexpr std::string_view kKilled = "Killed process ";
    const size_t at = text.find(kKilled);
    if (at == std::string_view::npos) {
        return -1;
    }
    std::string_view rest = text.substr(at + kKilled.size());
    const auto pid = helix::text_io::scan_number<long>(rest);
    return (pid && rest.size() >= 2 && rest.substr(0, 2) == " (") ? *pid : -1;
}

} // namespace

void OomReportScanner::feed(std::string_view line) {
    const std::string_view text = strip_kernel_stamp(line);
    const auto stamp = helix::kernel_log::stamp_seconds(line);
    if (current_ && current_stamp_s_ && stamp && *stamp - *current_stamp_s_ > kMaxReportSpanS) {
        current_.reset();
        in_trace_ = false;
    }
    constexpr std::string_view kInvoked = " invoked oom-killer:";
    if (const size_t at = text.find(kInvoked); at != std::string_view::npos) {
        OomInvocation inv;
        inv.invoker = std::string(text.substr(0, at));
        constexpr std::string_view kOrder = "order=";
        if (const size_t o = text.find(kOrder, at); o != std::string_view::npos) {
            if (const auto order =
                    helix::text_io::parse_leading<int>(text.substr(o + kOrder.size()))) {
                inv.order = *order;
            }
        }
        current_ = std::move(inv);
        current_stamp_s_ = stamp;
        in_trace_ = false;
        return;
    }
    if (const long pid = killed_pid(text); pid >= 0) {
        if (pid == victim_pid_) {
            victim_killed_ = true;
            if (current_) {
                result_ = std::move(current_);
            }
        }
        current_.reset();
        in_trace_ = false;
        return;
    }
    if (!current_) {
        return;
    }
    constexpr std::string_view kWorkqueue = "Workqueue: ";
    if (text.compare(0, kWorkqueue.size(), kWorkqueue) == 0) {
        // "Workqueue: <queue> <function>[ [module]][ (description)]": the second word.
        std::string_view rest = helix::text_io::trim(text.substr(kWorkqueue.size()));
        const size_t space = rest.find(' ');
        if (space != std::string_view::npos) {
            rest = helix::text_io::trim(rest.substr(space + 1));
            current_->function = std::string(rest.substr(0, rest.find(' ')));
        }
        return;
    }
    if (text.find("Call trace:") != std::string_view::npos ||
        text.find("Call Trace:") != std::string_view::npos) {
        in_trace_ = true;
        return;
    }
    // 32-bit ARM prints its frames with no "Call trace:" header; "[<" opens a frame
    // line on every architecture that prints addresses.
    if (in_trace_ || text.compare(0, 2, "[<") == 0) {
        const std::string_view fn = trace_frame_function(text);
        if (fn.empty() && text.find("Mem-Info") != std::string_view::npos) {
            in_trace_ = false;
        } else if (!fn.empty() && current_->function.empty() && !is_allocator_frame(fn)) {
            current_->function = std::string(fn);
        }
    }
}

bool killed_by_oom(const KillEvidence& ev) {
    return ev.oom_victim_logged != 0 &&
           (counter_delta(ev.at_start.cgroup, ev.at_death.cgroup) > 0 ||
            counter_delta(ev.at_start.system, ev.at_death.system) > 0);
}

bool killed_by_system_oom(const KillEvidence& ev) {
    return killed_by_oom(ev) && counter_delta(ev.at_start.system, ev.at_death.system) > 0;
}

std::string format_kill_record(const KillEvidence& ev, const char* version, long timestamp,
                               const char* writer) {
    std::string out;
    out.reserve(512);
    add_number(out, "signal", SIGKILL);
    add_line(out, "name", signal_name(SIGKILL));
    add_line(out, "version", version);
    add_number(out, "timestamp", timestamp);
    add_line(out, "recorded_by", writer);
    if (ev.uptime_sec >= 0) {
        add_number(out, "uptime", ev.uptime_sec);
    }

    const long long cgroup_kills = counter_delta(ev.at_start.cgroup, ev.at_death.cgroup);
    const long long system_kills = counter_delta(ev.at_start.system, ev.at_death.system);
    const char* cause = "unknown";
    if (ev.oom_victim_logged == 0) {
        // The counters moved for some other process's kill.
    } else if (cgroup_kills > 0) {
        cause = "oom_kill_in_cgroup";
    } else if (system_kills > 0) {
        cause = "oom_kill_on_system";
    }
    add_line(out, "kill_cause", cause);
    if (ev.oom_victim_logged >= 0) {
        add_number(out, "kill_oom_victim_logged", ev.oom_victim_logged);
    }
    if (cgroup_kills >= 0) {
        add_number(out, "kill_oom_kills_cgroup", cgroup_kills);
    }
    if (system_kills >= 0) {
        add_number(out, "kill_oom_kills_system", system_kills);
    }

    // parse_meminfo_kb answers 0 for a missing key; no real machine reports 0 for either.
    const uint64_t total_kb = helix::parse_meminfo_kb(ev.meminfo, "MemTotal");
    const uint64_t available_kb = helix::parse_meminfo_kb(ev.meminfo, "MemAvailable");
    if (total_kb > 0) {
        add_number(out, "kill_mem_total_kb", static_cast<long long>(total_kb));
    }
    if (available_kb > 0) {
        add_number(out, "kill_mem_available_kb", static_cast<long long>(available_kb));
    }
    const std::string psi_some = parse_psi_avg10(ev.pressure, "some");
    const std::string psi_full = parse_psi_avg10(ev.pressure, "full");
    if (!psi_some.empty()) {
        add_line(out, "kill_mem_psi_some_avg10", psi_some);
    }
    if (!psi_full.empty()) {
        add_line(out, "kill_mem_psi_full_avg10", psi_full);
    }
    if (ev.peak_rss_kb > 0) {
        add_number(out, "kill_peak_rss_kb", ev.peak_rss_kb);
    }
    if (ev.oom) {
        const std::string invoker = record_token(ev.oom->invoker, kOomInvokerMaxChars);
        const std::string function = record_token(ev.oom->function, kOomFunctionMaxChars);
        if (!invoker.empty()) {
            add_line(out, "kill_oom_invoker", invoker);
        }
        if (!function.empty()) {
            add_line(out, "kill_oom_function", function);
        }
        if (ev.oom->order >= 0 && ev.oom->order <= kOomMaxOrder) {
            add_number(out, "kill_oom_order", ev.oom->order);
        }
    }
    return out;
}

} // namespace helix::crash_record
