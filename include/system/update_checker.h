// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file update_checker.h
 * @brief Async update checker for HelixScreen
 *
 * Checks the R2 CDN manifest for newer versions of HelixScreen, falling back
 * to the GitHub releases API when the manifest is unreachable.
 * Uses background thread to avoid blocking the UI during network operations.
 *
 * SAFETY: A user-started download or install needs explicit confirmation; the
 * Automatic Updates setting can also install one overnight without asking. Both
 * are blocked while a print is in progress. All errors are handled gracefully
 * to ensure the printer is never affected.
 */

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "helix_version.h"
#include "json_fwd.h"
#include "lvgl.h"
#include "subject_managed_panel.h"
#include "system/auto_update_schedule.h"
#include "system/child_process.h"
#include "system/release_signature.h"
#include "system/update_rollback.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

/**
 * @brief How the selected channel's served version relates to what is installed
 */
enum class ChannelVersionRelation {
    Unknown = 0, ///< Either version failed to parse — treat as "do nothing"
    Same,        ///< Channel serves exactly the installed version
    Newer,       ///< Channel is ahead: an ordinary update
    Older        ///< Channel is behind: taking it moves this install backward
};

/**
 * @brief Compare the installed version against what a channel serves
 *
 * Split out of the check worker so the three-way outcome is unit-testable. The
 * Older case exists because channels are user-selectable: someone who ran the
 * devel track and switched back to stable is AHEAD of the channel they now
 * want, and a strict "offer only if newer" rule strands them there forever —
 * the check reports "Already up to date" and there is no way back short of a
 * manual reinstall.
 *
 * @param installed Currently running version (HELIX_VERSION)
 * @param channel_version Version the selected channel's manifest serves
 * @return Relation, or Unknown if either string fails to parse
 */
ChannelVersionRelation compare_channel_version(const std::string& installed,
                                               const std::string& channel_version);

namespace helix {
class IMoonrakerClient;
class IMoonrakerAPI;
namespace tls {
class TransferCancel;
}

/// Why a check refuses a release it found, so the row can say so.
enum class CheckRefusal {
    None,
    NoBuild,    ///< the release has no download for this board
    Unverified, ///< no signed manifest vouches for it (only GitHub announced it)
};

namespace update::detail {
/// Install root the self-restart sentinel is placed beside. Empty means
/// app_get_install_root(); tests set it, because the test binary resolves none.
inline std::string& sentinel_install_root_ref() {
    static std::string root;
    return root;
}
} // namespace update::detail

/// Ask Moonraker's update manager to re-read one of its entries
/// (machine.update.refresh), so a client like Mainsail sees the repository as
/// it is now rather than as of Moonraker's last scheduled refresh. @p name is the
/// update_manager section's name. Best effort: a missing section, or a print in
/// progress, is only logged.
void request_update_manager_refresh(IMoonrakerClient& client, const std::string& name);
} // namespace helix

/**
 * @brief Async update checker for HelixScreen
 *
 * Checks the R2 CDN manifest (GitHub releases API as fallback) to determine if
 * a newer version is available. Rate-limited to one check per kMinCheckInterval,
 * except on the Dev channel.
 *
 * Usage:
 * @code
 * auto& checker = UpdateChecker::instance();
 * checker.init();
 * checker.check_for_updates([](UpdateChecker::Status status,
 *                              std::optional<UpdateChecker::ReleaseInfo> info) {
 *     if (status == UpdateChecker::Status::UpdateAvailable && info) {
 *         spdlog::info("Update available: {}", info->version);
 *     }
 * });
 * // ... on shutdown:
 * checker.shutdown();
 * @endcode
 */
class UpdateChecker {
  public:
    static constexpr const char* kDefaultR2BaseUrl = "https://releases.helixscreen.org";

    struct ReleaseInfo {
        std::string version;       ///< Stripped version (e.g., "1.2.3")
        std::string tag_name;      ///< Original tag (e.g., "v1.2.3")
        std::string download_url;  ///< Asset download URL for binary
        std::string release_notes; ///< Body markdown
        std::string published_at;  ///< ISO 8601 timestamp
        std::string sha256; ///< SHA-256 from a signed manifest; empty for a bare GitHub release
        size_t download_bytes = 0; ///< Asset size in bytes (0 if unknown)
        /// True when this release is OLDER than what is installed — the selected
        /// channel is behind, typically right after switching from a faster
        /// channel back to a slower one. Offered explicitly and confirmed, never
        /// auto-notified.
        bool is_downgrade = false;
        /// True only when the manifest this came from carried a minisign signature that
        /// verified against a key the channel trusts (the release key, or the dev key on
        /// the dev channel). Nothing unverified is ever downloaded.
        bool signature_verified = false;
    };

    enum class Status {
        Idle = 0,            ///< No check in progress
        Checking = 1,        ///< HTTP request pending
        UpdateAvailable = 2, ///< A release is offered (see ReleaseInfo::is_downgrade)
        UpToDate = 3,        ///< Already on latest
        Error = 4            ///< Check failed
    };

    enum class UpdateChannel { Stable = 0, Beta = 1, Dev = 2 };

    enum class DownloadStatus {
        Idle = 0,        ///< No download in progress
        Confirming = 1,  ///< User confirming download
        Downloading = 2, ///< Download in progress
        Verifying = 3,   ///< Verifying tarball integrity
        Installing = 4,  ///< Running install.sh
        Complete = 5,    ///< Install succeeded
        Error = 6,       ///< Download/install failed
        Restarting = 7   ///< Static "restarting" screen before _exit(0)
    };

    static UpdateChecker& instance();

    /**
     * @brief Callback invoked when check completes
     * @param status Final status of the check
     * @param info The release the check found, when it found one: with
     *             UpdateAvailable, with UpToDate, and with an Error for a release
     *             that has no build for this board; nullopt when none was found
     *
     * Callback is invoked on the LVGL thread (via queue_update).
     */
    using Callback = std::function<void(Status, std::optional<ReleaseInfo>)>;

    /**
     * @brief Check for updates asynchronously
     *
     * Spawns background thread to fetch the channel manifest.
     * Callback is invoked on LVGL thread when check completes.
     *
     * Rate limited: If called within kMinCheckInterval of last check (not on
     * the Dev channel), returns cached result immediately instead of making a
     * new request.
     *
     * @param callback Optional callback for result notification
     */
    void check_for_updates(Callback callback = nullptr);

    /**
     * @brief Get current status (thread-safe)
     * @return Current status enum value
     */
    Status get_status() const;

    /**
     * @brief Get cached update info if available (thread-safe)
     * @return ReleaseInfo if update is cached, nullopt otherwise
     */
    std::optional<ReleaseInfo> get_cached_update() const;

    /**
     * @brief Check if an update is available (thread-safe)
     * @return true if update is available and cached
     */
    bool has_update_available() const;

    /**
     * @brief Get error message from last failed check (thread-safe)
     * @return Error message, or empty string if no error
     */
    std::string get_error_message() const;

    /**
     * @brief Clear cached update information
     *
     * Resets status to Idle and clears cached release info.
     */
    void clear_cache();

    /**
     * @brief Re-evaluate after the user selects a different update channel
     *
     * Drops the cached result (it describes the channel they just left),
     * re-reads the channel config for off-thread readers, clears the rate-limit
     * clock, and starts a fresh check. Main thread only.
     *
     * The rate-limit reset is the load-bearing part: without it a check asked
     * within kMinCheckInterval returns the PREVIOUS channel's verdict, and the
     * Updates row keeps advertising a version the newly selected channel does
     * not serve.
     */
    void on_channel_changed();

    /**
     * @brief List or unlist HelixScreen in Mainsail and Fluidd to match the app's channel
     *
     * Moonraker's beta lane reads the newest release of every line and offers whatever
     * differs from the installed version, downgrades included, and its stable lane reads
     * GitHub's "latest", so [update_manager helixscreen] is listed only while the app
     * follows Stable (#2147). On Stable a stanza the installer switched off
     * (MoonrakerConfigManager::switch_section_off) is switched back on, and a listed one
     * is held to `channel: stable`; on Beta or Dev a listed one is switched off. Nothing
     * is ever created: where the installer wrote no stanza, it judged the update unsafe.
     * Only a stanza whose `path:` is this install (a leading `~` read as Moonraker
     * reads it), in a file stanza_file_editable() allows, is touched, and
     * none while updates are managed outside the app (updates_externally_managed()):
     * whatever manages them owns the entry. Moonraker reads its config only at startup, so it is
     * restarted whenever the entry it has loaded disagrees (moonraker_entry_matches()), even when
     * the file already matches. While a job holds the machine nothing is written or
     * restarted, and the sync runs again when the job ends. Called on every Moonraker
     * discovery and whenever the effective channel changes. Main thread only.
     */
    void sync_moonraker_channel();

