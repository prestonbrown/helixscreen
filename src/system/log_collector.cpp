// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/log_collector.h"

#include "helix_install_roots.h"
#include "logging_init.h"
#include "platform_info.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace helix::logs {

namespace {

void push_bounded(std::deque<std::string>& lines, std::string line, int max_lines) {
    lines.push_back(std::move(line));
    if (static_cast<int>(lines.size()) > max_lines) {
        lines.pop_front();
    }
}

std::string join_lines(const std::deque<std::string>& lines) {
    std::ostringstream out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0)
            out << '\n';
        out << lines[i];
    }
    return out.str();
}

std::string read_tail_lines(const std::string& path, int num_lines, std::string_view source_tag) {
    std::ifstream file(path);
    if (!file.good()) {
        return {};
    }

    std::deque<std::string> lines;
    std::string line;
    while (std::getline(file, line)) {
        push_bounded(lines, std::move(line), num_lines);
    }

    if (lines.empty()) {
        return {};
    }

    spdlog::debug("[Logs] Read {} lines from {} ({})", lines.size(), path, source_tag);
    return join_lines(lines);
}

/// Syslog files grow without bound on a host that never rotates them; a bundle only
/// wants the end, so no scan reads further back than this.
constexpr std::streamoff kSyslogScanBudgetBytes = 8 * 1024 * 1024;
constexpr std::streamoff kSyslogScanChunkBytes = 64 * 1024;

/// Hands @p path's lines to @p visit newest first, reading backwards in chunks until
/// @p visit returns false, the file start is reached, or @p budget_bytes have been
/// read. A line cut by the budget is not delivered. False when the file cannot be opened.
template <typename Visit>
bool for_each_line_backwards(const std::string& path, std::streamoff budget_bytes, Visit visit) {
    std::ifstream file(path, std::ios::binary);
    if (!file.good())
        return false;
    file.seekg(0, std::ios::end);
    std::streamoff pos = file.tellg();
    if (pos < 0)
        return true;
    const std::streamoff floor_pos = std::max<std::streamoff>(0, pos - budget_bytes);

    // Bytes after the newest newline read so far: the start of a line whose head is
    // still further back.
    std::string carry;
    bool first_chunk = true;
    while (pos > floor_pos) {
        const std::streamoff start = std::max(floor_pos, pos - kSyslogScanChunkBytes);
        std::string data(static_cast<size_t>(pos - start), '\0');
        file.seekg(start);
        file.read(data.data(), static_cast<std::streamsize>(data.size()));
        data.resize(static_cast<size_t>(file.gcount()));
        file.clear();
        data += carry;
        pos = start;

        size_t end = data.size();
        for (size_t nl = data.rfind('\n'); nl != std::string::npos && end > 0;
             nl = nl == 0 ? std::string::npos : data.rfind('\n', nl - 1)) {
            const bool trailing_empty = first_chunk && nl + 1 == end;
            if (!trailing_empty && !visit(data.substr(nl + 1, end - nl - 1)))
                return true;
            first_chunk = false;
            end = nl;
        }
        carry = data.substr(0, end);
        first_chunk = false;
    }
    // The head of the file is a whole line; a head cut by the budget is not.
    if (floor_pos == 0 && !carry.empty())
        visit(std::move(carry));
    return true;
}

/// Syslog entries look like "Apr 18 03:48:31 host helix-screen[1234]: ...".
/// Cheap substring match is good enough — our identifier prefixes don't collide
/// with anything else on these systems.
bool is_helix_line(const std::string& line) {
    return line.find("helix-screen") != std::string::npos ||
           line.find("helix-watchdog") != std::string::npos ||
           line.find("helix-splash") != std::string::npos;
}

/// A line one of our processes logged itself: its identifier with a pid.
bool is_helix_process_line(const std::string& line) {
    return line.find("helix-screen[") != std::string::npos ||
           line.find("helix-watchdog[") != std::string::npos ||
           line.find("helix-splash[") != std::string::npos;
}

} // namespace

