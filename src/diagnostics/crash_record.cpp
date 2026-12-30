// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/crash_record.h"

#include "core/file_io.h"
#include "core/text_io.h"
#include "platform_capabilities.h"
#include "system/kernel_log.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <set>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <dirent.h>
#endif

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

namespace {

/// Write all of @p data, across short writes; false on any error (ENOSPC, EFBIG, ...).
bool write_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        data.remove_prefix(static_cast<size_t>(n));
    }
    return true;
}

} // namespace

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
    bool ok = !record.empty() && write_all(fd, record);
    if (!ok && !record.empty()) {
        // The OOM report rides at the end and is most of the size: without it, the
        // kill's cause and numbers fit where the whole record did not.
        constexpr std::string_view kReport = "\nkill_oom_report:";
        const size_t at = record.find(kReport);
        if (at != std::string_view::npos && ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0) {
            ok = write_all(fd, record.substr(0, at + 1));
        }
    }
    close(fd);
    if (!ok) {
        unlink(path.c_str());
    }
    return ok;
}

namespace {

/// The "boot_id:<uuid>\n" line, read once.
struct BootIdLine {
    char text[64] = {};
    BootIdLine() {
        const int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return;
        }
        char id[40] = {};
        const ssize_t n = read(fd, id, sizeof(id) - 1);
        close(fd);
        // A UUID: 36 hex digits and dashes, then the newline.
        bool valid = n >= 36;
        for (ssize_t i = 0; valid && i < 36; ++i) {
            const char c = id[i];
            valid = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '-';
        }
        if (valid) {
            std::snprintf(text, sizeof(text), "boot_id:%.36s\n", id);
        }
    }
};

} // namespace

const char* boot_id_line() {
    // A function-local static: built once, and fully, before any caller sees it.
    static const BootIdLine line;
    return line.text;
}