    /**
     * @brief Initialize the update checker
     *
     * Call once at startup. Idempotent - safe to call multiple times.
     */
    void init();

    /**
     * @brief Shutdown and cleanup
     *
     * Cancels any pending check and joins worker thread.
     * Idempotent - safe to call multiple times.
     */
    void shutdown();

    // LVGL subjects for UI binding (update check)
    lv_subject_t* status_subject();
    lv_subject_t* version_text_subject();
    lv_subject_t* new_version_subject();

    /// Re-render update_version_text in the active language. A subject string
    /// is not re-translated by LVGL, so the language switch calls this after
    /// lv_translation_set_language(). Main thread only.
    void on_language_changed();

    /// Death signal for the subjects this singleton owns.
    ///
    /// shutdown() frees every observer node on them without bumping the
    /// ObserverGuard invalidation epoch, so outside observers must pass this to
    /// observe_*(), or their guards call lv_observer_delete() on a freed node.
    [[nodiscard]] SubjectLifetime get_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

    // Download and install
    /// Who asked for this install. An automatic one keeps the previous version
    /// for the launcher's rollback guard; the origin travels with the download,
    /// so a failed automatic attempt never colours a later manual install.
    enum class InstallOrigin { User, Automatic };
    void start_download(InstallOrigin origin = InstallOrigin::User);
    void cancel_download();

    /**
     * @brief True while a download worker thread is still running.
     *
     * NOT the same question as get_download_status(). Cancelling a download
     * only sets a flag that the worker reads AFTER the synchronous
     * helix::tls::trusted_download() returns, and the modal resets the status
     * to Idle the moment the user taps Cancel, so the status enum can say
     * "idle" for up to an hour while the worker is still inside the blocking
     * call. Re-entry into start_download() is refused on THIS, not on the enum
     * alone.
     */
    bool download_in_flight() const;

    /**
     * @brief Why installing is suppressed, for the log and the error detail.
     *
     * The two causes need different follow-up: one is a deliberate firmware
     * opt-out, the other is a machine that cannot apply the swap. A support
     * report often has nothing but this text. @p disable_flag_truthy is a
     * truthy HELIX_DISABLE_AUTO_UPDATES; @p externally_managed is
     * updates_externally_managed(). Only asked when update_install_suppressed()
     * is true; the check gate has one cause and names it inline.
     */
    static const char* suppression_reason(bool disable_flag_truthy, bool externally_managed);
    /// The checker's answer for this process: the flag from the environment
    /// (HELIX_DISABLE_AUTO_UPDATES), then the platform default through the
    /// cached predicate. Asked only when installing is suppressed.
    static const char* install_suppression_reason();

    DownloadStatus get_download_status() const;
    int get_download_progress() const;
    std::string get_download_error() const;

    // LVGL subjects for download UI
    lv_subject_t* download_status_subject();
    lv_subject_t* download_progress_subject();
    lv_subject_t* download_text_subject();

    // Download state reporting (public for tests and UpdatesSettingsOverlay).
    // Main thread only: a download worker reports through its token instead.
    void report_download_status(DownloadStatus status, int progress, const std::string& text,
                                const std::string& error = "");
    /// Diagnostic info about candidate selection — populated even when no
    /// candidate met the free-space threshold, so callers can build a
    /// useful error message.
    struct DownloadPathDiag {
        std::string best_dir;         // best candidate found (regardless of threshold)
        uint64_t best_free_bytes = 0; // its free space (uint64_t — on 32-bit
                                      // platforms a 46 GiB rootfs wraps size_t)
        uint64_t threshold_bytes = 0; // threshold required
    };
    /// @param diag Optional diagnostic out-param (for error reporting)
    /// @param threshold_bytes Required free bytes; 0 → the threshold for an
    ///        unknown download size (required_download_space_bytes(0)).
    /// @param env The environment the download was planned with (TMPDIR, TMP,
    ///        TEMP and HOME name candidates): never read from the live process.
    static std::string get_download_path(const helix::ChildEnvironment& env,
                                         DownloadPathDiag* diag = nullptr,
                                         uint64_t threshold_bytes = 0);
    /// Every directory get_download_path() weighs, in order. Public and static
    /// so it can be unit-tested directly.
    static std::vector<std::string> download_dir_candidates(const helix::ChildEnvironment& env);

    /// Free space an in-app download needs before it starts: the archive, plus
    /// what install.sh then needs beside it to extract (twice the archive
    /// plus 20 MB, in scripts/lib/installer/release.sh) and 8 MB more for the
    /// installer's rounding and the script it extracts first. An unknown size
    /// takes the largest archive a release ships. Never under 50 MB.
    static uint64_t required_download_space_bytes(uint64_t download_bytes);

    /**
     * @brief Derive the installer staging dir handed to install.sh via TMP_DIR.
     * @param tarball_path Path to the downloaded update tarball.
     * @param install_root Resolved install root (app_get_install_root()), or ""
     *        if unknown.
     * @return A dot-prefixed staging dir guaranteed OUTSIDE install_root.
     *
     * Base is dirname(tarball_path). If that base is within-or-equal-to
     * install_root, the base is relocated to install_root's PARENT (a sibling
     * of the install dir). This is load-bearing: TMP_DIR is `rm -rf`'d on
     * cleanup AND the installer's --update flow (release.sh) does dotfile
     * `rm -rf` inside INSTALL_DIR and `mv INSTALL_DIR ...` during the atomic
     * swap — a staging dir under INSTALL_DIR would be deleted/relocated out
     * from under the extracted tree. Pure + static so the safety invariant is
     * unit-testable without running the installer.
     */
    static std::string compute_update_staging_dir(const std::string& tarball_path,
                                                  const std::string& install_root);

    /**
     * @brief The filename an update download stages under for a release URL.
     * @param url The release asset URL; a .zip URL stages under its .zip name.
     * @return The basename (no directory) of the staged file.
     *
     * Dot-prefixed so the staged archive and the scratch files derived from it
     * stay hidden wherever the free-space search puts them: on boards whose
     * gcodes root is the whole data partition rather than a directory inside
     * it, a plainly named archive is a file in the print picker for the whole
     * update. Pure + static so the hiding invariant is unit-testable without
     * a network fetch.
     */
    static std::string download_filename_for_url(const std::string& url);

    /**
     * @brief The line of install.sh output the UI shows when an install fails.
     * @param lines The install log, one entry per line.
     * @return The first substantive "[ERROR]" or "<command> failed (exit N):"
     *         line of the final failing block; else the last line with ERROR or
     *         FAILED; else the last WARNING line; ANSI color stripped. Empty if
     *         none. Only lines after the last completed step ("... ok") count.
     *
     * The installer's step line ("[n/N] <title> ... FAILED") comes after the
     * lines that explain it, so a plain last-match would show the step's name
     * instead of its cause. Its refusal blocks are cause-first, advice-after,
     * so within a block the FIRST substantive [ERROR] line is the cause; the
     * closing advice line points at log context the touchscreen never shows.
     * Best-effort steps log errors and carry on, so an error before a
     * completed step is not the cause.
     */
    static std::string install_failure_detail(const std::vector<std::string>& lines);

    /**
     * @brief install_failure_detail() made safe for telemetry: paths, hosts, IPs
     *        and the device's own names removed, at most 120 bytes.
     *
     * @param identifiers The device's host name and login, removed wherever they
     *                    appear as a word.
     */
    static std::string
    install_failure_telemetry_detail(const std::vector<std::string>& lines,
                                     const std::vector<std::string>& identifiers);

    /**
     * @brief `host` when the update path downloads from it (our release hosts and
     *        GitHub's), "other" for any other host, empty for empty.
     */
    static std::string telemetry_release_host(const std::string& host);

    /**
     * @brief Probe the init destination with a real new-file write, before the
     *        archive download.
     * @param init_dir The directory the service definition installs into
     *                 (/etc/init.d or /etc/systemd/system).
     * @return "" when a new file can be created there, else a user-facing
     *         failure line naming the directory.
     *
     * Mirrors the installer's check_service_dest_space: the service definition
     * is the one update payload that lands on the root filesystem (a ~97MB
     * overlay on K1-class boards, a different partition from the install dir),
     * so a free-space check on the install dir says nothing about it. The probe
     * must create a NEW file: overwriting an existing one needs no fresh blocks
     * and succeeds on a full filesystem.
     */
    static std::string service_dest_probe_error(const std::string& init_dir);

