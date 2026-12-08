// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file helix_plugin_installer.h
 * @brief Auto-installer for helix_print Moonraker plugin
 *
 * Handles detection and installation of the helix_print plugin:
 * - For local Moonraker (localhost): Auto-install via bundled install.sh
 * - For remote Moonraker: Show curl command for manual installation
 *
 * The plugin enables server-side G-code modification, which is faster and
 * safer than client-side modification on memory-constrained devices.
 */

#include "install_provenance.h"
#include "system/process_runner.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
struct HelixPluginInstallerTestAccess; // test-only friend (tests/test_helpers/)

// Plugin Install State

enum class PluginInstallState {
    IDLE,            ///< No installation in progress
    INSTALLING,      ///< Installation is running
    SUCCESS,         ///< Installation completed successfully
    NEEDS_ATTENTION, ///< Uninstall removed the plugin, but left a config file that needs a look
    FAILED           ///< Installation failed
};

/**
 * @brief Outcome of a local uninstall attempt
 *
 * Mirrors install.sh's own --uninstall / --uninstall-auto exit codes: 0
 * maps to SUCCESS, 2 to NEEDS_ATTENTION, anything else to FAILED.
 */
enum class UninstallOutcome {
    SUCCESS,         ///< Plugin removed; nothing left in the config to clean up
    NEEDS_ATTENTION, ///< Plugin removed, but a config file was skipped or failed
                     ///< during the phase-tracking strip and needs a look
    FAILED           ///< Uninstall failed; the plugin may still be present
};

// HelixPluginInstaller Class

/**
 * @brief Manages helix_print plugin detection and installation
 *
 * @note Thread Safety:
 *       - uninstall_local(): blocks for as long as the script runs and invokes
 *         its callback inline, on the calling thread. The Advanced panel calls
 *         it on the main thread, where that callback may touch the UI.
 *       - run_local_install(): Any thread; touches no installer state.
 *       - get_state() / is_installing(): Thread-safe (atomic read).
 *       - All other methods: Main thread only.
 *
 * Usage:
 *   1. Create installer and give it its URL source (set_url_source())
 *   2. Check if plugin is missing:
 *      !get_printer_state().plugin_status_state().service_has_helix_plugin()
 *   3. Check if should prompt: installer.should_prompt_install()
 *   4. For local: begin_local_install() on the main thread, run_local_install()
 *      on a worker, finish_local_install() back on the main thread
 *   5. For remote: show dialog with installer.get_remote_install_command()
 */
class HelixPluginInstaller {
  public:
    using UninstallCallback =
        std::function<void(UninstallOutcome outcome, const std::string& message)>;

    HelixPluginInstaller() = default;
    ~HelixPluginInstaller() = default;

    // Non-copyable, non-movable (atomic members are not movable)
    HelixPluginInstaller(const HelixPluginInstaller&) = delete;
    HelixPluginInstaller& operator=(const HelixPluginInstaller&) = delete;
    HelixPluginInstaller(HelixPluginInstaller&&) = delete;
    HelixPluginInstaller& operator=(HelixPluginInstaller&&) = delete;

    // === Configuration ===

    /**
     * @brief Where the installer reads the Moonraker WebSocket URL, each time it decides
     *
     * The owning panel hands it a reader of its API's live URL, so the answer never
     * waits on an observer to have copied the URL over first. Without a source there
     * is no URL, and a caller that must tell local from remote waits for one.
     */
    void set_url_source(std::function<std::string()> source);
    /**
     * @brief Whether a Moonraker URL is known yet
     *
     * Before the first connection attempt there is no URL, and is_local_moonraker()
     * has nothing to judge; a caller that must tell local from remote waits for this.
     */
    [[nodiscard]] bool has_moonraker_url() const;
    // Where install.sh is found and how long it may run. The running app leaves
    // all three alone, and a test that reaches the script sets its own, since the
    // shipped install.sh edits moonraker.conf. Main thread only, as every reader
    // is: a lookup copies what a worker needs (a LocalInstallJob, or the script
    // path a self-heal captures), so a change during an install touches nothing
    // in flight.
    /**
     * @brief Look for install.sh under @p root, and nowhere else
     *
     * Until this is called, install.sh is looked up beside the executable, in the
     * install root resolved from it and in the share dirs. An empty root is that
     * lookup.
     */
    void set_script_search_root(const std::string& root);
    /**
     * @brief The executable the install root is resolved from
     *
     * @p probe_root is where a firmware's package is probed under. Until this is
     * called, the executable is this process's and the root is "/".
     */
    void set_running_exe(const std::string& exe, const std::string& probe_root);
    /**
     * @brief How long install.sh may run before it is killed
     *
     * Sixty seconds until this is called.
     */
    void set_script_timeout_seconds(int seconds);
    /**
     * @brief Where the host's service definitions are read for service_claim()
     *
     * A directory standing for "/". Until this is called, the real /etc is read.
     */
    void set_service_definition_root(const std::string& root);