bool write_external(const std::string& path, int sig, const char* version, long timestamp,
                    const char* writer, long process_started) {
    char buf[320];
    const int n = std::snprintf(buf, sizeof(buf),
                                "signal:%d\nname:%s\nversion:%s\ntimestamp:%ld\nrecorded_by:%s\n%s",
                                sig, signal_name(sig), version, timestamp, writer, boot_id_line());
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

std::string record_boot_id(std::string_view record) {
    constexpr std::string_view kKey = "boot_id:";
    std::string id;
    for_each_line(record, [&](std::string_view line) {
        if (line.compare(0, kKey.size(), kKey) != 0) {
            return false;
        }
        id = std::string(helix::text_io::trim(line.substr(kKey.size())));
        return true;
    });
    return id;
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

void read_memory_events(std::string_view memory_events, OomCounters& counters) {
    counters.cgroup = parse_counter(memory_events, "oom_kill");
    counters.cgroup_limit = parse_counter(memory_events, "oom");
}

long long parse_memory_peak_kb(std::string_view memory_peak) {
    const auto bytes = helix::text_io::scan_number<long long>(memory_peak);
    return (bytes && *bytes >= 0 && helix::text_io::trim(memory_peak).empty()) ? *bytes / 1024 : -1;
}

long long read_cgroup_memory_peak_kb() {
    namespace tio = helix::text_io;
    const auto self = tio::read_file("/proc/self/cgroup", 4096);
    const std::string dir = self ? cgroup_v2_dir(*self) : std::string{};
    if (dir.empty()) {
        return -1;
    }
    const auto peak = tio::read_file(dir + "/memory.peak", 64);
    return peak ? parse_memory_peak_kb(*peak) : -1;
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
                read_memory_events(*events, c);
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

/// @p line as a kill record keeps it: printable ASCII only, so it can neither end its
/// record line nor open another, cut to kOomReportMaxLineChars.
std::string report_line(std::string_view line) {
    std::string out;
    out.reserve(std::min(line.size(), kOomReportMaxLineChars));
    for (const char c : line) {
        if (out.size() >= kOomReportMaxLineChars) {
            break;
        }
        if (c >= ' ' && c <= '~') {
            out += c;
        }
    }
    return out;
}

/// The value of "<key>=" in an "oom-kill:constraint=...,oom_memcg=/x,..." line, up to
/// the next ','; "" when absent.
std::string_view oom_kill_field(std::string_view text, std::string_view key) {
    size_t at = 0;
    while ((at = text.find(key, at)) != std::string_view::npos) {
        const size_t value_at = at + key.size();
        const bool starts_field = at == 0 || text[at - 1] == ',' || text[at - 1] == ':';
        if (starts_field && value_at < text.size() && text[value_at] == '=') {
            const std::string_view rest = text.substr(value_at + 1);
            return rest.substr(0, rest.find(','));
        }
        at = value_at;
    }
    return {};
}

/// @p path as a kill record keeps a cgroup path: '/' first, then letters, digits and
/// "_.:@+-/", at most kOomMemcgMaxChars; "" for anything else.
std::string memcg_token(std::string_view path) {
    if (path.empty() || path.front() != '/' || path.size() > kOomMemcgMaxChars) {
        return {};
    }
    for (const char c : path) {
        if (!is_symbol_char(c) && c != '/' && c != ':' && c != '@' && c != '+' && c != '-') {
            return {};
        }
    }
    return std::string(path);
}

/// The limit in a memory cgroup report's "memory: usage 65536kB, limit 65536kB, failcnt
/// 42" line; -1 for any other line.
long long memcg_limit_kb(std::string_view text) {
    constexpr std::string_view kMemory = "memory: usage ";
    constexpr std::string_view kLimit = ", limit ";
    if (text.compare(0, kMemory.size(), kMemory) != 0) {
        return -1;
    }
    const size_t at = text.find(kLimit);
    if (at == std::string_view::npos) {
        return -1;
    }
    std::string_view rest = text.substr(at + kLimit.size());
    const auto kb = helix::text_io::scan_number<long long>(rest);
    return (kb && *kb >= 0 && rest.compare(0, 2, "kB") == 0) ? *kb : -1;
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

void OomReportScanner::keep_line(std::string_view line) {
    std::string kept = report_line(line);
    if (current_lines_.size() < kOomReportMaxLines) {
        current_lines_.push_back(std::move(kept));
        return;
    }
    current_tail_.push_back(std::move(kept));
    if (current_tail_.size() > kOomReportTailLines) {
        current_tail_.erase(current_tail_.begin());
        ++current_omitted_;
    }
}

std::vector<std::string> OomReportScanner::finish_lines() {
    std::vector<std::string> lines = std::move(current_lines_);
    if (current_omitted_ > 0) {
        lines.push_back("[helix] " + std::to_string(current_omitted_) +
                        " lines of this OOM report not kept");
    }
    for (auto& l : current_tail_) {
        lines.push_back(std::move(l));
    }
    current_lines_.clear();
    current_tail_.clear();
    current_omitted_ = 0;
    return lines;
}

void OomReportScanner::feed(std::string_view line) {
    const std::string_view text = strip_kernel_stamp(line);
    const auto stamp = helix::kernel_log::stamp_seconds(line);
    if (current_ && current_stamp_s_ && stamp && *stamp - *current_stamp_s_ > kMaxReportSpanS) {
        current_.reset();
        finish_lines();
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
        finish_lines();
        keep_line(line);
        return;
    }
    if (const long pid = killed_pid(text); pid >= 0) {
        if (pid == victim_pid_) {
            victim_killed_ = true;
            if (current_) {
                // Kernels before the oom-kill: line say it only here.
                if (current_->constraint.empty() &&
                    text.compare(0, 27, "Memory cgroup out of memory") == 0) {
                    current_->constraint = "CONSTRAINT_MEMCG";
                }
                result_ = std::move(current_);
                keep_line(line);
                result_lines_ = finish_lines();
            }
        }
        current_.reset();
        finish_lines();
        in_trace_ = false;
        return;
    }
    if (!current_) {
        return;
    }
    keep_line(line);
    constexpr std::string_view kOomKill = "oom-kill:";
    if (text.compare(0, kOomKill.size(), kOomKill) == 0) {
        current_->constraint =
            record_token(oom_kill_field(text, "constraint"), kOomInvokerMaxChars);
        current_->memcg = memcg_token(oom_kill_field(text, "oom_memcg"));
        return;
    }
    if (const long long limit = memcg_limit_kb(text); limit >= 0) {
        current_->memcg_limit_kb = limit;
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

namespace {

/// "<N>[ KiB| MiB| GiB]" in kB; bytes when no unit follows. nullopt when not a number.
std::optional<long long> drm_size_kb(std::string_view value) {
    const auto n = helix::text_io::scan_number<long long>(value);
    if (!n || *n < 0) {
        return std::nullopt;
    }
    const std::string_view unit = helix::text_io::trim(value);
    if (unit.empty()) {
        return *n / 1024;
    }
    if (unit == "KiB") {
        return *n;
    }
    if (unit == "MiB") {
        return *n * 1024;
    }
    if (unit == "GiB") {
        return *n * 1024 * 1024;
    }
    return std::nullopt;
}

} // namespace

std::optional<DrmClientMemory> parse_drm_fdinfo(std::string_view fdinfo) {
    DrmClientMemory client;
    bool is_drm = false;
    long long resident = -1;
    long long total = -1;
    long long legacy = -1;
    auto add = [](long long& sum, long long kb) { sum = (sum < 0 ? 0 : sum) + kb; };
    for_each_line(fdinfo, [&](std::string_view line) {
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return false;
        }
        const std::string_view key = line.substr(0, colon);
        const std::string_view value = helix::text_io::trim(line.substr(colon + 1));
        if (key == "drm-driver") {
            is_drm = true;
            client.driver = std::string(value);
        } else if (key == "drm-client-id") {
            client.client_id = helix::text_io::parse_leading<long long>(value).value_or(-1);
        } else if (key.rfind("drm-resident-", 0) == 0) {
            if (const auto kb = drm_size_kb(value)) {
                add(resident, *kb);
            }
        } else if (key.rfind("drm-total-", 0) == 0) {
            if (const auto kb = drm_size_kb(value)) {
                add(total, *kb);
            }
        } else if (key.rfind("drm-memory-", 0) == 0) {
            if (const auto kb = drm_size_kb(value)) {
                add(legacy, *kb);
            }
        }
        return false;
    });
    if (!is_drm) {
        return std::nullopt;
    }
    client.total_kb = resident >= 0 ? resident : (total >= 0 ? total : legacy);
    return client;
}

std::string driver_token(std::string_view driver) {
    std::string out;
    for (const char c : driver) {
        if (out.size() >= kOomInvokerMaxChars) {
            break;
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '-') {
            out += c;
        }
    }
    return out;
}

GpuMemorySample sum_drm_clients(const std::vector<DrmClientMemory>& clients) {
    std::set<std::string> drivers;
    std::set<std::pair<std::string, long long>> counted;
    GpuMemorySample sample;
    for (const auto& c : clients) {
        if (!c.driver.empty()) {
            drivers.insert(driver_token(c.driver));
        }
        if (c.client_id >= 0 && !counted.insert({c.driver, c.client_id}).second) {
            continue;
        }
        if (c.total_kb >= 0) {
            sample.total_kb = (sample.total_kb < 0 ? 0 : sample.total_kb) + c.total_kb;
        }
    }
    for (const auto& d : drivers) {
        if (d.empty()) {
            continue;
        }
        if (!sample.drivers.empty()) {
            sample.drivers += ' ';
        }
        sample.drivers += d;
    }
    return sample;
}

GpuMemorySample read_gpu_memory(long pid, const std::string& proc_root) {
#ifdef __linux__
    const std::string proc = proc_root + "/" + std::to_string(pid);
    DIR* dir = ::opendir((proc + "/fd").c_str());
    if (dir == nullptr) {
        return {};
    }
    std::vector<DrmClientMemory> clients;
    while (const dirent* entry = ::readdir(dir)) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue;
        }
        char target[64];
        const std::string link = proc + "/fd/" + entry->d_name;
        const ssize_t n = ::readlink(link.c_str(), target, sizeof(target) - 1);
        constexpr std::string_view kDri = "/dev/dri/";
        if (n <= 0 || std::string_view(target, static_cast<size_t>(n)).rfind(kDri, 0) != 0) {
            continue;
        }
        const auto text =
            helix::text_io::read_file(proc + "/fdinfo/" + entry->d_name, 8192).value_or("");
        if (auto client = parse_drm_fdinfo(text)) {
            clients.push_back(std::move(*client));
        } else {
            // A driver that prints no fdinfo stats: the node's name says a GPU is open.
            const std::string_view path(target, static_cast<size_t>(n));
            clients.push_back({std::string(path.substr(kDri.size())), -1, -1});
        }
    }
    ::closedir(dir);
    return sum_drm_clients(clients);
#else
    (void)pid;
    (void)proc_root;
    return {};
#endif
}

ChildWaitResult wait_for_child(pid_t child, pid_t& splash_pid, const ChildWaitHooks& hooks) {
    struct PidFd {
        int fd;
        ~PidFd() {
            if (fd >= 0) {
                close(fd);
            }
        }
        void drop() {
            if (fd >= 0) {
                close(fd);
            }
            fd = -1;
        }
    } pidfd{hooks.open_pidfd ? hooks.open_pidfd(child) : -1};
    if (pidfd.fd < 0) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            spdlog::info("[Watchdog] No pidfd for the child (the kernel, the libc headers or "
                         "a seccomp policy has none); waiting without GPU samples");
        }
    }
    ChildWaitResult r;
    while (true) {
        if (hooks.stop_requested && hooks.stop_requested()) {
            r.outcome = ChildWaitOutcome::StopRequested;
            return r;
        }
        pid_t result;
        if (pidfd.fd >= 0) {
            struct pollfd pfd {
                pidfd.fd, POLLIN, 0
            };
            const int ready = poll(&pfd, 1, hooks.sample_interval_ms);
            if (ready == 0) {
                if (!hooks.sample || !hooks.sample()) {
                    pidfd.drop();
                }
                if (splash_pid > 0 && waitpid(splash_pid, nullptr, WNOHANG) == splash_pid) {
                    splash_pid = 0;
                }
                continue;
            }
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            if (ready < 0 || (pfd.revents & (POLLNVAL | POLLERR)) != 0) {
                spdlog::info("[Watchdog] Polling the child's pidfd failed; waiting without GPU "
                             "samples");
                pidfd.drop();
                continue;
            }
        }
        result = wait4(-1, &r.status, 0, &r.usage);
        if (result == child) {
            r.outcome = ChildWaitOutcome::Exited;
            return r;
        }
        if (result > 0) {
            if (result == splash_pid) {
                spdlog::debug("[Watchdog] Splash process reaped (PID {})", splash_pid);
                splash_pid = 0;
            }
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        r.outcome = ChildWaitOutcome::Error;
        r.error = errno;
        return r;
    }
}

void note_gpu_sample(KillEvidence& ev, const GpuMemorySample& sample) {
    if (!sample.drivers.empty()) {
        ev.gpu_drivers = sample.drivers;
    }
    if (sample.total_kb >= 0) {
        ev.gpu_mem_kb = sample.total_kb;
        ev.gpu_mem_peak_kb = std::max(ev.gpu_mem_peak_kb, sample.total_kb);
    }
}

bool killed_by_oom(const KillEvidence& ev) {
    return ev.oom_victim_logged != 0 &&
           (counter_delta(ev.at_start.cgroup, ev.at_death.cgroup) > 0 ||
            counter_delta(ev.at_start.system, ev.at_death.system) > 0);
}

OomScope oom_scope(const KillEvidence& ev) {
    if (!killed_by_oom(ev)) {
        return OomScope::None;
    }
    if (ev.oom && !ev.oom->constraint.empty()) {
        return ev.oom->constraint == "CONSTRAINT_MEMCG" ? OomScope::Cgroup : OomScope::System;
    }
    return counter_delta(ev.at_start.cgroup_limit, ev.at_death.cgroup_limit) > 0 ? OomScope::Cgroup
                                                                                 : OomScope::System;
}

const char* kill_cause_name(OomScope scope) {
    switch (scope) {
    case OomScope::Cgroup:
        return "oom_kill_in_cgroup";
    case OomScope::System:
        return "oom_kill_on_system";
    case OomScope::None:
        break;
    }
    return "unknown";
}

OomScope oom_scope_from_cause(std::string_view cause) {
    for (const OomScope scope : {OomScope::Cgroup, OomScope::System}) {
        if (cause == kill_cause_name(scope)) {
            return scope;
        }
    }
    return OomScope::None;
}

bool killed_by_system_oom(const KillEvidence& ev) {
    return oom_scope(ev) == OomScope::System;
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
    out += boot_id_line();
    if (ev.uptime_sec >= 0) {
        add_number(out, "uptime", ev.uptime_sec);
    }

    const long long cgroup_kills = counter_delta(ev.at_start.cgroup, ev.at_death.cgroup);
    const long long system_kills = counter_delta(ev.at_start.system, ev.at_death.system);
    add_line(out, "kill_cause", kill_cause_name(oom_scope(ev)));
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
    // MemAvailable counts free CMA, which an unmovable kernel allocation cannot use.
    // These are present only on kernels that print them; 0 is a real reading.
    static constexpr std::pair<const char*, const char*> kMeminfoKeys[] = {
        {"MemFree", "kill_mem_free_kb"},
        {"CmaTotal", "kill_mem_cma_total_kb"},
        {"CmaFree", "kill_mem_cma_free_kb"},
        {"Shmem", "kill_mem_shmem_kb"},
        {"AnonPages", "kill_mem_anon_kb"}};
    for (const auto& [meminfo_key, record_key] : kMeminfoKeys) {
        if (const auto kb = helix::find_meminfo_kb(ev.meminfo, meminfo_key)) {
            add_number(out, record_key, static_cast<long long>(*kb));
        }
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
    if (const std::string drivers = record_token(ev.gpu_drivers, kOomFunctionMaxChars);
        !drivers.empty()) {
        add_line(out, "kill_gpu_drivers", drivers);
    }
    if (ev.gpu_mem_kb >= 0) {
        add_number(out, "kill_gpu_mem_kb", ev.gpu_mem_kb);
    }
    if (ev.gpu_mem_peak_kb >= 0) {
        add_number(out, "kill_gpu_mem_peak_kb", ev.gpu_mem_peak_kb);
    }
    if (ev.cgroup_mem_peak_kb >= 0) {
        add_number(out, "kill_cgroup_mem_peak_kb", ev.cgroup_mem_peak_kb);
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
        if (const std::string constraint = record_token(ev.oom->constraint, kOomInvokerMaxChars);
            !constraint.empty()) {
            add_line(out, "kill_oom_constraint", constraint);
        }
        if (const std::string memcg = memcg_token(ev.oom->memcg); !memcg.empty()) {
            add_line(out, "kill_oom_memcg", memcg);
        }
        if (ev.oom->memcg_limit_kb >= 0) {
            add_number(out, "kill_oom_memcg_limit_kb", ev.oom->memcg_limit_kb);
        }
    }
    const size_t report_cap = kOomReportMaxLines + kOomReportTailLines + 1;
    for (size_t i = 0; i < ev.oom_report.size() && i < report_cap; ++i) {
        add_line(out, "kill_oom_report", report_line(ev.oom_report[i]));
    }
    return out;
}

} // namespace helix::crash_record