    /**
     * @brief Whether @p init_dir already holds a HelixScreen service definition
     *        (an entry helix::install_provenance::is_service_definition_name accepts).
     *
     * A SysV self-update keeps the installed init script as it is, so a failed
     * service_dest_probe_error() only blocks the update when there is no script
     * to keep. install.sh's check_service_dest_space makes the exact call
     * (it also knows about a root migration or a stale hooks path to rewrite).
     */
    static bool service_definition_installed(const std::string& init_dir);

    /**
     * @brief The directory the service definition installs into on this host.
     * @return "/etc/systemd/system" when systemd runs, "/etc/init.d" for SysV,
     *         "" when neither shape is present (a dev machine; the installer's
     *         own pre-flight then decides).
     *
     * Same resolution order as install.sh's detect_init_system, so the probe
     * aims at the filesystem the installer will actually write.
     */
    static std::string init_service_dest_dir();

    /**
     * @brief Whether an in-app update writes the service destination, so the
     *        pre-download probe applies.
     *
     * Only a root app installs directly, and under systemd it runs inside the
     * unit's ProtectSystem=strict sandbox: /etc is read-only even for root, and
     * a self-update writes no unit (the unit's root ExecStartPre refreshes it
     * on restart). SysV root installs may rewrite their init script.
     */
    static bool update_writes_service_dest(bool is_root, bool systemd_init);

    std::string get_platform_asset_name() const;

    /// Single source of truth for the release asset name Moonraker's update
    /// manager resolves via release_info.json's asset_name. Static so
    /// repair_release_info() compares against the same expression rather than a
    /// copy of it: a second copy of the name can drift from this one (#993).
    /// A build packaged per board answers its board's package
    /// (helix::platform::package_asset_key), and empty on a board with none.
    static std::string platform_asset_name();

    /**
     * @brief Outcome of a release_info.json validate-and-repair pass.
     */
    enum class ReleaseInfoRepair {
        NotNeeded, ///< asset_name already matches the platform asset — nothing written
        Repaired,  ///< file rewritten with the correct asset_name
        Absent,    ///< no release_info.json to repair (and no deployed layout to create one in)
        Failed     ///< a repair was needed but could not be written (read-only / permissions)
    };

    /**
     * @brief Validate and, if needed, repair the installed release_info.json.
     *
     * Moonraker's `type: web` updater downloads the release asset named by this
     * file's `asset_name`. When that name is missing or matches no asset on the
     * release, Moonraker silently falls back to the alphabetically-FIRST asset —
     * never a zip — and extraction dies with "File is not a zip file"
     * (prestonbrown/helixscreen#993). The file is written at install time and
     * nothing else corrects it, so a stale or wrong value blocks the very
     * update that would fix it.
     *
     * This runs at startup and rewrites the file when `asset_name` is absent,
     * empty, non-string, or != get_platform_asset_name(), preserving the other
     * fields. It never writes when the value is already correct, and a failure
     * is never fatal — a bad release_info.json must not stop the app booting.
     *
     * A MISSING file is only created when @p install_root looks like a deployed
     * install (`bin/helix-screen` present). A dev tree resolves its install root
     * to the source checkout, and creating the file there would litter the repo.
     *
     * Static and install-root-parameterised so it is unit-testable against a
     * temp directory.
     *
     * @param install_root Resolved install root; init() passes
     *        app_get_writable_install_root(). Empty when the root is unknown
     *        (a bind-mounted layout) or the firmware owns the install, and
     *        then nothing is done.
     */
    static ReleaseInfoRepair repair_release_info(const std::string& install_root);

    /**
     * @brief Get the configured update channel.
     * @warning MAIN THREAD ONLY — reads Config, which is not thread-safe
     *          (include/config.h). Off-thread callers want config_snapshot().
     */
    UpdateChannel get_channel() const;

    /**
     * @brief The channel followed for stored /update/channel @p stored
     *
     * 0 Stable, 1 Beta, 2 Dev; an unknown value is Stable. The installer's
     * helix_effective_channel applies the same rule, and
     * tests/fixtures/update_channel_mapping.tsv pins both.
     */
    static UpdateChannel effective_channel(int stored);

    /**
     * @brief Human-readable name for a channel ("stable", "beta", "dev").
     *
     * Single source of truth for the enum→string map so log lines and the debug
     * bundle's update section cannot drift from each other.
     */
    static const char* channel_name(UpdateChannel channel);

    /**
     * @brief Whether the channel sync may edit config file @p file
     *
     * Where a firmware mod owns moonraker.conf (@p mod_host,
     * firmware_mod_owns_moonraker_conf()), only the mod's user include,
     * user.moonraker.conf, is ours. Elsewhere any file of the include graph holding the
     * stanza is editable.
     */
    static bool stanza_file_editable(const std::string& file, bool mod_host);

    /**
     * @brief Whether Moonraker's loaded update entry already matches the app's channel
     *
     * @p status_result is machine.update.status's `result`. Matching means a
     * "helixscreen" entry in its `version_info` exactly when @p want_listed, and that
     * entry, when listed, following the stable channel (or reporting none).
     */
    static bool moonraker_entry_matches(const nlohmann::json& status_result, bool want_listed);

    /**
     * @brief Resolve the R2 base URL the next check will actually use.
     *
     * Reads r2_url from the trusted update_urls.json, falls back to
     * kDefaultR2BaseUrl when unset, and strips trailing slashes. Single
     * source of truth for that resolution:
     * check_for_updates() caches its result into cached_r2_base_url_, and
     * refresh_config_snapshot() stores it for off-thread readers.
     *
     * @warning MAIN THREAD ONLY by convention, not by need: it reads
     *          update_urls.json from disk (helix::config_trust::read_update_urls())
     *          and no Config. Off-thread callers want config_snapshot().
     */
    static std::string effective_r2_base_url();

    /**
     * @brief Main-thread snapshot of the Config-derived update settings.
     *
     * Exists so diagnostics that run on a worker thread (the debug bundle is
     * collected on HttpExecutor::slow()) can report the channel and effective
     * manifest URL without reading Config off the main thread.
     */
    struct ConfigSnapshot {
        std::string channel;     ///< "stable" | "beta" | "dev"
        std::string r2_base_url; ///< effective, normalized manifest base URL
    };

    /**
     * @brief Re-read the Config-derived settings into the diagnostics snapshot.
     * @warning MAIN THREAD ONLY (reads Config).
     *
     * Called from init() so the snapshot is valid before any check has run, and
     * again whenever the user changes the channel, so a switch is visible
     * without waiting for a check.
     */
    void refresh_config_snapshot();

    /** @brief Thread-safe copy of the diagnostics snapshot. Safe from any thread. */
    ConfigSnapshot config_snapshot() const;

    /**
     * @brief Find a local install.sh by searching well-known paths
     * @param extra_search_paths Additional paths to search (prepended to default list)
     * @return Path to install.sh if found, empty string otherwise
     *
     * Searches exe-relative path first, then well-known install locations.
     * Used as fallback when installer cannot be extracted from update tarball.
     */
    static std::string
    find_local_installer(const std::vector<std::string>& extra_search_paths = {});

    /**
     * @brief Extract install.sh from a release archive into a directory
     * @param tarball_path Path to the .tar.gz or .zip release archive
     * @param extract_dir  Directory to extract into (a .tar.gz creates its helixscreen/
     *                    subdir inside it; a .zip extracts flat)
     * @return Path to the extracted installer (chmod +x applied), or empty string on failure
     *
     * A .tar.gz is read with GNU tar xzf first, falling back to cp+gunzip+tar for
     * BusyBox compatibility; a .zip goes through extract_zip_member().
     * The fallback avoids gunzip -k (keep-original) which is absent on older BusyBox builds.
     * Exposed as public static for unit testing.
     */
    static std::string extract_installer_from_tarball(const std::string& tarball_path,
                                                      const std::string& extract_dir,
                                                      const helix::ChildEnvironment& env);

    /**
     * @brief The directories the self-restart sentinel is written to and settled from
     *
     * `.helixscreen` beside @p install_root, where helixscreen-update.service and
     * the launcher's rollback look (`<install parent>/.helixscreen`) and which
     * the service unit's ReadWritePaths= keeps writable; then
     * backup_fallback_dir() when it differs. @p install_root is the resolved
     * path while the unit names the one the installer was given, so a
     * symlinked install under $HOME meets the unit only through the second.
     * Without a resolved install root, backup_fallback_dir() alone.
     */
    static std::vector<std::string> self_restart_sentinel_dirs(const std::string& install_root);

