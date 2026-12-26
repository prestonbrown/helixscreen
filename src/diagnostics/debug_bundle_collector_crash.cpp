// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/text_io.h"
#include "debug_bundle_collector_internal.h"
#include "helix_install_roots.h"
#include "system/debug_bundle_collector.h"
#include "system/kernel_log.h"
#include "system/text_sanitizer.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>

#include "hv/json.hpp"

using json = nlohmann::json;
namespace helix {

using debug_bundle_collector_detail::read_uptime_s;

// Kernel kill and crash records

namespace {

/// The newest kill/crash lines and whole OOM reports seen so far, each bounded
/// as they arrive so a large kernel ring never sits in memory whole.
struct KernelKillLines {
    std::deque<std::string> kept;
    size_t matched = 0;
    /// Finished OOM reports, oldest first; `report` is the one being read.
    std::deque<std::vector<std::string>> reports;
    std::vector<std::string> report;
    size_t reports_matched = 0;
    size_t report_body_kept = 0;
    size_t report_tail_kept = 0;
    /// Lines of the report being read that its line cap left out since the
    /// last line kept.
    size_t report_omitted = 0;
    std::optional<double> report_start_s;
    bool in_report = false;

    static std::string normalize(std::string line) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > DebugBundleCollector::kKernelLogMaxLineBytes)
            line.resize(DebugBundleCollector::kKernelLogMaxLineBytes);
        return line;
    }

    /// Note placed where the cap left lines out, so a reader knows the task
    /// table has a gap.
    std::string omission_note() const {
        return "[helix] " + std::to_string(report_omitted) + " lines of this OOM report not kept";
    }

    /// A report ends at its closing line ("Killed process" or a no-kill
    /// outcome), when a line arrives more than kKernelOomReportMaxGapS past its
    /// opening timestamp, when another report starts, or when the log ends.
    void close_report() {
        if (!in_report)
            return;
        in_report = false;
        report_start_s.reset();
        report_body_kept = 0;
        report_tail_kept = 0;
        if (report_omitted > 0) {
            report.push_back(omission_note());
            report_omitted = 0;
        }
        reports.push_back(std::move(report));
        report.clear();
        while (reports.size() > DebugBundleCollector::kKernelOomReportMaxReports)
            evict_one_report();
    }

    /// Whether @p r ended by killing helix-screen: the report a bundle about our
    /// own death exists to carry.
    static bool killed_helix(const std::vector<std::string>& r) {
        const size_t from = r.size() > 4 ? r.size() - 4 : 0;
        for (size_t i = from; i < r.size(); ++i) {
            if (helix::text_io::contains_ignore_case(r[i], "killed process") &&
                r[i].find("(helix-screen)") != std::string::npos)
                return true;
        }
        return false;
    }

    /// Drop the oldest report, other than the newest, that did not kill
    /// helix-screen; the oldest of all when every older one did.
    void evict_one_report() {
        const auto older_end = std::prev(reports.end());
        const auto other = std::find_if(reports.begin(), older_end,
                                        [](const auto& r) { return !killed_helix(r); });
        reports.erase(other != older_end ? other : reports.begin());
    }

    void feed(std::string line, size_t max_lines) {
        line = normalize(std::move(line));
        if (line.empty())
            return;
        // The kill lines go to `kept` whether or not they sit in a report, so
        // that list is the same with and without the reports.
        const bool kill_line = DebugBundleCollector::is_kernel_kill_line(line);
        if (kill_line) {
            ++matched;
            kept.push_back(line);
            while (kept.size() > max_lines)
                kept.pop_front();
        }
        if (DebugBundleCollector::is_kernel_oom_report_start(line)) {
            close_report();
            in_report = true;
            ++reports_matched;
            report_start_s = helix::kernel_log::stamp_seconds(line);
            report.push_back(std::move(line));
            report_body_kept = 1;
            return;
        }
        if (!in_report)
            return;
        // Close an unclosed report before keeping a line from a later moment
        // so unrelated kernel traffic cannot ride inside it.
        if (report_start_s) {
            if (const auto stamp = helix::kernel_log::stamp_seconds(line);
                stamp && std::fabs(*stamp - *report_start_s) >
                             DebugBundleCollector::kKernelOomReportMaxGapS) {
                close_report();
                return;
            }
        }
        // Everything up to the kill is the report: the invoking task, its call
        // trace, Mem-Info, the per-order free lists and the task table. Only
        // the OOM killer's own closing lines may pass the body cap, up to a
        // fixed reserve, so unrelated fault lines cannot grow the report.
        const bool ends = DebugBundleCollector::is_kernel_oom_report_end(line);
        const bool tail = ends || DebugBundleCollector::is_kernel_oom_report_tail(line);
        if (report_body_kept < DebugBundleCollector::kKernelOomReportMaxLines) {
            report.push_back(std::move(line));
            ++report_body_kept;
        } else if (tail && report_tail_kept < DebugBundleCollector::kKernelOomReportTailReserve) {
            if (report_omitted > 0) {
                report.push_back(omission_note());
                report_omitted = 0;
            }
            report.push_back(std::move(line));
            ++report_tail_kept;
        } else {
            ++report_omitted;
        }
        if (ends)
            close_report();
    }