std::string run_capture_tail(const std::string& cmd, int max_lines, std::string_view source_tag,
                             int* exit_status) {
    if (exit_status) {
        *exit_status = -1;
    }
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (!pipe) {
        spdlog::debug("[Logs] popen failed for {}: {}", source_tag, cmd);
        return {};
    }

    // fgets may return a partial line if a single line exceeds the buffer, so
    // accumulate across reads and split only on real newlines.
    std::deque<std::string> lines;
    std::array<char, 4096> buf{};
    std::string partial;
    while (std::fgets(buf.data(), static_cast<int>(buf.size()), pipe) != nullptr) {
        partial.append(buf.data());
        size_t nl;
        while ((nl = partial.find('\n')) != std::string::npos) {
            push_bounded(lines, partial.substr(0, nl), max_lines);
            partial.erase(0, nl + 1);
        }
    }
    if (!partial.empty()) {
        push_bounded(lines, std::move(partial), max_lines);
    }

    int rc = ::pclose(pipe);
    if (exit_status) {
        *exit_status = rc;
    }
    if (rc != 0) {
        spdlog::debug("[Logs] {} exited non-zero (rc={})", source_tag, rc);
    }

    if (lines.empty())
        return {};
    spdlog::debug("[Logs] Captured {} lines from {}", lines.size(), source_tag);
    return join_lines(lines);
}

std::vector<std::string> default_file_paths(const std::string& probe_root) {
    // Every place an app log has ever been found, for the case where the live
    // process cannot tell us (crash-reporter-on-next-boot). NOT a resolution
    // order: tail_file() picks the most-recently-MODIFIED readable candidate,
    // not the first hit, so a stale file at the top of the list cannot shadow
    // a fresh one further down. List position only breaks ties.
    //
    // The first three entries do mirror logging_init.cpp::resolve_log_file_path()'s
    // own fallback chain (/var/log, then $XDG_DATA_HOME, then ~/.local/share as
    // xdg_data_home()'s default). Everything after them is a path some platform
    // hook or init script pins explicitly, which resolve_log_file_path() never
    // derives on its own.
    std::vector<std::string> paths = {
        "/var/log/helix-screen.log",
    };

    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] != '\0') {
        paths.push_back(std::string(xdg) + "/helix-screen/helix.log");
    }
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        paths.push_back(std::string(home) + "/.local/share/helix-screen/helix.log");
    }
    // AD5X mod tree (ZMOD or Forge-X — see flashforge_mod_tree()). /opt/config
    // is a bind-mount of the durable mod config dir, visible at /usr/data/config
    // too, so each file has two path spellings. Two DIFFERENT streams live under
    // mod_data/log:
    //
    //   helixscreen.log — ghzserg's S80helixscreen (their fork of our init
    //     script) hardcodes LOGFILE to it and redirects the launcher subshell
    //     `>> "$LOGFILE" 2>&1`. It carries the launcher's own [helix-launcher]
    //     echoes plus crash/glibc stderr — NOT the app log. spdlog's console
    //     sink does not land here: because that redirect makes stdout a regular
    //     file, should_add_console() deliberately skips the console sink
    //     (logging_init.h — a console sink there would double-log every line).
    //   helix.log — the app's own rotating file sink, pointed here by
    //     hooks-ad5m-zmod.sh / hooks-ad5x-forgex.sh. This is the structured
    //     helix-screen log. It lives under /opt/config precisely so the mod's
    //     config archiver captures it (ZMOD's TAR_CONFIG collects /opt/config/,
    //     never /data/ — see issue #1249).
    //
    // Both are worth collecting; tail_file() picks whichever is freshest. Gated
    // on the layout so a plain host's cascade carries only paths a helix
    // install could ever have written — on hosts without the mod tree these
    // were dead stat probes.
    if (helix::flashforge_mod_tree(probe_root) != helix::FlashForgeModTree::None) {
        paths.emplace_back("/opt/config/mod_data/log/helix.log");
        paths.emplace_back("/usr/data/config/mod_data/log/helix.log");
    }

    // ${DAEMON_DIR}/logs/ holds the app's file sink (--log-file) beside
    // launcher.log. This list is only a fallback for the
    // crash-reporter-next-boot case; the live process is covered
    // authoritatively by effective_log_file_path() in tail_best().
    for (const char* root : helix::kInstallRoots) {
        paths.emplace_back(std::string(root) + "/logs/helix.log");
    }
    // Platforms that keep state off the payload log here instead, which is
    // every platform whose install root an update replaces.
    for (const char* root : helix::kStateRoots) {
        paths.emplace_back(std::string(root) + "/logs/helix.log");
    }

    const auto launcher = launcher_log_paths("", probe_root);
    paths.insert(paths.end(), launcher.begin(), launcher.end());

    // Legacy /tmp location — pre-v0.99.62 installs wrote here. Kept for
    // backward compatibility with debug bundles from older devices.
    paths.emplace_back("/tmp/helixscreen.log");
    return paths;
}