    /**
     * @brief Write the self-restart sentinel into self_restart_sentinel_dirs()
     *
     * Tells helixscreen-update.service that the app is handling its own restart.
     * Creates the dir first: a box updated only through Moonraker may never have
     * had it created. Exposed as public static for unit testing.
     * @param installer_pid install.sh's pid while it runs, so the sentinel
     *        outlives a reconnect or restart meanwhile; 0 when none runs.
     * @return true when the sentinel was written
     */
    static bool write_self_restart_sentinel(int installer_pid = 0);

    /**
     * @brief Does the sentinel name an install.sh that is still running? It is
     *        then kept, whatever reconnect or restart happens meanwhile.
     */
    static bool sentinel_installer_running();

    /**
     * @brief on_connected()'s sentinel rule: keep it while an install runs or
     *        while it is fresh (removed later by a one-shot timer), otherwise
     *        remove it and ask Moonraker to refresh the update entry.
     */
    void settle_sentinel_after_connect(helix::IMoonrakerClient& client);

    /**
     * @brief After install.sh: keep the sentinel written before it when the
     *        install succeeded (the restart follows), install.sh may still be
     *        running, or the swap already made the new tree live, so a restart
     *        follows under the rollback guard; remove it otherwise. Exposed
     *        for unit testing.
     */
    static void settle_self_restart_sentinel(bool installed);

    /**
     * @brief Remove <install_root>.old left by an earlier update, unless the
     *        launcher's rollback guard still needs it. Exposed for unit testing.
     */
    static void cleanup_stale_old_install(const std::string& install_root);

    bool is_version_dismissed(const std::string& version) const;

    /** @brief Dismiss the current cached update version (persists to config) */
    void dismiss_current_version();

    /**
     * @brief The launcher put the previous version back after an automatic
     *        install of result.to_version did not come up healthy.
     *
     * Tells the user, records it, and dismisses that version so the scheduler
     * never installs it unprompted again. Main thread.
     */
    void report_rollback(const helix::update::RollbackResult& result);

    /// Shows the stored "Update Rolled Back" notice, if any, and forgets it once
    /// it has been on screen for kRollbackNoticeSeconds. Main thread.
    void show_pending_rollback_notice();

    /**
     * @brief Handle notification that Moonraker has finished updating HelixScreen
     *
     * Called when we receive a notify_update_response indicating our own update
     * is complete. Writes the self-restart sentinel (so helixscreen-update.service
     * skips its restart on systemd) and triggers _exit(0) to let the
     * watchdog/systemd restart with the new binary.
     *
     * Works on all platforms (systemd, SysV, unsupervised). The
     * helixscreen-update.path watcher covers the same event on systemd only.
     */
    static void handle_external_update_complete();

    /**
     * @brief Whether startup must relink the user config before Config::init reads it
     *
     * Moonraker's type:web update replaces the install root, so the config links
     * into printer_data and the platform hooks file are gone until
     * config/restore-user-config.sh runs. A service manager that restarts the
     * service (@p service_restarts, getenv("HELIX_SERVICE_RESTARTS"), set by
     * helixscreen.service) runs it before every start. Without one, helix-watchdog
     * starts the extracted binary directly after an update and nothing else runs
     * it, so the starting process does, whichever version it was updated from
     * (#2147). Only a deployed layout (is_deployed_layout) has the script to run,
     * and a firmware-supervised host (helix::firmware_supervised()) never updates
     * itself, so neither runs it. Nor does a copy that is not the printer's
     * install (@p printers_install false, from
     * helix::install_provenance::is_printers_install): the script would link that
     * copy's config to the installed app's files.
     */
    static bool startup_runs_restore(const char* service_restarts, const std::string& install_root,
                                     bool printers_install);

    /// True when @p install_root is an installed tree
    /// (helix::install_provenance::is_install_tree).
    static bool is_deployed_layout(const std::string& install_root);

    /// Upper bound on the restore before startup goes ahead without it.
    static constexpr std::chrono::milliseconds kRestoreDeadline{10000};

    /**
     * @brief Run <install_root>/config/restore-user-config.sh and wait for it
     *
     * /bin/sh with a fixed argv, no shell string; the child inherits the
     * environment. Ended past @p deadline. Every outcome is logged and none is
     * fatal: startup goes ahead either way.
     * @return the script's exit code, or -1 when it is missing, could not be
     *         started, or was ended at the deadline
     */
    static int run_restore_user_config(const std::string& install_root,
                                       std::chrono::milliseconds deadline = kRestoreDeadline);

    /**
     * @brief React to a (re)connected Moonraker: finish a self-restart and listen for updates
     *
     * Settles the self-restart sentinel by settle_sentinel_after_connect()'s rule:
     * removed once no install runs and it is no longer fresh, because the app came
     * back up and helixscreen-update.service no longer needs to be suppressed.
     * Removing it also asks Moonraker to re-read the version it reports for
     * HelixScreen. Subscribes to notify_update_response to catch an update
     * finished from Mainsail. Idempotent: every discovery calls it, and a repeat
     * replaces the earlier subscription.
     */
    void on_connected(helix::IMoonrakerClient& client);

    /** @brief Drop the subscription on_connected() made. Safe when never attached. */
    void detach(helix::IMoonrakerClient& client);

    /** @brief Start automatic update checking (15s initial, then 24h periodic) */
    void start_auto_check();

    void stop_auto_check();

    /// What the auto-update tick reads from the clock and the touch screen.
    struct AutoUpdateNow {
        int local_minute_of_day = 0;     ///< 0..1439, by the screen's timezone
        int64_t seconds_since_touch = 0; ///< Time since the last touch
        int local_day = 0;               ///< year * 1000 + day of year, local
    };

    /**
     * @brief One pass of the Automatic updates scheduler (#1304). Main thread only.
     *
     * Gathers the setting, the print lifecycle, a pending power-loss resume and the
     * cached release, asks decide_auto_update(), and on InstallNow runs the same
     * download and install path as the Install Update button, without its confirm
     * step. Only a forward, signature-verified, undismissed release qualifies.
     * Installs at most once per release in a run: a failed attempt is retried
     * only after a restart.
     */
    helix::update::AutoUpdateDecision auto_update_tick(const AutoUpdateNow& now);

    /// The clock and touch reading auto_update_tick() uses in production.
    static AutoUpdateNow auto_update_now_from_system();

    // LVGL subjects for notification modal
    lv_subject_t* release_notes_subject();
    lv_subject_t* changelog_visible_subject();

    enum class ZipIntegrity {
        Ok,           ///< Archive verified intact.
        Corrupt,      ///< Archive is damaged or not a zip at all.
        Unverifiable, ///< No tool on this system can test it — caller falls back to SHA256.
    };

    /**
     * @brief Test a .zip archive's integrity with whatever tool can do it.
     *
     * `unzip -t` cannot be the primary check: support depends on the firmware's
     * BusyBox vintage (prestonbrown/helixscreen#993). Verified on-device:
     *
     * | Platform                 | BusyBox | `unzip -t`            |
     * |--------------------------|---------|-----------------------|
     * | FlashForge AD5M          | 1.29.3  | absent — rejects `-t` |
     * | Creality K1              | 1.31.1  | absent — rejects `-t` |
     * | Elegoo Centauri Carbon   | 1.36.1  | present, correct      |
     *
     * On the first two, `unzip -tqq` exits 1 with "invalid option -- 't'", so
     * its exit code would report an intact download as a corrupt archive.
     * python3's `zipfile.testzip()` does a real per-entry CRC check and
     * behaves identically everywhere, so it is tried first, but it needs zlib
     * as well as zipfile (release zips are deflated, and the AD5M's python3.7
     * has no zlib). A python that cannot test is not read as Corrupt: the
     * check falls back to `unzip -l`, and reports Unverifiable only when
     * there is no unzip either.
     *
     * Public and static so it can be unit-tested directly.
     */
    static ZipIntegrity verify_zip_integrity(const std::string& zip_path,
                                             const helix::ChildEnvironment& env);

    enum class ZipTool {
        Unzip,  ///< An `unzip` binary is available.
        Python, ///< No unzip, but python3 with zipfile+zlib can do the job.
        None,   ///< Neither — zip releases cannot be handled at all.
    };

    /**
     * @brief Decide how (or whether) this system can read zip archives.
     *
     * Not every supported platform ships `unzip`: the Creality K2's OpenWrt
     * firmware has no unzip binary and no BusyBox unzip applet, but does carry
     * python3 with zipfile+zlib. So a zip install may not require `unzip`
     * outright: that fails every in-app update on that firmware before it
     * downloads.
     */
    static ZipTool available_zip_tool(const helix::ChildEnvironment& env);