    // === Detection ===

    /**
     * @brief Check if Moonraker is running on localhost
     *
     * Uses the WebSocket URL to determine if we're connected locally.
     * Local connections can use auto-install via bundled install.sh.
     *
     * @return true when the URL's host is this machine: a loopback literal
     *         (localhost, 127.0.0.1 or ::1), its own hostname or an address on
     *         one of its interfaces (is_moonraker_on_same_host()); false when
     *         no URL is known or it has no host
     */
    [[nodiscard]] bool is_local_moonraker() const;

    /**
     * @brief Whether the printer's firmware owns HelixScreen's software
     *
     * True when firmware_supervised() says the firmware supervises HelixScreen,
     * or when this app runs from a firmware's own package
     * (board::firmware_manages_updates()). The plugin then has to come from the
     * firmware: its package tree is unreadable to Moonraker's user, and the
     * Moonraker components directory is reset at every boot. Nothing here offers,
     * runs or repairs the install there.
     */
    [[nodiscard]] bool firmware_owns_plugin() const;

    // === Installation ===

    struct SyncInstallResult {
        bool success = false;
        std::string message;
    };

    /**
     * @brief A local install, prepared on the main thread to run on any thread
     *
     * An empty script_path means nothing runs, and refusal says why.
     */
    struct LocalInstallJob {
        std::string script_path;
        int timeout_seconds = 0;
        SyncInstallResult refusal;
    };

    /// What install.sh did, before it is put into words on the main thread.
    struct LocalInstallRun {
        bool installed = false;
        CommandResult failure; ///< the failing command, when not installed
    };

    /**
     * @brief Find install.sh and mark the installer INSTALLING. Main thread only.
     *
     * Firmware-owned plugin, remote Moonraker or no bundled script: the job has
     * no script, carries the refusal, and the state is left as it was.
     */
    [[nodiscard]] LocalInstallJob begin_local_install();

    /**
     * @brief Run a job from begin_local_install(), blocking while install.sh runs
     *
     * Touches no installer state and translates nothing, so a worker thread may
     * run it, even while the installer itself is destroyed. A job with no
     * script runs nothing.
     */
    [[nodiscard]] static LocalInstallRun run_local_install(const LocalInstallJob& job);

    /**
     * @brief Record a job's outcome as SUCCESS or FAILED and word it. Main thread only.
     *
     * A job with no script returns its refusal and leaves the state as it was.
     */
    [[nodiscard]] SyncInstallResult finish_local_install(const LocalInstallJob& job,
                                                         const LocalInstallRun& run);

    /**
     * @brief Attempt local auto-uninstallation
     *
     * Runs the bundled install.sh script with --uninstall-auto. Only works
     * when connected to local Moonraker.
     *
     * @param callback Called with the outcome once the script exits, or with
     *                 FAILED when the uninstall is refused
     */
    void uninstall_local(UninstallCallback callback);

    /**
     * @brief The command a user runs on a remote Moonraker host to install the plugin
     *
     * plugin_remote_install_command() for this app's own release, so the
     * plugin installed matches the app talking to it.
     */
    [[nodiscard]] std::string get_remote_install_command() const;

    /**
     * @brief The PLUGIN_VERSION of the helix_print.py beside install.sh
     *
     * The plugin this app ships; empty when it cannot be found or read.
     */
    [[nodiscard]] std::string bundled_plugin_version() const;

    /**
     * @brief The helix_print.py beside install.sh: the plugin this app ships
     *
     * Empty when no install.sh is found.
     */
    [[nodiscard]] std::string bundled_plugin_file() const;

    /**
     * @brief What the host's service definitions say about the tree install.sh sits in
     *
     * helix::install_provenance::service_claim() for the root that holds
     * moonraker-plugin/install.sh. Moonraker's plugin link and its service belong
     * to the install the service starts: a copy the definitions do not name while
     * they name another never relinks the plugin or restarts Moonraker for it.
     * NamesNoInstall when no install.sh is found.
     */
    [[nodiscard]] install_provenance::ServiceClaim service_claim() const;

