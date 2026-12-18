// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Unified log-tail collection for crash reporter and debug bundle.
///
/// Three sources, tried in order:
///   1. File-based logs at /var/log, XDG, /opt/config/mod_data (AD5X mod tree),
///      /tmp (desktop + systems with file sink, plus stdout-redirected init
///      scripts)
///   2. Syslog at /var/log/messages or /var/log/syslog (embedded: AD5M, AD5X, K1)
///   3. systemd journal via `journalctl SYSLOG_IDENTIFIER=helix-screen` (pi, pi32)
///
/// HelixScreen's logging pipeline writes to exactly one of these per device, so
/// the cascade converges quickly. Callers that know which source they want can
/// invoke one of the individual tail_* functions.
namespace helix::logs {

/// Default file-log search paths in resolution order, matching
/// logging_init.cpp's `resolve_log_file_path()`. Includes env-dependent entries
/// (XDG_DATA_HOME, HOME) resolved at call time. The AD5X mod_data entries are
/// included only when helix::flashforge_mod_tree(probe_root)
/// detects a mod tree; `probe_root` (default "/") is a test seam for feeding
/// a fake layout.
std::vector<std::string> default_file_paths(const std::string& probe_root = "/");

/// Every place the launcher's stdout/stderr capture (helixscreen.init's
/// LOGFILE) can live, @p install_root's first when given. That file records
/// each helix-screen exit code and any stderr written after spdlog is gone.
/// The AD5X mod-tree spelling is included only when @p probe_root carries that
/// layout, as in default_file_paths().
std::vector<std::string> launcher_log_paths(const std::string& install_root,
                                            const std::string& probe_root = "/");

/// The file tail_file() read: its path and last-modified time.
struct TailSource {
    std::string path;
    std::time_t modified = 0;
};

/// Read the last `num_lines` lines from the most-recently-modified readable,
/// non-empty path in `paths` (NOT first-in-list). The list is priority-ordered,
/// but freshness wins so a stale leftover at a higher-priority path can't shadow
/// the log being written now (#981). Returns empty if none exist/are readable.
/// @p source, when given, receives the file that was read.
std::string tail_file(const std::vector<std::string>& paths, int num_lines,
                      TailSource* source = nullptr);

/// Read the last `num_lines` helix-screen entries from /var/log/messages or
/// /var/log/syslog. Filters for "helix-screen", "helix-watchdog", and
/// "helix-splash" identifiers. Returns empty if neither file exists.
std::string tail_syslog(int num_lines);

/// Testable overload: read the last `num_lines` helix-screen entries from the
/// supplied `paths` list instead of /var/log. Same filter as `tail_syslog`.
/// Production code should call `tail_syslog()` — this exists so tests can
/// feed fake syslog files without touching /var/log.
/// @p exclude_pids leaves out those processes' lines ("<identifier>[<pid>]:"): the
/// running app's, so what remains is the runs before it.
/// Only the last 8 MiB of each file is read.
std::string tail_syslog_from(const std::vector<std::string>& paths, int num_lines,
                             const std::vector<long>& exclude_pids = {});

/// Where the dead run's log is, relative to this process.
enum class DeadRun {
    ThisBoot,     ///< the watchdog that saw the death is this process's parent
    PreviousBoot, ///< the machine rebooted since: the run's lines are in an earlier boot
};

/// Which boot a crash record's run died in. By boot_id when the record carries one
/// (@p record_boot_id against @p current_boot_id); an older record without one is judged
/// by its timestamp against this boot's start, ThisBoot when either is unknown.
DeadRun dead_run_boot(std::string_view record_boot_id, std::string_view current_boot_id,
                      long long crash_epoch, long long now_epoch, double uptime_s);

/// Whether a crash recorded at @p crash_epoch happened before this boot, which
/// started @p uptime_s seconds before @p now_epoch. False when either is unknown (< 0).
bool crash_predates_boot(long long crash_epoch, long long now_epoch, double uptime_s);

/// The local-time stamp opening a syslog line, as seconds since the epoch: BSD syslog's
/// "Dec 12 00:01:51" (the year that puts it at or before @p now_epoch) or RFC 5424's
/// "2026-12-12T00:01:51...". nullopt when the line opens with neither.
std::optional<long long> syslog_line_epoch(std::string_view line, long long now_epoch);

/// tail_syslog_from()'s helix lines, only those stamped before @p before_epoch: a dead
/// run's lines in a file that also holds this boot's. Lines with no stamp are left out.
/// Only the last 8 MiB of each file is read: when more than that was logged after the
/// cutoff, nothing is returned.
std::string tail_syslog_before(const std::vector<std::string>& paths, int num_lines,
                               long long before_epoch, long long now_epoch);

/// The last @p num_lines syslog or journal lines of helix-screen runs before this
/// process, with the watchdog's and splash's lines. After a kill, the dead run's
/// own log lived only there; this process's ring holds none of it. "" when the
/// app logs to neither.
/// ThisBoot: syslog, else this boot's journal, without this process's lines.
/// PreviousBoot: the journal of boot @p boot_id (the record's; "" means the boot before
/// this one), else syslog lines stamped before @p boot_epoch, this boot's start. Never
/// by pid: pids repeat across boots.
std::string tail_previous_runs(int num_lines, DeadRun where = DeadRun::ThisBoot,
                               const std::string& boot_id = {}, long long boot_epoch = -1);

/// Run `journalctl SYSLOG_IDENTIFIER=helix-screen -n NUM --no-pager -b BOOT` (under
/// `timeout 5` where it exists) and return its output. Returns empty if journalctl isn't
/// installed, the journal has nothing for this identifier and boot, or the call fails.
/// @p boot is journalctl's boot: "0" this boot, "-1" the one before, or a boot ID;
/// anything else is refused.
std::string tail_journal(int num_lines, const std::string& boot = "0");

/// run_capture_tail() of @p timeout_prefix + @p cmd ("/usr/bin/timeout 5 ", or "" for
/// none). A timed run that fails with no output is run again untimed: BusyBox's timeout
/// before 1.30 refuses the `timeout SECS` form outright.
std::string run_capture_tail_timed(const std::string& timeout_prefix, const std::string& cmd,
                                   int max_lines, std::string_view source_tag);

/// Run @p cmd through popen and return its stdout, keeping the last
/// @p max_lines lines. Append "2>/dev/null" to @p cmd to silence stderr.
/// @p exit_status, when given, receives pclose()'s status (-1 if popen failed).
std::string run_capture_tail(const std::string& cmd, int max_lines, std::string_view source_tag,
                             int* exit_status = nullptr);

/// The in-memory ring buffer first, when this process holds log lines. Then a
/// cascade: the app's own resolved log file (logging::effective_log_file_path)
/// first, then the default file search (freshest wins), then syslog, then
/// journal. First source with content wins. The ring and the authoritative-file
/// step are skipped when the caller pins an explicit `paths` vector; pass an
/// empty vector to use the ring and the default cascade.
std::string tail_best(int num_lines, const std::vector<std::string>& paths = {});

} // namespace helix::logs