std::vector<std::string> launcher_log_paths(const std::string& install_root,
                                            const std::string& probe_root) {
    std::vector<std::string> paths;
    auto add = [&paths](std::string p) {
        if (std::find(paths.begin(), paths.end(), p) == paths.end())
            paths.push_back(std::move(p));
    };

    // config/helixscreen.init's LOGFILE: /var/log when it is persistent, else
    // the board's state root, else .helixscreen/logs beside the install, and
    // ${DAEMON_DIR}/logs only when nothing else is writable. The running
    // install's own root comes first.
    add("/var/log/helixscreen/launcher.log");
    if (!install_root.empty()) {
        add(install_root + "/logs/launcher.log");
        const auto slash = install_root.find_last_of('/');
        if (slash != std::string::npos && slash > 0)
            add(install_root.substr(0, slash) + "/.helixscreen/logs/launcher.log");
    }
    for (const char* root : helix::kInstallRoots)
        add(std::string(root) + "/logs/launcher.log");
    for (const char* root : helix::kStateRoots)
        add(std::string(root) + "/logs/launcher.log");

    // The AD5X mod's own init script pins LOGFILE to its mod_data tree, under
    // both bind-mount spellings.
    if (helix::flashforge_mod_tree(probe_root) != helix::FlashForgeModTree::None) {
        add("/opt/config/mod_data/log/helixscreen.log");
        add("/usr/data/config/mod_data/log/helixscreen.log");
    }
    return paths;
}

std::string tail_file(const std::vector<std::string>& paths, int num_lines, TailSource* source) {
    // Pick the most-recently-modified readable, non-empty file rather than the
    // first one that exists. The list is priority-ordered, but a stale leftover
    // at a higher-priority path (e.g. an old ZMOD stdout-redirect from a prior
    // install) must not shadow the log the app is writing right now. Freshness,
    // not list position, decides — an AD5X bundle once shipped a month-old log
    // for exactly this reason (#981).
    std::vector<std::pair<std::time_t, const std::string*>> candidates;
    for (const auto& path : paths) {
        struct ::stat st {};
        if (::stat(path.c_str(), &st) == 0 && st.st_size > 0) {
            candidates.emplace_back(st.st_mtime, &path);
        }
    }
    // stable_sort so that on an mtime tie the original list priority is kept.
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const auto& a, const auto& b) { return a.first > b.first; });

    // Read newest-first; skip a file that stat()'d but reads empty (e.g. became
    // unreadable between stat and open) and try the next-freshest.
    for (const auto& [mtime, path] : candidates) {
        auto result = read_tail_lines(*path, num_lines, "file");
        if (!result.empty()) {
            if (source != nullptr) {
                *source = TailSource{*path, mtime};
            }
            return result;
        }
    }
    return {};
}