    /// The section; closes a report still open at the end of the log.
    json to_section(const std::string& source) {
        close_report();
        json lines = json::array();
        for (const auto& l : kept)
            lines.push_back(helix::sanitize_value(l));
        json oom_reports = json::array();
        for (const auto& r : reports) {
            json report_lines = json::array();
            for (const auto& l : r)
                report_lines.push_back(helix::sanitize_value(l));
            oom_reports.push_back(std::move(report_lines));
        }
        return json{{"source", source},
                    {"matched", matched},
                    {"truncated", matched > kept.size()},
                    {"lines", lines},
                    {"oom_reports", oom_reports},
                    {"reports_matched", reports_matched},
                    {"reports_truncated", reports_matched > reports.size()}};
    }
};

} // namespace

namespace debug_bundle_collector_detail {

/// Seconds since boot, the clock dmesg stamps its lines with; -1 if unknown.
double read_uptime_s() {
    std::ifstream f("/proc/uptime");
    double up = -1.0;
    if (f.good())
        f >> up;
    return f.fail() ? -1.0 : up;
}

} // namespace debug_bundle_collector_detail

bool DebugBundleCollector::is_kernel_kill_line(const std::string& line) {
    // Matched case-insensitively: "Out of memory: Killed process" and a memory
    // cgroup's "Memory cgroup out of memory" are the same finding. The fault
    // spellings cover x86 ("segfault", "general protection"), MIPS ("sending
    // SIGSEGV") and ARM ("Unhandled fault", "unhandled level N ... fault").
    static const std::vector<std::string> kNeedles = {
        "out of memory",   "killed process", "invoked oom-killer", "oom-kill:",
        "oom_reaper",      "segfault",       "general protection", "sending sigsegv",
        "unhandled fault", "unhandled level"};
    const std::string lower = helix::text_io::to_lower(line);
    return std::any_of(kNeedles.begin(), kNeedles.end(),
                       [&](const std::string& n) { return lower.find(n) != std::string::npos; });
}

bool DebugBundleCollector::is_kernel_oom_report_start(const std::string& line) {
    return helix::text_io::contains_ignore_case(line, "invoked oom-killer");
}

bool DebugBundleCollector::is_kernel_oom_report_end(const std::string& line) {
    const std::string lower = helix::text_io::to_lower(line);
    return lower.find("killed process") != std::string::npos ||
           lower.find("skip killing the task") != std::string::npos ||
           lower.find("is already exiting") != std::string::npos ||
           lower.find("no killable processes") != std::string::npos;
}

bool DebugBundleCollector::is_kernel_oom_report_tail(const std::string& line) {
    if (is_kernel_oom_report_end(line))
        return true;
    const std::string lower = helix::text_io::to_lower(line);
    return lower.find("oom-kill:") != std::string::npos ||
           lower.find("out of memory: kill") != std::string::npos;
}

json DebugBundleCollector::filter_kernel_log(const std::string& text, const std::string& source,
                                             size_t max_lines) {
    KernelKillLines acc;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        acc.feed(std::move(line), max_lines);
    return acc.to_section(source);
}