    /**
     * @brief Extract a single member from a .zip archive.
     *
     * Prefers `unzip -q -o`, falling back to python3's zipfile when no unzip
     * binary exists (K2). Restores the member's mode bits on the python path —
     * zipfile.extract() drops them, and an install.sh or bin/helix-screen that
     * lands without its exec bit is useless.
     *
     * Public and static so it can be unit-tested directly.
     *
     * @return 0 on success, non-zero on failure.
     */
    static int extract_zip_member(const std::string& zip_path, const std::string& extract_dir,
                                  const std::string& member, const helix::ChildEnvironment& env);

    /**
     * @brief Run a program with no shell, starting from @p env
     *
     * Stdout goes to /dev/null, and so does stderr unless it is captured.
     * A bare program name is looked up on @p env's PATH (a default one when it
     * has none), never in the working directory; one not found there is not
     * run at all.
     *
     * Public and static so it can be unit-tested directly.
     *
     * @param args Argument list; args[0] is the program (a path, or a name on PATH)
     * @param capture_stderr Pipe the child's stderr and log it when the command fails
     * @return The child's exit code, 127 when the program could not be run, or
     *         -1 when fork() or waitpid() failed or the child died on a signal
     */
    static int safe_exec(const std::vector<std::string>& args, const helix::ChildEnvironment& env,
                         bool capture_stderr = false);

  private:
    // Test-only seam (tests/test_helpers/update_checker_test_access.h). Seeds
    // cached_info_ + status_ so has_update_available() answers true without a
    // network round trip — the gate every "an update exists" consumer sits
    // behind. Kept out of the production API so no shipped code can fake one.
    friend class UpdateCheckerTestAccess;

    UpdateChecker() = default;
    ~UpdateChecker();

    UpdateChecker(const UpdateChecker&) = delete;
    UpdateChecker& operator=(const UpdateChecker&) = delete;

    /// Runs on the check worker thread; never touches LVGL.
    void do_check();

    // Channel-specific fetch methods
    bool fetch_stable_release(ReleaseInfo& info, std::string& error);
    /// The newer of fetch_beta_line_release() and fetch_stable_release()
    /// (helix::pick_channel_release()), so Beta never trails Stable.
    bool fetch_beta_release(ReleaseInfo& info, std::string& error);
    /// The beta manifest, or GitHub's newest beta-line release when it cannot be reached.
    bool fetch_beta_line_release(ReleaseInfo& info, std::string& error);
    /// The dev manifest (dev_url's, else R2's), or without a dev_url GitHub's newest
    /// prerelease when R2 cannot be reached.
    bool fetch_dev_release(ReleaseInfo& info, std::string& error);
    /// GitHub's release list read with @p parse, then verify_github_release() for
    /// @p channel: the beta and dev fallbacks when their R2 manifest cannot be reached.
    bool fetch_github_list_release(std::string_view channel,
                                   bool (*parse)(const std::string&, ReleaseInfo&, std::string&,
                                                 const std::vector<std::string>&),
                                   ReleaseInfo& info, std::string& error);
    /// helix::verify_github_fallback_release() on @p info, a release the GitHub API picked
    /// for @p channel because its manifest on R2 could not be reached.
    void verify_github_release(ReleaseInfo& info, std::string_view channel);

    /// How fetching a channel manifest ended. Unreachable lets stable and beta fall back to
    /// GitHub, whose answer installs only through the release's own signed manifest
    /// (verify_github_release()); Refused does not: a manifest whose signature fails is
    /// reported, not papered over with another source.
    enum class ManifestFetch { Ok, Unreachable, Refused };

    // R2 CDN fetch (used as primary source before GitHub fallback)
    ManifestFetch fetch_r2_manifest(const std::string& channel, ReleaseInfo& info,
                                    std::string& error);

    /// GETs @p manifest_url and `<manifest_url>.minisig` and parses the manifest only when
    /// the signature verifies as @p channel's manifest against cached_release_pubkey_, or on
    /// the dev channel cached_dev_pubkey_.
    ManifestFetch fetch_verified_manifest(const std::string& manifest_url,
                                          const std::string& channel, ReleaseInfo& info,
                                          std::string& error);
    std::string get_r2_base_url() const;

    /**
     * @brief Report result to callback on LVGL thread
     * @param status Final status
     * @param info The release that was fetched, or nullopt when none was
     * @param error Error message (empty if no error)
     */
    void report_result(Status status, std::optional<ReleaseInfo> info, const std::string& error);

    /// Report what a check that fetched @p info concludes for a build at @p current_version:
    /// available, a downgrade, up to date, or an Error carrying the release when it has
    /// no build for this board.
    void report_fetched_release(ReleaseInfo info, const std::string& current_version);

    /// Last hop of sync_moonraker_channel(): restart Moonraker when the entry it has
    /// loaded (machine.update.status) does not match @p want_listed, unless a job holds
    /// the machine (the sync then runs again when it ends) or update_manager is busy.
    /// @p restart_key names the file state and wish a restart would be for; empty when
    /// another copy of the stanza decides what Moonraker lists, so no restart can help.
    /// A mismatch with an empty key, or one a restart for the same key already met, is
    /// logged once and left, so nothing restarts Moonraker in a loop.
    /// @p gen is the sync's moonraker_sync_generation_.
    void restart_moonraker_for_channel(helix::IMoonrakerAPI& api, uint64_t gen, bool want_listed,
                                       const std::string& restart_key);
    /// The restart_key of the last Moonraker restart a channel sync made.
    std::string moonraker_restarted_for_;
    /// The mismatch last logged as left alone, so it is logged once.
    std::string moonraker_mismatch_logged_;
    /// sync_moonraker_channel() with this install's directory supplied; the stanza's
    /// `path:` must resolve to it.
    void sync_moonraker_channel_for(const std::string& install_root);
    /// The sync itself, on the connection @p api; null does nothing.
    void sync_moonraker_channel_with(helix::IMoonrakerAPI* api, const std::string& install_root);
    /// Run sync_moonraker_channel_for(@p install_root) again once no job holds the
    /// machine. Main thread only; one pending run at a time.
    void defer_moonraker_sync_until_job_ends(const std::string& install_root);
    /// Watches the print lifecycle while a sync waits for a job to end.
    ObserverGuard moonraker_sync_after_job_;
    /// The install root the last channel sync was for, which a deferred run reuses.
    std::string moonraker_sync_root_;
    /// The version this build runs as. Moonraker's update entry offers the newest
    /// stable release, which is older than a running prerelease, so the entry is
    /// listed only while a stable build runs.
    std::string running_version_ = HELIX_VERSION;
    /// on_channel_changed() short of the moonraker.conf sync.
    void recheck_for_channel();

#ifdef __ANDROID__
    /**
     * @brief On a Play install, report what Google Play will serve instead of the manifest
     *
     * @param manifest The fetched manifest release (empty version if the fetch failed)
     * @param manifest_error Why the manifest fetch failed (empty on success)
     * @return true if the check was reported here; false for a non-Play install,
     *         whose manifest result the caller reports as usual
     */
    bool report_play_verdict(ReleaseInfo manifest, const std::string& manifest_error);
#endif

    void init_subjects();

    // State (protected by mutex_)
    std::atomic<Status> status_{Status::Idle};
    std::optional<ReleaseInfo> cached_info_;
    std::string error_message_;
    mutable std::mutex mutex_;

    // Rate limiting
    std::chrono::steady_clock::time_point last_check_time_{};
    static constexpr auto kMinCheckInterval = std::chrono::minutes{10};

    // Threading
    std::thread worker_thread_;
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> shutting_down_{false};
    /// Bumped by each moonraker.conf sync and by detach(), so an in-flight sync
    /// yields to a newer one and abandons a printer it was detached from.
    std::atomic<uint64_t> moonraker_sync_generation_{0};
    /// What the channel sync asks instead of updates_externally_managed() (a test's
    /// stand-in); null asks updates_externally_managed() itself.
    bool (*externally_managed_)() = nullptr;
    std::atomic<bool> initialized_{false};
    Callback pending_callback_;