namespace {

/// Whether @p line was logged by one of @p pids: its identifier ends "[<pid>]:".
bool logged_by(const std::string& line, const std::vector<long>& pids) {
    return std::any_of(pids.begin(), pids.end(), [&line](long pid) {
        return line.find("[" + std::to_string(pid) + "]:") != std::string::npos;
    });
}

} // namespace

std::string tail_syslog_from(const std::vector<std::string>& paths, int num_lines,
                             const std::vector<long>& exclude_pids) {
    if (num_lines <= 0)
        return {};
    for (const auto& path : paths) {
        std::deque<std::string> lines;
        const bool opened =
            for_each_line_backwards(path, kSyslogScanBudgetBytes, [&](std::string line) {
                // Leaving out a pid means reading runs of our own processes, so only
                // their own lines ("helix-screen[1234]:"), not other daemons' about them.
                if ((exclude_pids.empty() ? is_helix_line(line) : is_helix_process_line(line)) &&
                    !logged_by(line, exclude_pids)) {
                    lines.push_front(std::move(line));
                }
                return static_cast<int>(lines.size()) < num_lines;
            });
        if (!opened || lines.empty())
            continue;
        spdlog::debug("[Logs] Read {} syslog lines from {}", lines.size(), path);
        return join_lines(lines);
    }

    return {};
}

std::string tail_syslog(int num_lines) {
    // On embedded Linux (AD5M, AD5X, K1) the app logs via syslog to
    // /var/log/messages. The file holds all system messages, so filter down
    // to our identifiers.
    return tail_syslog_from({"/var/log/messages", "/var/log/syslog"}, num_lines);
}

namespace {

/// Whether @p boot is one journalctl's -b takes and nothing a shell would read further:
/// "0", "-1", or a boot ID's hex digits and dashes.
bool journal_boot_arg_ok(const std::string& boot) {
    if (boot == "0" || boot == "-1") {
        return true;
    }
    return boot.size() >= 32 && boot.size() <= 36 &&
           std::all_of(boot.begin(), boot.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || c == '-';
           });
}

/// "<timeout> 5 " where coreutils' or BusyBox's timeout exists: a journal on a slow card
/// must not hold the bundle up.
std::string timeout_prefix() {
    for (const char* path : {"/usr/bin/timeout", "/bin/timeout"}) {
        if (::access(path, X_OK) == 0) {
            return std::string(path) + " 5 ";
        }
    }
    return {};
}

} // namespace

std::string run_capture_tail_timed(const std::string& timeout_prefix, const std::string& cmd,
                                   int max_lines, std::string_view source_tag) {
    if (!timeout_prefix.empty()) {
        int rc = 0;
        std::string out = run_capture_tail(timeout_prefix + cmd, max_lines, source_tag, &rc);
        if (!out.empty() || rc == 0) {
            return out;
        }
        // BusyBox before 1.30 takes only `timeout -t SECS` and refuses this form with
        // nothing on stdout: run the command untimed.
    }
    return run_capture_tail(cmd, max_lines, source_tag);
}

std::string tail_journal(int num_lines, const std::string& boot) {
    // All helix sinks (systemd_sink, syslog_sink) use "helix-screen" as the
    // SYSLOG_IDENTIFIER — matches entries from both sink types in the journal.
    // `--no-pager` is critical — without it journalctl tries to invoke less
    // and hangs on a non-TTY. One boot at a time keeps days of older noise out.
    if (!journal_boot_arg_ok(boot)) {
        return {};
    }
    const int lines = num_lines > 0 ? num_lines : 2000;
    const std::string cmd = "journalctl SYSLOG_IDENTIFIER=helix-screen -b " + boot +
                            " --no-pager -n " + std::to_string(lines) + " 2>/dev/null";
    return run_capture_tail_timed(timeout_prefix(), cmd, lines, "journalctl");
}