    /**
     * @brief Get path to bundled install.sh script
     *
     * Looks in moonraker-plugin/ under the install root (board::resolve_install_root),
     * then beside the executable and in the system share dir.
     *
     * @return Path to script, or empty if not found
     */
    [[nodiscard]] std::string get_install_script_path() const;

    // === Preference Management ===

    /**
     * @brief Check if we should prompt for plugin installation
     *
     * Returns false before the first-run wizard is done, once the user checked
     * "don't ask again", once the prompt is settled for this session, while the
     * firmware owns the plugin (firmware_owns_plugin()), on a Moonraker on this
     * machine that cannot load the plugin, and while a snooze holds
     * (decide_plugin_prompt_snooze()). A remote Moonraker's processes cannot be
     * read from here, so that check never refuses a remote one.
     *
     * @return true if we should show the install prompt
     */
    [[nodiscard]] bool should_prompt_install() const;

    /**
     * @brief Ask no more for the rest of this session
     *
     * Called when the prompt is shown, whatever the user answers, and when the
     * plugin is uninstalled: the plugin then reads as absent, which is no
     * reason to offer it back. Process-wide, because each panel owns its own
     * installer. Main thread only.
     */
    static void settle_prompt_for_session();

    /**
     * @brief Save preference to not prompt again
     *
     * Called when the user dismisses the install dialog with "don't ask
     * again", and when the plugin is uninstalled: removing it is a firmer no
     * than Not Now. The Advanced panel's plugin install row
     * (row_helix_plugin_install) still works afterwards.
     */
    void set_install_declined();

    /**
     * @brief Hold the prompt off for kPluginPromptSnoozeSeconds
     *
     * Called when the install dialog closes without "don't ask again".
     */
    void snooze_install_prompt();

    /// Where the prompt reads the time. Process-wide, because each panel owns
    /// its own installer. Null reads the wall clock.
    using PromptClock = int64_t (*)();
    static void set_prompt_clock(PromptClock clock);

    /// What answers whether the Moonraker on this machine can load the plugin.
    /// Process-wide, like the clock. Null reads the process table.
    using AddonCheck = bool (*)();
    static void set_addon_check(AddonCheck check);

    // === State ===

    [[nodiscard]] PluginInstallState get_state() const;

    [[nodiscard]] bool is_installing() const;

  private:
    /// Reaches the two process-wide prompt flags, which in the running app
    /// only a new process clears: a test that stands for the app starting
    /// again clears them itself.
    friend struct HelixPluginInstallerTestAccess;

    std::function<std::string()> url_source_;
    /// The source's URL now; empty without a source.
    [[nodiscard]] std::string current_websocket_url() const;
    std::atomic<PluginInstallState> state_{PluginInstallState::IDLE};

    // Where install.sh is looked for. Empty means beside the executable, plus the
    // system share dir; a set root is searched alone, so nothing outside it runs.
    std::string script_search_root_;
    // The executable path, and the root the firmware package is probed under,
    // that the install root is resolved from. Empty means /proc/self/exe.
    std::string running_exe_override_;
    std::string probe_root_ = "/";
    // What stands for "/" when the service definitions are read; empty is "/".
    std::string service_definition_root_;
    // How long install.sh may run before it is killed.
    int script_timeout_seconds_ = 60;

    // Set by settle_prompt_for_session(); cleared only by a new process.
    static bool prompt_settled_for_session_;
    // Set by the first snooze check of this process, so a reconnect does not
    // count as another start.
    static bool snooze_checked_this_start_;
    static PromptClock prompt_clock_;
    static AddonCheck addon_check_;
    static int64_t read_prompt_clock();
    /// The executable the install root is resolved from: the one set_running_exe()
    /// set, or this process. Empty when it cannot be read.
    [[nodiscard]] std::string running_exe() const;
};

struct LocalPluginRecipe;

/**
 * @brief HelixPrint's recipe for the local plugin installer
 *
 * The plugin ships beside install.sh, so there is nothing to fetch; `install.sh
 * --no-restart --auto` links it and writes its [helix_print] section, and the
 * caller restarts Moonraker.
 */
LocalPluginRecipe helix_print_plugin_recipe(int install_timeout_seconds);