    // Channel cached on main thread before worker spawns (Config is not thread-safe).
    // These are written ONCE in check_for_updates() before the worker is spawned,
    // which is the only thing that makes the worker's UNLOCKED reads of them
    // (do_check(), get_r2_base_url()) safe. Never write them anywhere else — a
    // refresh from the main thread would race an in-flight worker.
    UpdateChannel cached_channel_{UpdateChannel::Stable};
    std::string cached_dev_url_;
    std::string cached_r2_base_url_;
    /// Where the release-list fallbacks ask; empty means GitHub's API. Tests only.
    std::string github_releases_url_;
    /// The keys channel manifests must verify against: the compiled-in release keys unless
    /// update_urls.json names others.
    std::string cached_release_pubkey_;
    std::string cached_release_pq_pubkeys_;
    /// The dev keys, trusted on the dev channel only; empty when update_urls.json names keys.
    std::string cached_dev_pubkey_;
    std::string cached_dev_pq_pubkeys_;

    // Diagnostics-only mirror of the two Config-derived values above, deliberately
    // SEPARATE from cached_* so it can be refreshed at any time on the main thread
    // without racing a running check. Written and read only under mutex_; no worker
    // thread ever touches it.
    ConfigSnapshot config_snapshot_;

    // LVGL subjects for UI binding (update check)
    helix::Subject status_subject_{};
    helix::Subject version_text_subject_{};
    helix::Subject new_version_subject_{};

    // String buffers for string subjects (must outlive subjects)
    char version_text_buf_[256]{};
    char new_version_buf_[64]{};

    // What update_version_text shows, kept untranslated so a language switch
    // can render it again. Main thread only.
    struct ShownVersionText {
        Status status = Status::Idle;
        std::string version;
        bool is_downgrade = false;
        std::string error;
        /// Error only: why the release named by `version` is refused. The text is
        /// composed at render time, where lv_tr is safe.
        helix::CheckRefusal refusal = helix::CheckRefusal::None;
    };
    ShownVersionText shown_{};
    void render_version_text();

    // Download state
    std::atomic<DownloadStatus> download_status_{DownloadStatus::Idle};
    std::atomic<int> download_progress_{0};
    std::string download_error_;
    std::thread download_thread_;

    /// The flags one install and its restart share between the checker and
    /// the download worker that runs it. Both hold a counted copy, so the
    /// worker sets them after the checker is gone at process exit.
    struct InstallState {
        /// Latched by perform_update_restart() so the marshalled LVGL-thread
        /// call and the worker's backstop cannot both fork+exec.
        std::atomic<bool> restart_initiated{false};
        /// From the first sentinel write before install.sh until the install
        /// settles (removed on failure, rewritten for the restart on success):
        /// the sentinel is this process's to keep, whatever reconnect happens
        /// meanwhile.
        std::atomic<bool> installing{false};
        /// Test-only stand-in for the fork/exec + ::_exit(0) in
        /// perform_update_restart(). Never set in production; the only writer
        /// is UpdateCheckerTestAccess, before anything can reach the restart.
        std::function<void()> restart_action;
    };

    /// Everything do_install() and finish_install_and_restart() read. The
    /// checker fills it on the main thread, when a download worker starts or
    /// at a call from there, and after that the install reads no member of
    /// the checker.
    struct InstallPlan {
        /// A plan cannot exist without the flags it sets.
        explicit InstallPlan(std::shared_ptr<InstallState> install_state)
            : state(std::move(install_state)) {}

        std::shared_ptr<InstallState> state;
        std::string version;
        std::string install_root_override; // tests only
        std::string install_log_override;  // tests only
        /// The app's environment as the main thread planned the install with it:
        /// every child the install runs starts from this, not from a later change.
        helix::ChildEnvironment environment;
        /// The launcher's rollback guard directory and whether this device rolls
        /// back an automatic update, decided when the install was planned.
        std::string rollback_dir;
        bool rollback_supported = false;
        /// Restarted by a supervisor (systemd or the watchdog) rather than itself.
        bool supervised = false;
        std::chrono::milliseconds timeout{0};
        /// How often the wait for install.sh checks whether it has exited.
        std::chrono::milliseconds poll_interval{200};
        uint32_t complete_hold_ms = 0;
        uint32_t restart_hold_ms = 0;
        uint32_t restart_marshal_timeout_ms = 5000;
        bool stop_after_arm_for_test = false;
        std::function<bool()> machine_busy_hook;
    };

    /// State of one download worker, shared by the checker and that worker. The
    /// worker holds its own counted copy, so a worker that outlives shutdown()
    /// or the checker itself reads and writes only this.
    struct DownloadWorker {
        /// @param start_lifetime The checker's generation when the worker starts.
        /// @param start_plan What do_install() will read; it carries the install flags.
        DownloadWorker(helix::LifetimeToken start_lifetime, InstallPlan start_plan)
            : lifetime(std::move(start_lifetime)), plan(std::move(start_plan)) {}

        /// Clears `active` when the worker's body returns, however it returns.
        struct ActiveGuard {
            std::shared_ptr<DownloadWorker> worker;
            ~ActiveGuard() {
                worker->active.store(false);
            }
        };

        /// True from just before the worker is spawned until its body returns.
        /// The re-entry guard and the shutdown reap both key off this rather
        /// than download_status_, which a cancel resets to Idle under a live
        /// worker.
        std::atomic<bool> active{true};
        /// Set by a reap that stopped waiting for the worker. At its next check
        /// the worker stops, and a report it queued is dropped by `lifetime`.
        /// Nothing clears it, so a later init() does not revive the worker.
        std::atomic<bool> abandoned{false};
        /// Set by cancel_download(), by shutdown() and by the destructor: the
        /// worker stops once its transfer has returned, and do_install()
        /// refuses to start for it. A worker can pass that refusal just
        /// before the flag is set and install on. That is safe: do_install()
        /// reads only `plan` and reaches the checker only through the lambdas
        /// `lifetime` queues, so it needs nothing of the checker, not even the
        /// one being destroyed at process exit. Its one other stop is
        /// TelemetryManager, where a failed install leaves its record.
        std::atomic<bool> cancelled{false};
        /// The checker's generation when the worker started. Every report the
        /// worker makes is queued through it, and the queue drops a report once
        /// shutdown() or the destructor has moved the generation on.
        helix::LifetimeToken lifetime;
        /// The release as the main thread saw it when the worker started. The
        /// worker never reads cached_info_.
        std::string url;
        /// The same file on GitHub, tried when @c url fails; empty when there is none.
        std::string mirror_url;
        /// Ends the transfer in flight when the user cancels.
        std::shared_ptr<helix::tls::TransferCancel> transfer_cancel;
        std::string version;
        std::string sha256;
        size_t download_bytes = 0;
        /// The progress the worker's callback queued last; the worker's alone.
        int progress_shown = 0;
        /// What do_install() will read, taken on the main thread with the rest.
        InstallPlan plan;
    };
    /// The live worker's state. It is created before the worker's thread and
    /// never while a worker is alive, so a joinable download_thread_ always has
    /// one behind it.
    std::shared_ptr<DownloadWorker> download_worker_;
    /// The install and restart flags the checker shares with a download worker
    /// that runs do_install(). Created once, never replaced: a worker still
    /// inside the install at process exit keeps its counted copy.
    std::shared_ptr<InstallState> install_state_ = std::make_shared<InstallState>();
    /// Where do_install() logs install.sh's output instead of the system log; tests only.
    std::string install_log_override_;
    /// How long do_install() waits for install.sh before killing it.
    std::chrono::milliseconds install_timeout_{std::chrono::seconds(600)};
    /// How often that wait checks whether install.sh has exited.
    std::chrono::milliseconds install_poll_interval_{200};
    /// How long each terminal frame is held so the LVGL thread can paint it.
    /// update_download_modal.xml documents 2s on Complete, then 1s on
    /// Restarting. Members rather than constants so tests need not wait 3s.
    uint32_t complete_hold_ms_{2000};
    uint32_t restart_hold_ms_{1000};
    /// How long the worker waits for the LVGL thread to run the queued restart
    /// before doing it itself. Must comfortably exceed one main-loop tick; it
    /// guards only against a main loop that is no longer running.
    uint32_t restart_marshal_timeout_ms_{5000};

    // Download LVGL subjects
    helix::Subject download_status_subject_{};
    helix::Subject download_progress_subject_{};
    helix::Subject download_text_subject_{};
    char download_text_buf_[256]{};

