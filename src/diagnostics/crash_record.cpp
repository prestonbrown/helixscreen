// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/crash_record.h"

#include "core/file_io.h"
#include "core/text_io.h"
#include "platform_capabilities.h"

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
    // An overflowed format still clears a previous run's leftover and claims the path,
    // then writes nothing: the empty record write_record_if_absent() refuses.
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
    if (cgroup_kills > 0) {
        cause = "oom_kill_in_cgroup";
    } else if (system_kills > 0) {
        cause = "oom_kill_on_system";
    }
    add_line(out, "kill_cause", cause);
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
    return out;
}

} // namespace helix::crash_record