/// How long closing the install prompt without "don't ask again" holds it off.
inline constexpr int64_t kPluginPromptSnoozeSeconds = 7 * 24 * 60 * 60;

/// Starts a snooze outlasts while the clock cannot measure it. A printer with
/// no RTC and no NTP never can, and it still gets asked again eventually.
inline constexpr int kPluginPromptMaxUnmeasuredStarts = 7;

/// Stored as the snooze time when the clock could not be trusted at dismissal.
inline constexpr int64_t kPluginPromptStampUnknown = 1;

struct PluginPromptSnooze {
    int64_t snoozed_at_s = 0; ///< 0: never snoozed
    int unmeasured_starts = 0;
};

struct PluginPromptSnoozeTurn {
    bool open = false;
    PluginPromptSnooze snooze; ///< what to store
};

/// The snooze to store for a dismissal at @p now_s.
[[nodiscard]] PluginPromptSnooze plugin_prompt_snooze_at(int64_t now_s);

/**
 * @brief Whether a snooze lets the install prompt open at @p now_s
 *
 * A printer without an RTC reads 1970 or its build date until NTP reaches it,
 * so the two readings cannot always be compared:
 * - Both trusted and in order: open once kPluginPromptSnoozeSeconds passed.
 * - Dismissed on an untrusted clock, now trusted: the snooze starts now.
 * - Clock untrusted, or behind the stamp: the stamp stays, since a later NTP
 *   reading measures it correctly, and this start counts. After
 *   kPluginPromptMaxUnmeasuredStarts of them the prompt opens, so a stamp from
 *   a clock that was wrong cannot lock it out.
 *
 * @param new_start false for a re-check within one run of the app
 */
[[nodiscard]] PluginPromptSnoozeTurn decide_plugin_prompt_snooze(PluginPromptSnooze snooze,
                                                                 int64_t now_s, bool new_start);

/**
 * @brief The git ref holding the plugin of app version @p version
 *
 * A release version names its tag (1.2.0-beta.3 is v1.2.0-beta.3; build
 * metadata after '+' is dropped). Anything else, such as a "dev" build, is main.
 */
std::string plugin_release_ref(std::string_view version);

/**
 * @brief The shell one-liner that installs the plugin of git ref @p ref
 *
 * A release fetches remote-install.sh from the release CDN, which installs
 * that release's plugin tarball (or, for a release the CDN has pruned, runs
 * the release's own copy from GitHub). main fetches main's remote-install.sh
 * from GitHub. Either way the wrapper is pinned to @p ref.
 */
std::string plugin_remote_install_command(std::string_view ref);

/**
 * @brief When a plugin action that must not compete with a print may go
 *
 * The boot-time install prompt and a Moonraker restart for the plugin both
 * follow this step.
 */
enum class PluginTurnStep {
    Stop,          ///< nothing is wanted
    WaitForJob,    ///< a job holds the machine; ask again when it lets go
    WaitForScreen, ///< a modal or the print status overlay is up; ask again shortly
    Go,            ///< act now
};

/// What is on screen that a plugin action waits behind.
struct PluginScreenState {
    bool modal_up = false;          ///< a modal is on screen
    bool print_status_open = false; ///< the print status overlay is in the navigation stack
};

/**
 * @brief Decide a plugin action's next step
 *
 * The action never competes with a print: not while a job holds the machine,
 * and not over what follows one. A job that has just let go hands the screen to
 * its completion flow, which may not have put its modal up yet, so the first
 * check after a wait for the job always waits for the screen once more.
 *
 * @param wanted there is something to do (for the prompt: the plugin is absent)
 * @param job_holds job_holds_machine() of the current print lifecycle
 * @param waited_for_job the previous step was WaitForJob
 * @param screen what is on screen now
 */
constexpr PluginTurnStep decide_plugin_turn(bool wanted, bool job_holds, bool waited_for_job,
                                            PluginScreenState screen) {
    if (!wanted) {
        return PluginTurnStep::Stop;
    }
    if (job_holds) {
        return PluginTurnStep::WaitForJob;
    }
    if (waited_for_job || screen.modal_up || screen.print_status_open) {
        return PluginTurnStep::WaitForScreen;
    }
    return PluginTurnStep::Go;
}

/**
 * @brief What `install.sh --relink` found and did
 */