bool crash_predates_boot(long long crash_epoch, long long now_epoch, double uptime_s) {
    if (crash_epoch < 0 || now_epoch < 0 || uptime_s < 0) {
        return false;
    }
    return static_cast<double>(crash_epoch) < static_cast<double>(now_epoch) - uptime_s;
}

DeadRun dead_run_boot(std::string_view record_boot_id, std::string_view current_boot_id,
                      long long crash_epoch, long long now_epoch, double uptime_s) {
    if (!record_boot_id.empty() && !current_boot_id.empty()) {
        return record_boot_id == current_boot_id ? DeadRun::ThisBoot : DeadRun::PreviousBoot;
    }
    return crash_predates_boot(crash_epoch, now_epoch, uptime_s) ? DeadRun::PreviousBoot
                                                                 : DeadRun::ThisBoot;
}

std::optional<long long> syslog_line_epoch(std::string_view line, long long now_epoch) {
    std::tm tm{};
    tm.tm_isdst = -1;
    auto two = [&](size_t at) -> int {
        if (at + 2 > line.size() || line[at] < '0' || line[at] > '9' || line[at + 1] < '0' ||
            line[at + 1] > '9') {
            return -1;
        }
        return (line[at] - '0') * 10 + (line[at + 1] - '0');
    };
    if (line.size() >= 19 && line[4] == '-' && line[7] == '-' && line[10] == 'T') {
        // RFC 5424: 2026-12-12T00:01:51
        const int y_hi = two(0), y_lo = two(2), mo = two(5), d = two(8), h = two(11), mi = two(14),
                  sec = two(17);
        if (y_hi < 0 || y_lo < 0 || mo < 1 || d < 1 || h < 0 || mi < 0 || sec < 0 ||
            line[13] != ':' || line[16] != ':') {
            return std::nullopt;
        }
        tm.tm_year = y_hi * 100 + y_lo - 1900;
        tm.tm_mon = mo - 1;
        tm.tm_mday = d;
        tm.tm_hour = h;
        tm.tm_min = mi;
        tm.tm_sec = sec;
        const std::time_t t = std::mktime(&tm);
        return t == static_cast<std::time_t>(-1)
                   ? std::nullopt
                   : std::optional<long long>(static_cast<long long>(t));
    }
    // BSD: "Dec 12 00:01:51" (the day space-padded: "Dec  4").
    static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (line.size() < 15 || line[3] != ' ' || line[9] != ':' || line[12] != ':') {
        return std::nullopt;
    }
    int month = -1;
    for (int i = 0; i < 12; ++i) {
        if (line.compare(0, 3, kMonths[i]) == 0) {
            month = i;
        }
    }
    int d = two(4);
    if (line[4] == ' ') {
        d = (line[5] >= '1' && line[5] <= '9') ? line[5] - '0' : -1;
    }
    const int h = two(7), mi = two(10), sec = two(13);
    if (month < 0 || d < 1 || h < 0 || mi < 0 || sec < 0) {
        return std::nullopt;
    }
    const std::time_t now = static_cast<std::time_t>(now_epoch);
    std::tm now_tm{};
    localtime_r(&now, &now_tm);
    tm.tm_year = now_tm.tm_year;
    tm.tm_mon = month;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = sec;
    std::time_t t = std::mktime(&tm);
    if (t != static_cast<std::time_t>(-1) && t > now) {
        // No year in the stamp: a date past now is last year's December.
        std::tm last = {};
        last.tm_isdst = -1;
        last.tm_year = now_tm.tm_year - 1;
        last.tm_mon = month;
        last.tm_mday = d;
        last.tm_hour = h;
        last.tm_min = mi;
        last.tm_sec = sec;
        t = std::mktime(&last);
    }
    return t == static_cast<std::time_t>(-1) ? std::nullopt
                                             : std::optional<long long>(static_cast<long long>(t));
}

