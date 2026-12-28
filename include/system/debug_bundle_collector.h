// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "board_identity.h"
#include "json_fwd.h"
#include "platform_table.h"
#include "printer_event_journal.h"
#include "system/diagnostics.h"
#include "system/host_census.h"
#include "system/moonraker_local_probe.h"
#include "touch_calibration.h"

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix {

class BundleTimeline;

/**
 * @brief PrinterState/LVGL-derived inputs to the bundle's `printer` section.
 *
 * Captured on the main thread by snapshot_printer_state(), then carried into
 * the collect worker as plain data. The worker must not read the subjects
 * itself: lv_subject_get_string() / lv_subject_get_int() and a
 * reference into PrinterState's unguarded printer_type_ would run on the
 * HttpExecutor slow lane — a torn read at best, a use-after-free if
 * set_printer_type() lands mid-copy. Same shape as UpdateDiagnostics below,
 * and it makes the section assemblable in a test without a live PrinterState.
 */
struct PrinterSnapshot {
    bool captured = false;       ///< false = default-constructed, never filled
    std::string model;           ///< PrinterState::profile_state().printer_type(), copied
    std::string klipper_version; ///< klipper_version subject, "" if unset
    int connection_state = -1;   ///< printer_connection_state subject; -1 = unavailable
    int klippy_state = -1;       ///< klippy_state subject; -1 = unavailable
    /// Whether Klippy ever reported a state. Until it does, klippy_state holds
    /// the subject's SHUTDOWN placeholder, which must not read as a shutdown.
    bool klippy_state_reported = true;
    /// Firmware mains-monitor objects this printer publishes
    /// (helix::power_loss::required_status_objects), for the printer-state
    /// query. Empty on a printer without one.
    std::vector<std::string> mains_status_objects;
    /// The plugin's event_journal feature is ready, so the bundle's
    /// `event_journal` reads server.helix.journal rather than the screen's own.
    bool journal_from_plugin = false;
    /// A print job owns the machine (Preparing, Printing or Paused). Used on
    /// the worker thread to skip /proc/pagetypeinfo while printing.
    bool print_active = false;
};

/// Maps a log's name ("launcher.log", "klippy.log", "moonraker.log") to the
/// local files that may hold it, in priority order.
using LogLocator = std::function<std::vector<std::string>(const std::string& log_name)>;

struct BundleOptions {
    bool include_klipper_logs = false;
    bool include_moonraker_logs = false;
    std::string user_note;
    /// Filled by upload_async() on the main thread. collect() never reads
    /// PrinterState itself, so a caller that leaves this uncaptured gets empty
    /// printer and moonraker sections.
    PrinterSnapshot printer;
    /// The `ui_perf` section as serialized JSON, filled by upload_async() on the main
    /// thread from the registered provider. Empty leaves the section out.
    std::string ui_perf_json;
    /// Why the UI thread's share is missing ("screen frozen for 40 s"). Set, the
    /// `printer` and `ui_perf` sections say so instead of reading as empty.
    std::string ui_unavailable;
    /// Where the on-disk logs are. Set, collect() reads every log it names off
    /// disk, as this host's, and never asks Moonraker for one. Unset, the
    /// launcher log comes from the install roots and the Klipper logs from
    /// Moonraker or, for a same-host printer, the running daemons' argv.
    LogLocator log_locator;
};

struct BundleResult {
    bool success = false;
    std::string share_code;
    std::string error_message;
    /// The upload was refused because this build may not ship diagnostics
    /// (helix::diag::uploads_enabled() false). Distinct from a network
    /// failure: the caller shows the "unavailable in this build" message
    /// instead of a retryable error.
    bool uploads_disabled = false;
    /// The server's HTTP status; 0 when it never answered.
    int http_status = 0;
    /// Refused because another bundle is being sent right now.
    bool busy = false;
    /// Refused because one was sent moments ago: seconds until the next may start,
    /// and that bundle's share code when it had one.
    int retry_after_s = 0;
    std::string previous_code;
};

/// @p result as one plain English sentence, with the share code or why there is none:
/// for the printer's console, Web Setup and the command line, which are not translated.
std::string bundle_outcome_text(const BundleResult& result);

/// One config file as the include walker sees it. `status` is the HTTP status
/// (404 = a stale [include] of a deleted file, skipped silently).
struct ConfigFetchResult {
    int status = 0;
    std::string body;
};

/// Injection point for walk_include_tree(): maps a config path to its contents.
/// Production passes a Moonraker GET; tests pass a table.
using ConfigFetcher = std::function<ConfigFetchResult(const std::string& path)>;

/**
 * @brief Inputs to the bundle's `update` section.
 *
 * Plain data so the section can be assembled — and unit-tested — for both the
 * suppressed and not-suppressed cases without mutating the process-wide caches
 * behind updates_externally_managed() / self_update_supported().
 */
struct UpdateDiagnostics {
    std::string install_root;            ///< app_get_install_root() ("" if unresolvable)
    bool install_parent_writable = true; ///< dirname(install_root) writable → atomic swap
    bool install_root_writable = true;   ///< install_root itself writable → in-place update
    bool self_update_supported = true;   ///< self_update_supported(): either of those OR root
    bool externally_managed = false;     ///< updates_externally_managed()
    std::string channel;                 ///< "stable"|"beta"|"dev"; "" → "unknown"
    std::string r2_base_url;             ///< effective manifest base URL; "" → "unknown"
    std::string last_check_status;       ///< UpdateChecker::Status as a readable string
    std::string available_version;       ///< cached update version, "" if none
    std::string last_check_error;        ///< last check's error text, "" if none
    std::string platform_asset_name;     ///< exact release artifact this device requests
};

class DebugBundleCollector {
  public:
    /// Collect all debug data into JSON
    static nlohmann::json collect(const BundleOptions& options = {});

    /// Collect, compress, and upload asynchronously.
    /// Callback is invoked on the UI thread via helix::ui::queue_update().
    using ResultCallback = std::function<void(const BundleResult&)>;
    /// @p on_uploading, when set, is invoked on the UI thread once collection and
    /// compression are done and the POST starts.
    static void upload_async(const BundleOptions& options, ResultCallback callback,
                             std::function<void()> on_uploading = nullptr);

    /// How long upload_from_worker() waits for the UI thread's share.
    static constexpr std::chrono::milliseconds kUiAnswerWait{2000};

    /// Whether a bundle may be sent now: the build's upload gate, then
    /// BundleSendLimiter. nullopt claims the send, and the claim is @p ticket.
    static std::optional<BundleResult> refuse_send(uint64_t& ticket);

    /// upload_async() for a caller that must not depend on the UI thread: collects,
    /// compresses and uploads on the calling thread and returns the outcome there. The
    /// UI thread is asked for its share and given kUiAnswerWait to answer; without an
    /// answer the bundle carries BundleOptions::ui_unavailable instead. @p ticket comes
    /// from refuse_send(). Blocking and slow: an HttpExecutor worker only.
    static BundleResult upload_from_worker(const BundleOptions& options, uint64_t ticket);

    /// upload_from_worker() where there is no UI thread to ask: the sections it fills
    /// carry @p why instead. Blocking.
    static BundleResult upload_without_ui(const BundleOptions& options, uint64_t ticket,
                                          const std::string& why);

    /// The Moonraker to read from in a process that has no connection of its own. Before
    /// any bundle is made.
    static void use_moonraker_url(const std::string& url);

    /// What a bundle is built from once the main thread has read its share.
    struct PreparedBundle;

    /// @p options with what only the main thread may read filled in (the printer
    /// snapshot, the `ui_perf` section) and the collector to run. MAIN THREAD ONLY.
    /// Every bundle, uploaded or saved, starts here.
    static PreparedBundle prepare(const BundleOptions& options);

    /// The bundle as gzip-compressed JSON; empty when compression failed. Blocking
    /// and slow (it asks Moonraker and walks the host): HttpExecutor::slow() only.
    static std::vector<uint8_t> build_compressed(const PreparedBundle& prepared);

    /// build_compressed() recording its steps into @p timeline.
    static std::vector<uint8_t> build_compressed_timed(const PreparedBundle& prepared,
                                                       BundleTimeline& timeline);

    /// Replaces collect() inside upload_async's worker, so a test can exercise the
    /// gate/compress/upload path without walking the host's /proc or asking
    /// systemd. An empty function restores the real collector. Main thread only;
    /// upload_async captures the value at submit.
    using CollectFn = std::function<nlohmann::json(const BundleOptions&)>;
    static void set_collect_override_for_test(CollectFn fn);

    /// The app's UI cost counters live above this layer, so the app registers a
    /// provider that serializes them. Main thread only; upload_async calls it there.
    using UiPerfProvider = std::function<std::string()>;
    static void set_ui_perf_provider(UiPerfProvider provider);

    /// Read PrinterState and its LVGL subjects into plain data.
    ///
    /// MAIN THREAD ONLY. lv_subject_get_string() hands back the subject's live
    /// buffer, and the profile state's printer_type() returns a reference to
    /// a member with no mutex, so both must be copied where the writer cannot be
    /// running concurrently.
    static PrinterSnapshot snapshot_printer_state();

    /// Individual collectors (public for testing)
    /// A projection of the caller's Diagnostics onto the legacy `system` keys
    /// (scripts/debug-bundle.sh --summary/--pretty read them), plus the host
    /// census: distro, failed units, display-contending processes and the
    /// kernel's memory-fragmentation tables (`buddyinfo`, `pagetypeinfo`), every
    /// string through sanitize_value(). Pure, so both are testable against a
    /// synthetic snapshot.
    static nlohmann::json collect_system_info(const diagnostics::Diagnostics& diag,
                                              const helix::diag::HostCensus& census);

    /**
     * @brief The resolved paths, identity, machine and log facts.
     *
     * Every path in this app is picked by a cascade whose every rung is
     * overridable, and one release-asset key can serve several filesystem
     * layouts, so a bundle that carries only the rules cannot say where
     * anything actually landed.
     *
     * No LVGL access — safe from the HttpExecutor thread upload_async()
     * collects on. Reached through build_diagnostics_info() with the same
     * Diagnostics that feeds `system`, so the two sections cannot disagree.
     */

    /// Serialize an explicit Diagnostics. Pure and static so the redaction and
    /// the field set are testable without a live process. Host-shaped values
    /// (paths, the Moonraker URL, the kernel and CPU strings) pass through
    /// sanitize_value(); the numbers do not.
    static nlohmann::json build_diagnostics_info(const diagnostics::Diagnostics& diag);
    /// Pure assembly from a snapshot — touches no LVGL and no PrinterState, so
    /// it is safe on the collect worker and testable without either.
    static nlohmann::json collect_printer_info(const PrinterSnapshot& snap);

    /// The `event_journal` section: @p plugin_response (a server.helix.journal
    /// reply) when @p from_plugin and it carries a result, else the screen's
    /// own @p screen entries. Redacted like every other section. Pure.
    static nlohmann::json build_event_journal(bool from_plugin,
                                              const nlohmann::json& plugin_response,
                                              const std::vector<JournalEntry>& screen);

    /// The newest @p tail_bytes of klippy.log as Moonraker serves it, verbatim
    /// apart from redaction; empty when Moonraker is unreachable. Blocking.
    static std::string fetch_klipper_log_window(int tail_bytes);

    /**
     * @brief The hardware name a bundle reports for @p platform on @p board.
     *
     * The unified "mips" and "armv7" rows name a board family, so the board's own
     * display name stands in for it; every other row names its hardware itself. Empty for a
     * generic host (Pi, x86), which has no printer hardware of its own.
     */
    static std::string platform_model_for(const platform::Info* platform, board::Board board);
    /// `num_lines <= 0` (the default) ships the whole ring — see
    /// resolve_log_tail_lines().
    static std::string collect_log_tail(int num_lines = 0);

    /// How many lines collect_log_tail() actually asks for (public for testing).
    ///
    /// The ring's capacity scales with device RAM (logging_init.cpp
    /// ring_capacity_for_ram(): 16 lines/MB, clamped to [2000, 20000]), but the
    /// collector used to ask for a hardcoded 2000 — the *floor* of that range.
    /// So every device above the smallest boards paid the RAM to retain lines
    /// the bundle then discarded: on a 473 MB AD5X the ring holds 7568 and we
    /// shipped 26% of it, which on bundle LYGVE39Y meant 12 minutes of history
    /// against a 9-minute stall that started before the window opened.
    ///
    /// A positive `requested` is honoured verbatim. Otherwise ship the whole
    /// ring, falling back to the floor when no ring is installed (watchdog
    /// build, or before logging init) so the on-disk cascade stays bounded.
    static size_t resolve_log_tail_lines(int requested, size_t ring_capacity);

    /// Metadata about the log pipeline so a bundle reader knows whether debug
    /// was being captured: { target, level, ring_lines, log_tail_source }.
    static nlohmann::json collect_log_meta();

    /**
     * @brief In-app update diagnostics: why the update UI is (or is not) usable.
     *
     * The About screen gates the two rows separately: "Check for Updates" on
     * !update_checks_suppressed() (firmware opt-out only), "Install Update"
     * additionally on !update_install_suppressed() (that, or an install tree this
     * user cannot write). Without this section a "cannot update" report carries no
     * evidence of which predicate fired, or of which of the two writability terms
     * behind the second one was missing.
     *
     * No LVGL access — every value comes from a plain C++ getter, so this is
     * safe from the HttpExecutor thread that upload_async() collects on.
     */
    static nlohmann::json collect_update_info();

    /// Assemble the `update` section from explicit inputs. Pure and static so
    /// both suppression branches are unit-testable.
    static nlohmann::json build_update_info(const UpdateDiagnostics& diag);

    /**
     * @brief Touch pipeline diagnostics: what the digitizer emits vs what the
     * pipeline was told it emits.
     *
     * A panel that declares one ABS range and emits another is invisible from
     * everything else in a bundle: lv_evdev scales against the declaration and
     * then clamps to the display, so the clamped coordinate that reaches the app
     * carries no trace of the disagreement (FLSUN T1 Pro, tlsc6x_touch, declared
     * X 0..480 / Y 0..272, emitted 16..243 / 13..470 - prestonbrown/helixscreen
     * #1259, #1276). Diagnosing it used to mean asking the reporter to set
     * HELIX_DEBUG_TOUCH and send a second log.
     *
     * Reads the live calibration context, which is safe from the collect worker
     * (get_touch_range_diagnostics() takes the wrapper's own mutex).
     */
    static nlohmann::json collect_touch_info();

    /// Assemble the `touch` section from an explicit snapshot. Pure and static,
    /// so both the populated and the unavailable shapes are unit-testable on a
    /// desktop that has no evdev touch device at all.
    static nlohmann::json build_touch_info(const TouchRangeDiagnostics& diag);

    static nlohmann::json collect_sanitized_settings();
    /// Where a log tail came from, so the bundle can say how old it is.
    struct LogOrigin {
        std::string source;       ///< "moonraker" (served over HTTP) or "local" (read off disk)
        std::string path;         ///< the local file read; "" for a served log
        std::time_t modified = 0; ///< the file's last write; 0 when unknown
    };

    /// The line cap is a backstop; the byte window (kKlipperTailBytes) is what
    /// bounds history. A chatty host (a CFS logs every RS-485 poll) still
    /// condenses to thousands of distinct event lines across that window, and
    /// the bundle upload accepts at most 500 KB gzipped.
    static std::string collect_klipper_log_tail(int num_lines = 8000, LogOrigin* origin = nullptr,
                                                const LogLocator& locate = {});

    /// The `-l` / `--logfile` of the first running klippy.py in @p procs, when
    /// absolute; "" otherwise. That file is the log Klippy is writing now, which
    /// need not be the klippy.log Moonraker serves: a vendor layout can start
    /// Klippy with a logfile outside Moonraker's data directory.
    static std::string live_klippy_log_path(const std::vector<diag::ProcMatch>& procs);

    /// Whether the running Klippy's own logfile should replace Moonraker's
    /// copy: it was written more than kLogStaleSlackS after the served one, or
    /// the served one's age is unknown (@p served_modified == 0).
    static bool prefer_live_klippy_log(std::time_t live_modified, std::time_t served_modified);

    /// The newest wall-clock stamp in a klippy.log tail, "YYYY-MM-DD HH:MM:SS"
    /// in the printer's local time, or "". Klipper stamps wall time only on
    /// "Start printer at" and "Log rollover at" lines; a line that opens with an
    /// ISO date counts too.
    static std::string last_klippy_log_stamp(const std::string& log);

    /// The latest time Klippy is known to have connected, 0 when none: the last
    /// "Klippy Connection Established" in @p moonraker_log, its stamp read in
    /// the zone of the POSIX rule @p moonraker_posix_tz (nullptr: unknown, so
    /// skipped), and the last klippy_ready in @p journal. @p from names which
    /// one won.
    /// A moonraker.log time later than @p not_after (when set) cannot have
    /// happened, its zone is wrong, and it is discarded.
    static std::time_t last_klippy_connection(const std::string& moonraker_log,
                                              const std::vector<JournalEntry>& journal,
                                              const char* moonraker_posix_tz, std::string* from,
                                              std::time_t not_after = 0);

    /// last_klippy_connection() as a bundle taken at @p bundle_time reads it: a
    /// Moonraker on this host stamps in the host's zone
    /// (timezone_env::host_log_posix_tz over @p localtime_path); a remote one's
    /// zone is unknown. A connection after the bundle (beyond kLogStaleSlackS)
    /// is discarded.
    static std::time_t klippy_connected_for_bundle(const std::string& moonraker_log,
                                                   const std::vector<JournalEntry>& journal,
                                                   bool moonraker_same_host,
                                                   std::time_t bundle_time, std::string* from,
                                                   const char* localtime_path = "/etc/localtime");

    /// The `klipper_log_meta` section. `stale` is true when the log was last
    /// written more than kLogStaleSlackS before Klippy's latest connection (a
    /// connecting Klippy always writes to its log), null when either time is
    /// unknown.
    static nlohmann::json assess_klipper_log(const LogOrigin& origin, const std::string& last_stamp,
                                             std::time_t klippy_connected_at,
                                             const std::string& connected_from);

    /// The line a stale klipper_log opens with; "" when @p meta is not stale.
    static std::string stale_klipper_log_banner(const nlohmann::json& meta);

    /// Clock disagreement tolerated before a log counts as older than an event.
    static constexpr int kLogStaleSlackS = 120;
    /// 4 MiB of raw klippy.log is ~80 minutes of Klipper's one Stats line per
    /// second; condense_klipper_log() strips that padding, so the payload stays
    /// small while reaching back far enough to contain the incident.
    static constexpr int kKlipperTailBytes = 4 * 1024 * 1024;

    /// Read klippy.log / moonraker.log straight off the local disk, for when
    /// Moonraker cannot serve them. Only for a same-host printer; the paths come
    /// from the daemons' own argv (see candidate_log_paths()), so an unknown
    /// platform layout returns empty rather than a guess. A @p locate names the
    /// paths instead, and its files count as this host's.
    static std::string collect_local_log_tail(const std::string& log_name, int num_lines,
                                              int condense_max_repeats = 0,
                                              LogOrigin* origin = nullptr,
                                              const LogLocator& locate = {});
    /// The line a local log fallback opens with: which file it read and how
    /// long before @p now it was last written, so a stale copy that covers some
    /// other session cannot pass for the incident's log.
    static std::string local_log_source_line(const std::string& path, std::time_t modified,
                                             std::time_t now);
    /// Line cap for moonraker.log. Deliberately far above what the byte budget
    /// yields (a 2 MiB condensed window measured 4319 lines) so kMoonrakerTailBytes
    /// is what binds, not an arbitrary line count.
    static std::string collect_moonraker_log_tail(int num_lines = 8000,
                                                  const LogLocator& locate = {});

    /// One entry from Moonraker's `logs` file root.
    struct LogFileEntry {
        std::string path; ///< relative to the logs root, may contain '/'
        uint64_t size = 0;
        double modified = 0.0;
    };

    /// Newest rotated predecessor of `stems` in a Moonraker `logs` listing, or ""
    /// (public for testing).
    ///
    /// Why this exists: a printer that just crashed is a printer that is about to
    /// be rebooted, and the reboot starts a fresh log. On bundle LYGVE39Y the
    /// incident lived entirely in the ROTATED moonraker.log.2026-08-11 while the
    /// active moonraker.log held nothing but the restart. We only ever fetched
    /// the active file, so the evidence was one HTTP GET away and we never made
    /// it.
    ///
    /// `stems` is a list because the klippy log is not called the same thing
    /// everywhere: Raspberry Pi installs use klippy.log, while AD5M/AD5X (and
    /// Vger1700's box) use printer.log. Rotated suffixes vary too — dated
    /// (`.2026-08-11`), dated+hour (`.2026-06-13_15`), and numeric (`.1`) all
    /// occur on real devices.
    ///
    /// Selection is deliberately narrow. A logs root holds other daemons' files,
    /// and on a live Pi `crowsnest.log.2026-08-11` is 940 KB and NEWER than every
    /// klippy rotation — so "newest rotated log" would ship a webcam log instead
    /// of the crash. Only `<stem>.<suffix>` at the root matches; nested paths
    /// (`mod/init.log.1`) and the active file itself never do.
    static std::string pick_rotated_sibling(const std::vector<LogFileEntry>& listing,
                                            const std::vector<std::string>& stems);

    /// GET /server/files/list?root=logs, parsed. Empty on any failure.
    static std::vector<LogFileEntry> fetch_log_listing(const std::string& base_url);

    /// Read crash_report.txt from config_dir (persists after crash.txt consumed)
    static std::string collect_crash_report_txt(const std::string& config_dir);

    /// The newest crash record (find_crash_txt()), sanitized
    static std::string collect_crash_txt(const std::string& config_dir);

    /// collect_crash_txt()'s record before sanitizing: in the first config root holding
    /// one (@p config_dir first), the newest by rotation order: crash.txt, then
    /// crash_1.txt to crash_3.txt.
    static std::string find_crash_txt(const std::string& config_dir);

    /// Take the watchdog's copy of the kernel OOM report (its `kill_oom_report:`
    /// lines) out of @p crash_txt and return it, one kernel log line each. The
    /// bundle carries it as `kill_oom_report`, which outlives a reboot's kernel log.
    static std::vector<std::string> take_kill_oom_report(std::string& crash_txt);

    /// The `timestamp:` epoch of a raw crash record; -1 when it has none.
    static long long crash_record_epoch(const std::string& crash_txt);

    /// Get double-hashed device ID from telemetry_device.json (for R2 cross-ref)
    static std::string collect_device_id(const std::string& device_file);

    /// Read log tail from an explicit ordered list of paths (testable)
    static std::string collect_log_tail_from_paths(const std::vector<std::string>& paths,
                                                   int num_lines);

    /// Collect Moonraker state via REST (server info, printer state, config).
    /// The snapshot carries which mains-monitor objects the printer-state
    /// query should also fetch.
    static nlohmann::json collect_moonraker_info(const PrinterSnapshot& snap,
                                                 const nlohmann::json& object_list);

    /// The klipper_status section: the triage objects in `object_list`,
    /// queried and bounded. A non-array `object_list` is the error from
    /// fetch_object_list() and is returned as the section.
    static nlohmann::json collect_klipper_status(const std::string& base_url,
                                                 const nlohmann::json& object_list);

    /// printer.objects.list as an array, or an {"error"} object when Moonraker
    /// cannot answer.
    static nlohmann::json fetch_object_list(const std::string& base_url);

    /// The /printer/objects/query path for the printer-state section: the core
    /// object list plus any firmware mains monitors. Pure and static so the
    /// conditional join is testable without a live Moonraker — which matters
    /// because Moonraker answers a query naming an object the firmware does
    /// not publish with an error, not an empty result.
    static std::string printer_objects_query(const std::vector<std::string>& extra_objects);

    /// Local evidence about a same-host Moonraker, gathered from /proc rather
    /// than from Moonraker. Everything in collect_moonraker_info() goes through
    /// Moonraker's own HTTP API, so a bundle uploaded while Moonraker is down
    /// carries only "No response" and cannot distinguish "not running" from
    /// "running, bound to an address we did not dial" (AD5X bundles TAU4PW4H /
    /// 865DXBQ7). Returns `{"same_host": false}` for a remote printer, where our
    /// own /proc says nothing about it.
    static nlohmann::json collect_moonraker_local_probe();

    /// The `launcher_log` section: the tail of the freshest file in @p paths
    /// (helix::logs::launcher_log_paths()), opening with its path and age, at
    /// most @p max_lines lines and kLauncherLogMaxBytes, scrubbed. "" when none
    /// exists, as on systemd hosts where the launcher logs to the journal.
    static std::string collect_launcher_log(const std::vector<std::string>& paths,
                                            int max_lines = kLauncherLogMaxLines);
    /// A launcher start-to-exit cycle is a dozen lines, so this spans the last
    /// couple of dozen restarts and their exit codes.
    static constexpr int kLauncherLogMaxLines = 300;
    /// @p name with the MAC address cut from a systemd MAC-based interface name
    /// ("enx001122334455" -> "enx[MAC]"); any other name unchanged.
    static std::string redact_mac_interface_name(const std::string& name);
    /// Syslog or journal lines kept from the runs before this one, when a crash
    /// record says the last one died: its [PrintHealth] memory samples and what
    /// it was doing.
    static constexpr int kPreviousRunLogMaxLines = 600;
    static constexpr size_t kLauncherLogMaxBytes = 64 * 1024;

    /// The `kernel_log` section: the kernel's kill and crash records from this
    /// host, each whole OOM report around them, and nothing else. A daemon
    /// that vanished mid-print was either OOM-killed or crashed, and only the
    /// kernel says which; the report says by what allocation, and who held the
    /// memory. Reads `dmesg`, then /dev/kmsg without blocking; a host that
    /// denies both gets a note.
    static nlohmann::json collect_kernel_log();

    /// Whether a kernel log line records an OOM kill or a process crash
    /// (public for testing).
    static bool is_kernel_kill_line(const std::string& line);

    /// The `kernel_log` section built from raw kernel log text. `lines`: the
    /// kill and crash lines is_kernel_kill_line() accepts, the newest
    /// @p max_lines, each truncated and sanitized. `oom_reports`: the newest
    /// whole OOM reports, the lines from the OOM killer's "invoked oom-killer"
    /// record to its "Killed process" line (public for testing).
    static nlohmann::json filter_kernel_log(const std::string& text, const std::string& source,
                                            size_t max_lines = kKernelLogMaxLines);

    /// Newest kill/crash lines kept in `kernel_log.lines`. A single OOM kill
    /// is about four matching lines, so this holds the last several incidents.
    static constexpr size_t kKernelLogMaxLines = 40;
    /// Longer kernel lines are cut here before scrubbing.
    static constexpr size_t kKernelLogMaxLineBytes = 512;

    /// Whether a kernel log line opens the kernel's OOM report: the OOM
    /// killer's "<task> invoked oom-killer: gfp_mask=..., order=..." record.
    static bool is_kernel_oom_report_start(const std::string& line);

    /// Whether a kernel log line closes the OOM report: the OOM killer's
    /// "... Killed process <pid> (<name>) total-vm:..." line, or one of its
    /// no-kill outcomes ("Skip killing the task", "is already exiting",
    /// "no killable processes").
    static bool is_kernel_oom_report_end(const std::string& line);

    /// Whether a kernel log line is one of the OOM killer's closing records
    /// (`oom-kill:`, "Out of memory: Kill...", or an end line above) that may
    /// pass the report line cap up to kKernelOomReportTailReserve.
    static bool is_kernel_oom_report_tail(const std::string& line);

    /// Body lines kept from one OOM report. A report is about 150 lines on a
    /// printer, one per process in its task table; past this the task table's
    /// middle is left out, a note in its place says how many, and up to
    /// kKernelOomReportTailReserve closing lines still follow.
    static constexpr size_t kKernelOomReportMaxLines = 400;
    /// Closing lines (`oom-kill:`, "Out of memory: Kill...", "Killed process")
    /// allowed past kKernelOomReportMaxLines. Unrelated fault lines never use
    /// this reserve.
    static constexpr size_t kKernelOomReportTailReserve = 3;
    /// Maximum since-boot timestamp span (seconds) from a report's opening line
    /// before an unclosed report is closed ahead of the late line, so a report
    /// that never logs a closing line cannot soak unrelated kernel traffic.
    static constexpr double kKernelOomReportMaxGapS = 10.0;
    /// Whole OOM reports kept in `kernel_log.oom_reports`: the newest, except
    /// that one which killed helix-screen outlives newer reports that did not.
    /// Kills come in a burst (the first victim frees too little), so this holds
    /// one incident.
    static constexpr size_t kKernelOomReportMaxReports = 3;

    /// Collect filament system data (AFC, Happy Hare, ACE, Spoolman, tool changers)
    static nlohmann::json collect_filament_system_info(const nlohmann::json& object_list);

    /// The Moonraker DB namespaces holding per-lane filament overrides, which
    /// are what decide the colour, material and Spoolman link the user actually
    /// sees. Pure and static so the allowlist is testable without a Moonraker
    /// round trip.
    ///
    /// Deliberately an allowlist, never a whole-database dump. Moonraker keeps
    /// user accounts and its API key in the same database, `gcode_metadata`
    /// holds base64 thumbnails that would blow past the text-section cap, and
    /// sanitize_value() is field-aware so it cannot know what is sensitive
    /// inside a namespace it has never seen. A namespace earns its place here
    /// one at a time, after someone has looked at what it carries.
    static std::vector<std::string> filament_override_namespaces();

    /// Filter a Klipper object list to filament-related objects (public for testing)
    static nlohmann::json filter_filament_objects(const nlohmann::json& object_list);

    /// Filter a Klipper object list to the cheap, triage-worthy objects that
    /// printer_state does not already carry: klippy state, config warnings,
    /// probes, leveling, bed mesh, MCUs, host load (public for testing). A base
    /// name matches itself and its named instances: "mcu" takes "mcu nhk".
    static nlohmann::json filter_triage_objects(const nlohmann::json& object_list);

    /// The /printer/objects/query path for a list of object names, spaces
    /// percent-encoded. `configfile` is narrowed to its warnings: the bundle
    /// already ships the config files, and the parsed config is the largest
    /// object Klipper publishes.
    static std::string objects_query_path(const nlohmann::json& names);

    /// Bound an objects/query `status` map (object -> field -> value) for the
    /// bundle. A field whose JSON exceeds `max_field_bytes` becomes
    /// {"omitted_bytes", "length", "shape"} (a full-resolution mesh matrix, a
    /// long exclude_object polygon list); then whole objects are dropped
    /// largest-first until the map fits `max_total_bytes`.
    static nlohmann::json bound_status(nlohmann::json status, size_t max_field_bytes = 4096,
                                       size_t max_total_bytes = 40960);

    /// A Moonraker response with `result.<map_key>` run through bound_status()
    /// and the whole thing sanitized: the path every Klipper status section and
    /// the update-manager status take into the bundle.
    static nlohmann::json bound_response(nlohmann::json resp, const char* map_key);

    /// Extract bare `gcode_macro` NAMES from a Klipper object list (public for testing).
    ///
    /// Names only, and deliberately not merged into filter_filament_objects():
    /// that list feeds the objects/query batch in phase 2, and querying a few
    /// hundred macros would pull every macro's variables into the bundle. This
    /// answers "does macro X exist on this printer", which is the question the
    /// stripped config dump used to answer and no longer can -
    /// strip_klipper_config_dumps() drops printer.cfg before shape-collapse, so
    /// on an AD5X the 6668-line ZMOD config is simply gone. Concretely: whether
    /// `A_CHANGE_FILAMENT` (what AmsBackendAd5xIfs::do_change_tool dispatches)
    /// exists is answerable from neither ZMOD's source nor the stock AD5X
    /// printer.cfg, and none of the seven AD5X bundles on hand could settle it.
    ///
    /// Truncates at kMaxGcodeMacroNames, reporting the drop rather than
    /// silently shortening the list.
    static nlohmann::json extract_gcode_macro_names(const nlohmann::json& object_list);

    /// Cap on captured macro names. A stock AD5X config defines 5 macros and a
    /// ZMOD one a few hundred; this only bounds a pathological config, and the
    /// bundle records `gcode_macros_truncated` when it bites.
    static constexpr size_t kMaxGcodeMacroNames = 600;

    /// Collect printer.cfg and every config it `[include]`s, sanitized.
    ///
    /// Distinct from the config dump Klipper writes into klippy.log, which
    /// strip_klipper_config_dumps() deliberately removes: that dump is pure
    /// unique shapes, so it survived shape-collapse and spent the whole log
    /// line budget on config (over half of klipper_log on AD5X bundles).
    /// Fetching the files
    /// into their own field gives back the content without putting it back in
    /// competition with the incident window, and beats the log dump anyway -
    /// the log copy arrives head-truncated when the fetch slices through it.
    ///
    /// Every file body goes through sanitize_text_block() (per-LINE
    /// sanitize_value; see kMaxConfigBytes for why not whole-file).
    static nlohmann::json collect_printer_config();

    /// Breadth-first walk of `root`'s `[include]` tree (public for testing).
    ///
    /// Split out from collect_printer_config() so the traversal is reachable
    /// without Moonraker: the loop grows its own work queue while iterating it,
    /// which is exactly the shape that shipped a use-after-free in v0.99.112,
    /// and it had no coverage because the only caller needed a live printer.
    ///
    /// Returns a JSON object of path -> sanitized body (or `{"error": ...}` for
    /// a non-2xx that is not 404). `truncated_out` receives "" or the reason the
    /// walk stopped early; `bytes_out` receives the raw byte total. Both
    /// optional.
    static nlohmann::json walk_include_tree(const std::string& root,
                                            const std::vector<std::string>& available,
                                            const ConfigFetcher& fetch,
                                            std::string* truncated_out = nullptr,
                                            size_t* bytes_out = nullptr);

    /// Klipper `[include <pattern>]` targets, in file order (public for testing).
    /// Returns the raw patterns; resolution against the config root is
    /// resolve_include_pattern()'s job.
    static std::vector<std::string> parse_include_patterns(const std::string& body);

    /// Resolve one `[include]` pattern, relative to the including file's
    /// directory, against a config-root-relative file listing (public for
    /// testing). Returns matches in listing order.
    static std::vector<std::string>
    resolve_include_pattern(const std::string& pattern, const std::string& including_file,
                            const std::vector<std::string>& available);

    /// Total byte budget for captured config files. sanitize_value() replaces
    /// any single string over 4 KB with [REDACTED_LONG_VALUE], which is why the
    /// bodies are sanitized per line rather than whole - the cap here is about
    /// bundle size, not that guard. A ZMOD AD5X config is ~6668 lines / ~250 KB
    /// across its includes, so this holds a full one.
    static constexpr size_t kMaxConfigBytes = 512 * 1024;

    /// Cap on how many config files are fetched, including printer.cfg itself.
    /// Guards a pathological include tree; the bundle records
    /// `truncated` when either cap bites.
    static constexpr size_t kMaxConfigFiles = 40;

    /// Shape-collapse threshold for klippy.log. Tuned against Klipper's
    /// per-second Stats line and ZMOD's 4-line toolhead dump.
    static constexpr int kKlipperCondenseMaxRepeats = 40;

    /// Shape-collapse threshold for moonraker.log. Higher than Klipper's because
    /// moonraker's most valuable repeated block is proc_stats._handle_shutdown()'s
    /// ~30 host-CPU samples, and shutdowns cluster: with 40, a second shutdown in
    /// the window starves the first one's block down to 10 samples (measured on
    /// Vger1700's moonraker.log.2026-08-11, which had two 102 lines apart). 100
    /// keeps every block whole while still collapsing the log_request() padding
    /// that dominates a busy file.
    static constexpr int kMoonrakerCondenseMaxRepeats = 100;

    /// Byte window fetched for moonraker.log. Raised from the 512 KiB default
    /// because condensing shrinks the payload afterwards, so a bigger fetch buys
    /// history rather than bundle size: on a real 1524 KiB moonraker.log, 512 KiB
    /// reached 7656 lines and shipped 167 KB, while 2 MiB reached all 23862 and
    /// shipped 240 KB. moonraker.log is also the log that SURVIVES the events
    /// klippy.log does not — it lives outside the Klipper tree, so a rollback or
    /// reinstall leaves it intact (bundle LYGVE39Y).
    static constexpr int kMoonrakerTailBytes = 2 * 1024 * 1024;

    /// Collapse repeating noise in a raw klippy.log tail (public for testing).
    ///
    /// Lines are grouped by "shape" (digit runs folded to N), and any shape
    /// occurring more than `max_repeats` times keeps only its most recent
    /// `max_repeats` occurrences, in place. The final `tail_lines` ship verbatim
    /// so the shutdown dump is never thinned.
    ///
    /// Deliberately shape-based rather than a list of known-noisy prefixes. A
    /// list of Klipper's per-second "Stats " line alone would miss what
    /// dominates a real ZMOD AD5X log: a 4-line
    /// `toolhead: max_velocity/max_accel/...` dump repeated 7916 times.
    /// Shape-collapse catches both, and whatever the next firmware invents.
    ///
    /// Measured on two real AD5X logs: a 4 MiB (~85 min) window of the 11.7 MB
    /// crash log condenses 36142 lines to ~1300 (~340 KiB) while keeping the MCU
    /// shutdown and all 22 tool changes; a quiet 512 KiB sample keeps all 21 of
    /// its event lines.
    static std::string condense_klipper_log(const std::string& raw, int max_repeats = 40,
                                            int tail_lines = 200);

    /// Collect platform-specific diagnostic files (e.g., AD5X Adventurer5M.json)
    /// served via Moonraker's /server/files/<root>/<path> endpoint. Files that
    /// don't exist (404) are skipped silently; other errors are recorded in-line.
    static nlohmann::json collect_platform_files();

    /// Recursively strip sensitive keys from JSON (public for integration testing)
    static nlohmann::json sanitize_json(const nlohmann::json& input, int depth = 0);

    /// Gzip compression using zlib
    static std::vector<uint8_t> gzip_compress(const std::string& data);

  private:
    /// @p options with why the UI thread's share is missing. A print is assumed to run:
    /// the steps that are held back during one are held back.
    static PreparedBundle prepare_without_ui(const BundleOptions& options, const std::string& why);

    /// Build and POST @p prepared, and give @p ticket back. Worker thread.
    static BundleResult build_and_upload(const PreparedBundle& prepared, const std::string& url,
                                         uint64_t ticket,
                                         const std::function<void()>& on_uploading);

    static constexpr const char* kWorkerUrl = "https://crash.helixscreen.org/v1/debug-bundle";

    /// kWorkerUrl with the HELIX_BUNDLE_WORKER_URL test override applied. The
    /// override exists so a test that reaches the real upload path posts to a
    /// loopback listener instead of the CDN — libhv honours no proxy
    /// environment, so this is the only thing keeping an ungated test run
    /// from shipping bytes off-box.
    static const char* worker_url();

    /// Blocking HTTP GET to a Moonraker endpoint, returns parsed JSON or error object
    static nlohmann::json moonraker_get(const std::string& base_url, const std::string& endpoint,
                                        int timeout_sec = 10);

    /// Query `names` and return the response with its status bounded and sanitized.
    static nlohmann::json query_objects_bounded(const std::string& base_url,
                                                const nlohmann::json& names);

    /// Get the Moonraker HTTP base URL (from IMoonrakerAPI if connected, else what
    /// use_moonraker_url() was given)
    static std::string get_moonraker_url();
    /// Whether the configured Moonraker runs on this machine, so that our own
    /// /proc, disk and clock describe the printer's host too.
    static bool moonraker_on_this_host();

    /// Fetch the tail of a log file from Moonraker using HTTP Range requests.
    ///
    /// `condense_max_repeats` of 0 ships the window verbatim; anything positive
    /// runs it through condense_klipper_log() at that threshold. The condenser is
    /// shape-based, not Klipper-specific, so moonraker.log uses it too — with its
    /// own threshold, see kMoonrakerCondenseMaxRepeats.
    ///
    /// `raw_bytes_out`, when non-null, receives how many bytes the fetch actually
    /// pulled off the wire, before condensing and the line cap. That is the only
    /// honest measure of how much of `tail_bytes` the file was able to fill —
    /// the returned string is post-condense and is smaller by an order of
    /// magnitude. prepend_rotated_predecessor() needs the raw figure.
    static std::string fetch_log_tail(const std::string& base_url, const std::string& endpoint,
                                      int num_lines, int tail_bytes = 524288,
                                      int condense_max_repeats = 0, int* raw_bytes_out = nullptr);

    /// Prepend the newest rotated predecessor when the active log is too short to
    /// have used its byte budget. See the definition for why that predicate is
    /// the right trigger. `active_raw_bytes` is the pre-condense fetch size from
    /// fetch_log_tail()'s `raw_bytes_out`, NOT active_body.size().
    static std::string prepend_rotated_predecessor(const std::string& base_url,
                                                   const std::vector<std::string>& stems,
                                                   const std::string& active_body,
                                                   int active_raw_bytes, int tail_bytes,
                                                   int num_lines, int condense_max_repeats);

    /// Check if a key name matches a sensitive pattern
    static bool is_sensitive_key(const std::string& key);
};

struct DebugBundleCollector::PreparedBundle {
    BundleOptions options;
    /// The collect override when a test set one, else empty (the real collect()).
    CollectFn collect;
};

} // namespace helix