enum class PluginLinkCheck {
    Current,  ///< Moonraker's link already names the plugin beside this app
    Relinked, ///< the link was re-pointed at the plugin beside this app
    NotOurs,  ///< no installed plugin to repair: no link, a regular file, no [helix_print]
    Failed,   ///< the script failed, timed out or could not run
};

/**
 * @brief Run `install.sh --relink-owner` at @p script_path and read its outcome
 *
 * The owner form also takes over a live link into another HelixScreen install
 * (one a migration to a new install root left behind), which a hand-run
 * `--relink` leaves alone. The app runs it only where no service definition
 * names another install (HelixPluginInstaller::service_claim()).
 * Blocks while the script runs, up to @p timeout_seconds. Touches no
 * installer state, so any thread may call it. An empty path is Failed.
 */
PluginLinkCheck relink_plugin(const std::string& script_path, int timeout_seconds);

/**
 * @brief What `install.sh --restart-moonraker` did
 */
enum class PluginRestartOutcome {
    Restarted,    ///< Moonraker restarted and runs the plugin this app ships
    NeedsManual,  ///< Moonraker restarted but still runs the old plugin, or loaded none
    NoService,    ///< Moonraker cannot restart its own service, so only a reboot reloads it
    Refused,      ///< Moonraker refused the restart; nothing restarted
    HeldForPrint, ///< a print is printing or paused
    JobUnknown,   ///< the print state could not be read, so nothing restarted
    NotAnswering, ///< Moonraker does not answer, before the restart or after it
    TimedOut,     ///< the script outlived its timeout and was stopped
    Failed,       ///< the script failed or could not run
};

/**
 * @brief Whether a restart with @p outcome counts as done for the plugin it was for
 *
 * Only a restart that happened counts: one that finished, and one that left
 * the old plugin running when @p plugin_was_loaded and a new Moonraker process
 * ran it (@p process_after differs from @p process_before, from
 * moonraker_process_identity()), since asking again for the same versions
 * would only restart Moonraker for nothing. One that kept the process, as an
 * in-place restart or a service restart Moonraker accepted and never carried
 * out does, never ran the new file at all, and is tried again. With neither
 * process known, the script's word that Moonraker restarted is taken. With no
 * plugin loaded, one that did not load it is tried again, as the next start
 * may find what kept it out repaired. The next app start repeats any other: a
 * refusal, a Moonraker that cannot restart its own service (whose reboot
 * advice then comes again until a reboot loads the plugin), a print hold, an
 * unreadable print state, a Moonraker that did not answer.
 */
bool plugin_restart_finished(PluginRestartOutcome outcome, bool plugin_was_loaded,
                             const std::string& process_before, const std::string& process_after);

/**
 * @brief Which Moonraker process runs on this host: each one's pid and start
 *        time, under the boot id; empty when none can be read
 *
 * A new Moonraker process changes it. Moonraker's in-place restart
 * (POST /server/restart), which keeps the process and the plugin module it
 * imported, does not. Reads @p proc_root, a directory shaped like /proc.
 */
std::string moonraker_process_identity(const std::string& proc_root = "/proc");

/**
 * @brief Run `install.sh --restart-moonraker` at @p script_path and read its outcome
 *
 * The script asks Moonraker over HTTP to restart its own service, so a
 * helix_print.py it already loaded is read again, and checks the version the
 * plugin then reports. It asks Moonraker for the print state right before
 * the restart and holds it off for a print (HeldForPrint). Blocks while
 * Moonraker restarts, up to @p timeout_seconds. Touches no installer state,
 * so any thread may call it. An empty path is Failed.
 */
PluginRestartOutcome restart_moonraker_for_plugin(const std::string& script_path,
                                                  int timeout_seconds);

/**
 * @brief The version in a helix_print.py's `PLUGIN_VERSION = "x"` line, or empty
 */
std::string parse_plugin_version(std::string_view helix_print_py);

/**
 * @brief What the startup check of the installed plugin does next
 */
enum class PluginSelfHealStep {
    Nothing,    ///< nothing to repair, or nothing this app may repair
    ReportOnly, ///< another plugin version runs where this app cannot repair it: log it, change
                ///< nothing
    RestartNow, ///< Moonraker must restart to load the plugin this app ships
    WaitForJob, ///< as RestartNow, once no job holds the machine
    GiveUp,     ///< a restart for this same version pair or link already failed: warn only
    KeepNewer,  ///< the running plugin is newer than the one this app ships: leave it alone
};