std::string tail_syslog_before(const std::vector<std::string>& paths, int num_lines,
                               long long before_epoch, long long now_epoch) {
    if (num_lines <= 0)
        return {};
    for (const auto& path : paths) {
        std::deque<std::string> lines;
        for_each_line_backwards(path, kSyslogScanBudgetBytes, [&](std::string line) {
            if (is_helix_process_line(line)) {
                const auto at = syslog_line_epoch(line, now_epoch);
                if (at && *at < before_epoch) {
                    lines.push_front(std::move(line));
                }
            }
            return static_cast<int>(lines.size()) < num_lines;
        });
        if (!lines.empty()) {
            return join_lines(lines);
        }
    }
    return {};
}

std::string tail_previous_runs(int num_lines, DeadRun where, const std::string& boot_id,
                               long long boot_epoch) {
    const std::vector<std::string> syslog_paths = {"/var/log/messages", "/var/log/syslog"};
    if (where == DeadRun::PreviousBoot) {
        if (auto journal = tail_journal(num_lines, boot_id.empty() ? "-1" : boot_id);
            !journal.empty()) {
            return journal;
        }
        if (boot_epoch < 0) {
            return {};
        }
        return tail_syslog_before(syslog_paths, num_lines, boot_epoch,
                                  static_cast<long long>(std::time(nullptr)));
    }
    const std::vector<long> excluded{static_cast<long>(::getpid())};
    if (auto result = tail_syslog_from(syslog_paths, num_lines, excluded); !result.empty()) {
        return result;
    }
    // The journal's short output spells the identifier the same way. Most of its
    // newest lines are this run's, so read further back than the lines kept; a run
    // that has already logged more than that leaves this empty.
    std::istringstream journal(tail_journal(num_lines * 8));
    std::deque<std::string> lines;
    std::string line;
    while (std::getline(journal, line)) {
        if (!logged_by(line, excluded)) {
            push_bounded(lines, std::move(line), num_lines);
        }
    }
    return lines.empty() ? std::string{} : join_lines(lines);
}

std::string tail_best(int num_lines, const std::vector<std::string>& paths) {
    // The in-memory ring buffer is the authoritative source when this process
    // is alive: it is always the current run, always fresh, and (by default)
    // carries DEBUG even when the file/syslog sinks ran at WARN. On syslog-
    // target devices (AD5X/AD5M) the file cascade below otherwise falls back to
    // a stale leftover file and only WARN-filtered /var/log/messages lines —
    // the live debug context needed to diagnose an in-progress incident was
    // being lost entirely. The file/syslog/journal cascade is kept intact as a
    // fallback for the crash-reporter-next-boot case, where this process is gone
    // and only on-disk logs survive (the ring is empty in a fresh process).
    //
    // Only consulted for the default cascade; an explicit `paths` list from the
    // caller (the path-resolution test seam) is honored as-is and skips both the
    // ring buffer and the effective-file step.
    if (paths.empty()) {
        if (auto ring = helix::logging::tail_ring_buffer(num_lines); !ring.empty()) {
            spdlog::debug("[Logs] Using in-memory ring buffer ({} chars)", ring.size());
            return ring;
        }

        // The running app already resolved exactly which file its sink writes to
        // — prefer that over any heuristic so the collector never re-derives
        // (and drifts from) logging_init's path logic.
        if (auto effective = helix::logging::effective_log_file_path(); !effective.empty()) {
            if (auto result = read_tail_lines(effective, num_lines, "effective"); !result.empty())
                return result;
        }
    }

    const auto& search = paths.empty() ? default_file_paths() : paths;

    if (auto result = tail_file(search, num_lines); !result.empty()) {
        return result;
    }
    if (auto result = tail_syslog(num_lines); !result.empty()) {
        return result;
    }
    return tail_journal(num_lines);
}

} // namespace helix::logs