    // Download internals
    //
    // The download worker's reports and do_download() itself are static, so
    // the compiler keeps the worker off the checker: before do_install() it
    // calls no member function of the checker, and the checker's address goes
    // only into the lambdas its token queues for the main thread.
    /// A download worker's status report, queued to the main thread through the
    /// worker's token. The worker never writes download_status_ or a subject.
    static void report_from_worker(UpdateChecker* checker, const DownloadWorker& worker,
                                   DownloadStatus status, int progress, const std::string& text,
                                   const std::string& error = "");
    /// A download worker's failure as one queued unit: the status the screen
    /// shows and the telemetry record behind it, both written on the main
    /// thread through the worker's token.
    static void report_download_failure(UpdateChecker* checker, const DownloadWorker& worker,
                                        const char* telemetry_kind, const std::string& text,
                                        const std::string& error, int http_code = -1,
                                        int64_t file_size = -1, int64_t exit_code = -1,
                                        const std::string& telemetry_error = "",
                                        int telemetry_code = 0,
                                        const std::string& telemetry_host = "");
    /// Where a report goes: through the worker's token from the download
    /// worker, straight to the status at a call on the main thread.
    static void report_download(UpdateChecker* checker, DownloadWorker* worker,
                                DownloadStatus status, int progress, const std::string& text,
                                const std::string& error);
    /// Runs @p fn on the main thread. A download worker's call goes through
    /// its token, so the queue drops it once that worker is stale; a call from
    /// the main thread is queued at once.
    static void queue_on_main(DownloadWorker* worker, const char* tag,
                              helix::ui::UpdateCallback fn);
    /// Runs on the download worker. Up to do_install() the worker reads its own
    /// state and static functions only: once a reap marks it abandoned it stops
    /// at its next check, and every report it makes is queued through its
    /// token, so nothing it does before the install needs the checker.
    static void do_download(UpdateChecker& checker, InstallOrigin origin, DownloadWorker& worker);
    /// Takes what do_install() will read: the checker's install settings and
    /// its counted copy of the install flags. Main thread only.
    InstallPlan make_install_plan(const std::string& version) const;
    /// The same for the cached release's version, or "unknown" without one.
    InstallPlan make_install_plan() const;
    /// The cached release's version, or kUncachedVersion without one. The one
    /// expression behind both ways to a plan. Caller holds mutex_.
    std::string cached_version_locked() const;
    /// A download worker for the cached release, ready for its thread: its
    /// lifetime token, the release as this thread sees it, and its install
    /// plan. Main thread only.
    std::shared_ptr<DownloadWorker> make_download_worker();
    /// Runs install.sh from `plan`. Static: it reads no member of the checker.
    /// A download worker whose download was cancelled reports Idle instead.
    /// @param checker Receives the status reports.
    /// @param worker The download worker that got here, when one did: its
    ///        reports are queued through its token. A call on the main thread
    ///        passes none and reports at once.
    static void do_install(UpdateChecker* checker, const InstallPlan& plan,
                           const std::string& tarball_path,
                           InstallOrigin origin = InstallOrigin::User,
                           DownloadWorker* worker = nullptr);

    /**
     * @brief Publish the terminal frames, then hand the restart to the LVGL thread.
     *
     * Runs on the download worker, at the tail of a successful do_install().
     * Each report is queued for the main thread, so calling
     * ::_exit(0) from here leaves the last painted frame at "Installing... Do
     * not power off your printer." Holding between the writes lets the LVGL
     * thread render them, and the exit itself is marshalled the way the
     * notify_update_response handler queues handle_external_update_complete()
     * instead of calling it from the WebSocket callback.
     *
     * Split out of do_install() so the ordering is unit-testable — do_install()
     * itself runs install.sh and cannot be.
     */
    static void finish_install_and_restart(UpdateChecker* checker, const InstallPlan& plan,
                                           const std::string& install_root,
                                           DownloadWorker* worker = nullptr);

    /**
     * @brief Restart into the newly installed binary. Does not return.
     *
     * Once-only: the marshalled LVGL-thread call and the worker's backstop both
     * reach it, and only the first may fork/exec.
     */
    static void perform_update_restart(InstallState& state, const std::string& install_root,
                                       bool supervised);

    /// Bounded wait for the download worker, then join or detach.
    /// @see the implementation for why detaching is the only option available.
    void reap_download_thread(std::chrono::milliseconds wait);

    static bool validate_elf_architecture(const std::string& tarball_path,
                                          const helix::ChildEnvironment& env);

    /// Cancel the auto-check timer without logging. Split out of stop_auto_check()
    /// so the destructor can share it — spdlog may already be gone by then.
    void cancel_auto_check_timer();
    void cancel_sentinel_cleanup_timer();

    /// Writes the rollback marker for the launcher's guard from the previous
    /// version install.sh kept. Download worker, after a successful install.
    static void arm_rollback_guard(const std::string& guard_dir, const std::string& install_root,
                                   const std::string& version, const char* previous_note);

    /// Does a job (or a pending power-loss resume) hold the machine, or is Klipper not ready?
    /// Asked on the main thread from the download worker; false only on a clear answer.
    /// @param hook A test's stand-in for the question; empty asks the main thread.
    static bool machine_busy(const std::function<bool()>& hook);

    /// The main-thread answer behind machine_busy(): a job or pending
    /// power-loss resume holds the machine, or Klipper is not ready.
    static bool machine_busy_on_main();

    // Auto-check timer
    lv_timer_t* auto_check_timer_{nullptr};
    lv_timer_t* auto_install_timer_{nullptr};
    /// Removes a sentinel on_connected() found too fresh to remove yet.
    lv_timer_t* sentinel_cleanup_timer_{nullptr};
    /// Version the scheduler already started installing in this run; never retried unprompted.
    std::string auto_install_attempted_version_;
    /// Persists @p version as installed by the scheduler, so the restart that follows does not
    /// install it again while the running build still differs from it. Main thread.
    void remember_auto_installed(const std::string& version);
    /// Test seam: replaces start_download() for auto_update_tick().
    std::function<void()> auto_install_hook_;
    /// Replaces machine_busy()'s main-thread question in tests.
    std::function<bool()> machine_busy_hook_;
    /// do_install() returns once the guard is armed, before the restart; tests only.
    bool stop_after_arm_for_test_ = false;
    /// The install root do_install() installs into instead of this binary's; tests only.
    std::string install_root_override_;
    /// Local day (year * 1000 + day of year) the scheduler gave up on after
    /// RetryTomorrow; later ticks that night wait without asking again.
    int auto_skip_day_ = -1;

    // Notification subjects
    helix::Subject release_notes_subject_{};
    helix::Subject changelog_visible_subject_{};
    char release_notes_buf_[2048]{};

    SubjectManager subjects_;
    bool subjects_initialized_{false};

    /// Expires the status/progress callbacks queued from the check and download
    /// worker threads. Declared after `subjects_` so reverse-order member
    /// destruction invalidates it before the subjects it protects; also
    /// invalidated by shutdown(), which is where this class tears its subjects
    /// down (it has no deinit_subjects()). The in-lambda `subjects_initialized_`
    /// tests are not a substitute — reading that flag is itself a member access
    /// on a possibly-freed `this` (#1165, #1146).
    helix::AsyncLifetimeGuard async_lifetime_;
};

/**
 * @brief Parse a GitHub release API response into ReleaseInfo
 *
 * Declared in the header so the asset-selection rule — a platform key must
 * anchor its tarball exactly, so x86 never selects the x86-desktop asset whose
 * name carries the x86 prefix — is unit-tested against the shipped function
 * rather than a local twin of it.
 *
 * @param json_str GitHub releases API response body
 * @param info Parsed release info; download_url stays empty when no asset
 *             matches this build's platform (never a wrong-platform fallback)
 * @param error Failure reason when the response is not a valid release
 * @return true when the release parsed to a usable version
 */
namespace helix {
bool parse_github_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                          std::string& error);

/// parse_github_release() for a build whose asset may sit under any of
/// @p asset_keys, tried in order (helix::platform::release_asset_keys()).
bool parse_github_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                          std::string& error, const std::vector<std::string>& asset_keys);

/// True for a version the beta line ships: a beta (`1.2.0-beta.1`), a release candidate
/// (`1.1.0-rc.2`) or a release. An alpha belongs to the devel line and the dev channel.
bool is_beta_line_version(const std::string& version);

/// The Beta channel's answer from GitHub's release list @p json_str: the non-draft
/// release with the highest version that is_beta_line_version() (a beta, rc or release),
/// wherever it sits in the list. A devel-line alpha, which GitHub also marks a
/// prerelease, is never it.
bool parse_github_beta_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                               std::string& error, const std::vector<std::string>& asset_keys);

/// The Dev channel's answer from GitHub's release list @p json_str: the non-draft release
/// with the highest prerelease version (an alpha, beta or rc: the dev channel carries the
/// devel line's alphas and every beta). A release without a prerelease suffix never is.
bool parse_github_dev_release(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                              std::string& error, const std::vector<std::string>& asset_keys);