/**
 * @brief What the startup check keeps in the config from one app start to the next
 */
struct PluginSelfHealMemory {
    /// The (bundled, reported) version pair a restart was requested for; empty when none.
    std::string restarted_for_bundled;
    std::string restarted_for_reported;
    /// The plugin file a re-pointed link was restarted for; empty when none.
    std::string relinked_for;
    /// The Moonraker process (moonraker_process_identity()) that still ran the old
    /// plugin after the restart for the version pair; empty when unknown.
    std::string restarted_moonraker;

    bool operator==(const PluginSelfHealMemory& o) const {
        return restarted_for_bundled == o.restarted_for_bundled &&
               restarted_for_reported == o.restarted_for_reported &&
               relinked_for == o.relinked_for && restarted_moonraker == o.restarted_moonraker;
    }
};

/**
 * @brief The facts the startup check of the installed plugin decides on
 */
struct PluginSelfHealFacts {
    bool local = false;                              ///< Moonraker runs on this host
    PluginLinkCheck link = PluginLinkCheck::NotOurs; ///< install.sh --relink's outcome (local only)
    std::string reported_version; ///< what the running plugin reports; empty when it did not answer
    std::string bundled_version;  ///< what this app ships; empty when unknown
    std::string plugin_file;      ///< the helix_print.py this app ships, which a relink names
    bool job_holds = false;       ///< job_holds_machine() of the current print lifecycle
    /// moonraker_process_identity() now (after a restart, once it ends); empty when
    /// unknown or remote
    std::string moonraker_process;
    PluginSelfHealMemory memory; ///< what earlier starts did
};

/**
 * @brief Whether the running plugin reports another version than this app
 *        ships; false when either is unknown
 *
 * Two versions that parse (helix::version::parse_version()) differ when their
 * precedence does, so `1.2.0+g0f1e2d3` matches `1.2.0`; any other pair is
 * compared as text.
 */
bool plugin_versions_differ(const PluginSelfHealFacts& facts);

/**
 * @brief Whether the running plugin's version ranks above the one this app ships
 *
 * Semantic Versioning precedence: `1.10.0` is newer than `1.9.0`, and
 * `1.4.1-beta.2` older than `1.4.1`. False when either version is empty or
 * does not parse, so an unreadable version never blocks a repair.
 */
bool plugin_running_newer(const std::string& reported_version, const std::string& bundled_version);

/**
 * @brief Decide what the startup check does about the installed plugin
 *
 * A running plugin newer than the one this app ships (plugin_running_newer())
 * is kept whatever else holds (KeepNewer): restarting Moonraker onto this
 * app's plugin would downgrade it, and a remote one is not reported as a
 * mismatch to fix either.
 *
 * Only a plugin the user installed is repaired, never one installed here, and
 * only on this host: a remote Moonraker's plugin, or a local one with no link
 * of ours, is the user's to update with the command the install modal shows,
 * so a version mismatch there is only reported. A re-pointed link, or a running plugin
 * whose version is not the one this app ships, takes a Moonraker restart to
 * load the right code, which never interrupts a job. A version mismatch an
 * earlier start already restarted for is not restarted for again while the
 * Moonraker process that ran the old plugin after that restart still runs: the
 * restart did not load it, and another would not either. A new pair, after
 * either side changes, gets one attempt, and so does a new Moonraker process. So does a re-pointed
 * link: a link re-pointed at the same file again, with no start finding it current in between, is
 * one install.sh cannot see as current, and restarting for it would restart Moonraker at every app
 * start.
 */
PluginSelfHealStep decide_plugin_self_heal(const PluginSelfHealFacts& facts);

/**
 * @brief What the startup check keeps for the next start
 *
 * A restart that finished (@p restart_finished) records the version pair it
 * was for when the versions differ, with the Moonraker process that ran
 * afterwards (@p facts.moonraker_process), and the plugin file when it was
 * for a re-pointed link. One held off, failed or cut short by the app stopping
 * records nothing, so the next start gets its attempt. Versions that agree
 * clear the pair, and a link found current clears the file: a later mismatch
 * or relink is a new problem.
 */
PluginSelfHealMemory remember_plugin_self_heal(const PluginSelfHealFacts& facts,
                                               bool restart_finished);

/**
 * @brief Split install.sh output into log lines: color escapes removed,
 *        blank lines dropped.
 */
std::vector<std::string> script_output_lines(const std::string& output);

} // namespace helix