json DebugBundleCollector::collect_kernel_log() {
    KernelKillLines acc;
    const std::string source = helix::kernel_log::read_lines(
        [&acc](std::string line) { acc.feed(std::move(line), kKernelLogMaxLines); },
        [&acc] { acc = KernelKillLines{}; });
    json section = source.empty()
                       ? json{{"source", "none"},
                              {"note", "kernel log not readable here (dmesg and /dev/kmsg denied "
                                       "or absent)"}}
                       : acc.to_section(source);

    // Kernel stamps are seconds since boot; uptime turns them into "how long ago".
    section["uptime_s"] = read_uptime_s();

    // The kernel log describes the machine HelixScreen runs on. Whether that is
    // also the printer's host decides whether a Klippy kill could appear in it.
    section["same_host_as_moonraker"] = moonraker_on_this_host();

    return section;
}

// Crash report (human-readable, persists after crash.txt consumed)

std::string DebugBundleCollector::collect_crash_report_txt(const std::string& config_dir) {
    std::string path = config_dir + "/crash_report.txt";
    try {
        std::ifstream file(path);
        if (!file.good()) {
            return {};
        }

        std::ostringstream content;
        content << file.rdbuf();
        std::string result = content.str();

        if (!result.empty()) {
            spdlog::debug("[DebugBundle] Read crash_report.txt from {}", path);
        }
        return sanitize_text_block(result);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to read crash_report.txt: {}", e.what());
        return {};
    }
}

std::string DebugBundleCollector::find_crash_txt(const std::string& config_dir) {
    // The raw crash record: the key-and-value text crash_handler writes, not JSON.
    std::vector<std::string> config_dirs = {config_dir, "config"};

    const char* home = std::getenv("HOME");
    if (home && home[0] != '\0') {
        config_dirs.push_back(std::string(home) + "/helixscreen/config");
    }

    // Every install root, not a subset: $HOME is /root on the Creality and
    // Flashforge targets and on CC1, so the home-relative entry covers none of
    // them. A root missing here is a device whose crash.txt cannot be
    // recovered from a bundle.
    for (const char* root : helix::kInstallRoots) {
        config_dirs.push_back(std::string(root) + "/config");
    }

    // The crash reporter rotates crash.txt to crash_1.txt after consuming it, so the
    // raw file is usually only available as a rotated copy. The first config root
    // holding any record decides, this install's own first; within it rotation order
    // does, newest first. Never the timestamps: a board without an RTC stamps a crash
    // before NTP with whatever time it booted with.
    static constexpr const char* suffixes[] = {"crash.txt", "crash_1.txt", "crash_2.txt",
                                               "crash_3.txt"};
    std::string best;
    try {
        for (const auto& dir : config_dirs) {
            for (const auto& suffix : suffixes) {
                std::string path = dir + "/" + suffix;
                std::ifstream file(path);
                if (!file.good()) {
                    continue;
                }
                std::ostringstream content;
                content << file.rdbuf();
                std::string result = content.str();
                if (result.empty()) {
                    continue;
                }
                spdlog::debug("[DebugBundle] Read {} from {}", suffix, path);
                best = std::move(result);
                break;
            }
            if (!best.empty()) {
                break;
            }
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Failed to read crash.txt: {}", e.what());
    }
    return best;
}

std::string DebugBundleCollector::collect_crash_txt(const std::string& config_dir) {
    const std::string raw = find_crash_txt(config_dir);
    return raw.empty() ? std::string{} : sanitize_text_block(raw);
}

std::vector<std::string> DebugBundleCollector::take_kill_oom_report(std::string& crash_txt) {
    constexpr std::string_view kKey = "kill_oom_report:";
    std::vector<std::string> report;
    std::string rest;
    rest.reserve(crash_txt.size());
    std::istringstream in(crash_txt);
    std::string line;
    while (std::getline(in, line)) {
        if (line.compare(0, kKey.size(), kKey) == 0) {
            report.push_back(line.substr(kKey.size()));
        } else {
            rest += line;
            rest += '\n';
        }
    }
    if (!report.empty()) {
        crash_txt = std::move(rest);
    }
    return report;
}

long long DebugBundleCollector::crash_record_epoch(const std::string& crash_txt) {
    constexpr std::string_view kKey = "timestamp:";
    std::istringstream in(crash_txt);
    std::string line;
    while (std::getline(in, line)) {
        if (line.compare(0, kKey.size(), kKey) == 0) {
            const auto epoch = helix::text_io::parse_leading<long long>(
                std::string_view(line).substr(kKey.size()));
            return epoch && *epoch >= 0 ? *epoch : -1;
        }
    }
    return -1;
}

} // namespace helix