/**
 * @brief Parse a release manifest (R2 and dev channel schema) into ReleaseInfo
 *
 * The asset is the entry under the first of @p asset_keys the manifest lists.
 * A manifest listing none of them parses like a GitHub release with no matching
 * asset: the version is filled in and download_url stays empty (see
 * release_has_build_for_this_board()).
 *
 * @param json_str Manifest body
 * @param info Parsed release info, download URLs included on success
 * @param error Failure reason
 * @param asset_keys Keys this build's asset may sit under, best match first
 * @return true when the manifest names a version
 */
bool parse_release_manifest(const std::string& json_str, UpdateChecker::ReleaseInfo& info,
                            std::string& error, const std::vector<std::string>& asset_keys);

/// The HTTP results of fetching a manifest's two signature files. A status of 0 means the
/// request failed, or was never made because the manifest itself was not fetched.
struct FetchedSignatures {
    int minisig_status = 0;
    std::string minisig;
    int pqsig_status = 0;
    std::string pqsig;
};

/**
 * @brief parse_release_manifest() only after the manifest's minisign signature verifies
 *
 * @p sigs is the HTTP result of fetching `<manifest URL>.minisig` and `.pqsig`.
 * A missing signature, one by a key @p channel does not trust, a legacy (not prehashed) one,
 * one made for another channel, or a manifest changed after signing fails with @p error set
 * and @p info untouched. On success info.signature_verified is true.
 * docs/devel/RELEASE_SIGNING.md.
 *
 * @param channel The channel the manifest was fetched for; its signature must name it
 * @param keys The keys it may be signed with (release_signature::verify_channel_manifest)
 */
bool parse_signed_release_manifest(const std::string& json_str, const FetchedSignatures& sigs,
                                   std::string_view channel,
                                   const helix::release_signature::ChannelKeys& keys,
                                   UpdateChecker::ReleaseInfo& info, std::string& error,
                                   const std::vector<std::string>& asset_keys);

/// Whether @p info may be downloaded and installed: it came from a manifest whose signature
/// verified and carries the SHA-256 the download is checked against.
bool release_is_verified(const UpdateChecker::ReleaseInfo& info);

/// `https://github.com/prestonbrown/helixscreen/releases/download/<tag>/<file>`, or empty when
/// @p tag is not `v` plus a version made only of letters, digits, '.' and '-'. The host and
/// repository are fixed: nothing a GitHub API answer says can move where the file comes from.
std::string github_release_asset_url(const std::string& tag, std::string_view file);

/// The GitHub copy of a file the release CDN serves for release @p tag, or empty. Only a file
/// directly under `<r2_base>/releases/<tag>/` has one: the release workflow attaches the same
/// file to the GitHub release, so a device that cannot reach the CDN still has a source. The
/// copy is checked against the same SHA-256 as the original.
std::string release_mirror_url(const std::string& download_url, const std::string& r2_base,
                               const std::string& tag);

/// Downloads from each of @p urls in turn until @p download returns a non-zero size or
/// @p stop returns true. Returns that size, or 0 when every source failed; @p used names the
/// source that answered.
size_t download_first_available(const std::vector<std::string>& urls,
                                const std::function<size_t(const std::string&)>& download,
                                const std::function<bool()>& stop, std::string* used = nullptr);

/**
 * @brief parse_release_manifest() of a GitHub release's own signed manifest
 *
 * The manifest is the `release-manifest.json` asset of release @p tag, its signatures the
 * `.minisig` and `.pqsig` beside it (@p sigs: those fetches' HTTP results). It is used only
 * when release_signature::verify_release_manifest() accepts it for @p tag on @p channel, both
 * bodies are within the size limits, and the manifest's own tag and version are @p tag's.
 * Otherwise false with @p error set and @p info untouched. docs/devel/RELEASE_SIGNING.md.
 */
bool parse_signed_github_release_manifest(const std::string& json_str,
                                          const FetchedSignatures& sigs, const std::string& tag,
                                          std::string_view channel,
                                          const helix::release_signature::ChannelKeys& keys,
                                          UpdateChecker::ReleaseInfo& info, std::string& error,
                                          const std::vector<std::string>& asset_keys);

/// What a GET answered. status is 0 when the request failed, too_large set as well when
/// the failure was a body over the request's size limit.
struct HttpGetResult {
    int status = 0;
    std::string body;
    bool too_large = false;
};

/// A GET of @p url that reads at most @p max_bytes of body.
using HttpGet = std::function<HttpGetResult(const std::string& url, size_t max_bytes)>;

/// What a stable or beta check falls back to when the channel manifest is unreachable:
/// @p api_release, the release the GitHub API picked, replaced by the release its signed
/// `release-manifest.json` describes (verified, with that manifest's GitHub URLs and SHA-256)
/// when parse_signed_github_release_manifest() accepts it for @p channel. Only a release newer
/// than @p installed is looked up. A missing or refused manifest returns @p api_release,
/// which check_refusal() refuses as Unverified. The manifest is read within 4 MiB and its
/// signature within 1 KiB, and the signature is asked for only after a 200 manifest.
UpdateChecker::ReleaseInfo verify_github_fallback_release(
    const UpdateChecker::ReleaseInfo& api_release, const std::string& installed,
    std::string_view channel, const HttpGet& get, const helix::release_signature::ChannelKeys& keys,
    const std::vector<std::string>& asset_keys);

/// True when @p info carries a download under one of @p asset_keys, or the build has
/// no asset keys at all (an Android APK updates outside the release assets). A release
/// without one cannot be installed here, and borrowing another board's asset would
/// brick it.
bool release_has_build_for(const UpdateChecker::ReleaseInfo& info,
                           const std::vector<std::string>& asset_keys);

/// release_has_build_for() with this build's helix::platform::release_asset_keys().
bool release_has_build_for_this_board(const UpdateChecker::ReleaseInfo& info);

/// The refusal shown for release @p version when it has no download for @p board_name
/// ("FlashForge Creator 5"). Translated with lv_tr, so main thread only.
std::string no_build_message(const std::string& version, const std::string& board_name);

/// Why @p info, a release other than the installed one, cannot be installed on a build
/// whose asset may sit under any of @p asset_keys; None when it can.
CheckRefusal check_refusal(const UpdateChecker::ReleaseInfo& info,
                           const std::vector<std::string>& asset_keys);

/// The refusal shown for release @p version when only GitHub could be reached to find it.
/// Translated with lv_tr, so main thread only.
std::string unverified_release_message(const std::string& version);

/// What a check that fetched @p info concludes on a build at @p installed. A newer or
/// older release that check_refusal() refuses is an Error, the same version is
/// UpToDate whether or not it could be installed.
struct CheckOutcome {
    UpdateChecker::Status status = UpdateChecker::Status::UpToDate;
    bool is_downgrade = false; ///< UpdateAvailable only: the channel is behind the install
    CheckRefusal refusal = CheckRefusal::None; ///< Error only: why the release is refused
};
CheckOutcome decide_check_outcome(const std::string& installed,
                                  const UpdateChecker::ReleaseInfo& info);

/// decide_check_outcome() for a build whose asset may sit under any of @p asset_keys.
CheckOutcome decide_check_outcome(const std::string& installed,
                                  const UpdateChecker::ReleaseInfo& info,
                                  const std::vector<std::string>& asset_keys);

/// What reading one channel's release source answered: a release, or the error that
/// stopped it.
struct ChannelRead {
    bool ok = false;
    UpdateChecker::ReleaseInfo info; ///< Set when ok
    std::string error;               ///< Set when !ok
};

/// The release a channel that reads several sources offers a build at @p installed.
/// @p reads lists the channel's own source first. When every read answered, the newest
/// by helix::version::Version wins; on a tie a read from a signed manifest beats one that
/// is not, else the earlier read wins. When some failed,
/// the newest answer is offered only if it moves the install forward: a partial answer
/// that reads as up to date or as a downgrade may be wrong about what the failed source
/// serves, so the first failure is returned instead. Nothing answered: the first failure.
ChannelRead pick_channel_release(const std::string& installed,
                                 const std::vector<ChannelRead>& reads);

/**
 * @brief Strip a leading 'v' or 'V' from a GitHub release tag
 *
 * GitHub releases are tagged "v1.2.3" but version comparison needs "1.2.3".
 * Declared in the header so the rule is unit-tested against the shipped
 * function rather than a local twin of it.
 *
 * @param tag Release tag as GitHub serves it
 * @return The tag without its version prefix
 */
std::string strip_version_prefix(const std::string& tag);
} // namespace helix
