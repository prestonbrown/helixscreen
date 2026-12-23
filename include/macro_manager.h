// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "i_moonraker_api.h"
#include "moonraker_error.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

/**
 * @file macro_manager.h
 * @brief HelixScreen helper macro detection and installation
 *
 * The HelixMacroManager handles detection and installation of HelixScreen-specific
 * Klipper macros that provide enhanced functionality for pre-print operations.
 *
 * ## Helix Macros
 *
 * HelixScreen provides optional helper macros that can be installed on the printer:
 *
 * | Macro | Purpose |
 * |-------|---------|
 * | HELIX_BED_MESH_IF_NEEDED | Conditional bed mesh based on mesh age |
 * | HELIX_CLEAN_NOZZLE | Standardized nozzle cleaning sequence |
 * | HELIX_START_PRINT | Unified start print with all pre-print options |
 *
 * ## Installation Process
 *
 * 1. Upload `helix_macros.cfg` to printer's config directory via Moonraker HTTP API
 * 2. Back up the original `printer.cfg` to a timestamped sibling
 * 3. Add `[include helix_macros.cfg]` to printer.cfg if not already present
 * 4. Restart Klipper to load the new macros (caller-owned — never during a print)
 * 5. Re-discover capabilities to confirm installation
 *
 * File staging and the Klipper restart are separate operations on purpose: the
 * restart must never fire while a print is active, so the caller re-checks
 * print activity between install_files()/update_files() and request_restart().
 *
 * ## Usage
 *
 * @code
 * HelixMacroManager manager(api, capabilities);
 *
 * // Check if installation is needed
 * if (manager.get_status() == MacroInstallStatus::NOT_INSTALLED) {
 *     // Prompt user to install
 *     manager.install_files(
 *         []() { spdlog::info("Macro files staged"); },
 *         [](const MoonrakerError& e) { spdlog::error("Install failed: {}", e.message); }
 *     );
 * }
 * @endcode
 *
 * @see PrinterDiscovery for macro detection
 * @see IMoonrakerAPI for file upload operations
 */

namespace helix {

class PrinterDiscovery;

/**
 * @brief Filename for the HelixScreen macros config file
 */
constexpr const char* kHelixMacrosFilename = "helix_macros.cfg";
/// MoonrakerError::method of an uninstall() refusal whose message is fit to show the user.
constexpr const char* kUninstallBlockedMethod = "helix_macros.uninstall";
/// The save_variables file HelixScreen points a [save_variables] section at
/// when the printer had none (HELIX_MATERIAL_OFFSET keeps its offsets there).
constexpr const char* kHelixVariablesFilename = "helix_variables.cfg";

/**
 * @brief Status of HelixScreen macro installation
 */
enum class MacroInstallStatus {
    NOT_INSTALLED, ///< No Helix macros detected
    INSTALLED,     ///< Current version installed
    OUTDATED,      ///< Older version installed, update available
    UNKNOWN        ///< Cannot determine (no objects list from the printer yet)
};

/**
 * @brief Result of installation attempt
 */
struct InstallResult {
    bool success = false;
    std::string message;
    bool restart_required = false; ///< True if Klipper restart is needed
};

/**
 * @brief Manages HelixScreen helper macro installation
 *
 * Provides functionality to:
 * - Detect if Helix macros are installed
 * - Install macros via Moonraker file upload
 * - Update outdated macro versions
 * - Trigger Klipper restart after installation
 */
class MacroManager {
  public:
    using SuccessCallback = std::function<void()>;
    using ErrorCallback = std::function<void(const MoonrakerError&)>;
    using StatusCallback = std::function<void(MacroInstallStatus)>;

    /**
     * @brief Construct MacroManager with API and hardware discovery references
     *
     * @param api IMoonrakerAPI for file operations
     * @param hardware PrinterDiscovery for macro detection
     */
    MacroManager(IMoonrakerAPI& api, const PrinterDiscovery& hardware);

    // Non-copyable, non-movable (holds references)
    MacroManager(const MacroManager&) = delete;
    MacroManager& operator=(const MacroManager&) = delete;
    MacroManager(MacroManager&&) = delete;
    MacroManager& operator=(MacroManager&&) = delete;
    ~MacroManager();

    // Status Queries

    /**
     * @brief Check if Helix macros are installed
     *
     * @return true if HELIX_START_PRINT or similar macro is detected
     */
    [[nodiscard]] bool is_installed() const;

    /**
     * @brief Get detailed installation status
     *
     * Checks for presence and version of Helix macros. UNKNOWN until the
     * printer has reported an objects list — before that, absence of the
     * macros means nothing.
     *
     * @return MacroInstallStatus indicating current state
     */
    [[nodiscard]] MacroInstallStatus get_status() const;

    /**
     * @brief Evaluate installation status from a discovery snapshot
     *
     * Same ladder as get_status(), usable without a MacroManager instance
     * (discovery folding in PrinterState calls this once per scan).
     *
     * @return UNKNOWN when the discovery consumed no objects list; otherwise
     *         NOT_INSTALLED / INSTALLED / OUTDATED from the version ladder.
     */
    [[nodiscard]] static MacroInstallStatus evaluate_status(const PrinterDiscovery& hardware);

    /// evaluate_status with the signal names recorded from sliced files given
    /// (signal_macros::recorded_signal_names() in the one-argument form).
    [[nodiscard]] static MacroInstallStatus
    evaluate_status(const PrinterDiscovery& hardware, const std::vector<std::string>& extra_names);

    /**
     * @brief Compare two dotted version strings numerically per component
     *
     * Lexicographic string compare misorders versions the moment a component
     * reaches two digits ("2.10.0" vs "2.9.0"), so the update gate must not
     * use it. Non-numeric components compare as 0.
     *
     * @return true when a < b
     */
    [[nodiscard]] static bool version_less(const std::string& a, const std::string& b);

    /**
     * @brief Get installed version string
     *
     * @return Version string if installed, empty string otherwise
     */
    [[nodiscard]] std::string get_installed_version() const;

    /**
     * @brief Check if an update is available
     *
     * Compares installed version against the local file version.
     *
     * @return true if installed version is older than local file
     */
    [[nodiscard]] bool update_available() const;

    // Installation Operations

    /**
     * @brief Stage the Helix macros for installation
     *
     * Performs the following steps:
     * 1. Upload helix_macros.cfg, and helix_skips.cfg when stages_skips()
     * 2. Back up the original printer.cfg to a timestamped sibling
     * 3. Modify printer.cfg to include both
     *
     * Does NOT restart Klipper: the macros load at whatever restart happens
     * next, and restarting is the caller's decision (never during a print).
     * Idempotent — an existing include line is left alone and no backup is
     * written for an unmodified printer.cfg.
     *
     * @param on_success Called when both files are in place
     * @param on_error Called if any step fails (printer.cfg is never
     *                 overwritten when its backup upload failed)
     */
    void install_files(SuccessCallback on_success, ErrorCallback on_error);

    /**
     * @brief Update Helix macros to latest version
     *
     * Overwrites helix_macros.cfg with the current version, keeping the
     * timelapse include when the installed file has one. When
     * stages_skips(), also writes helix_skips.cfg and adds its include if
     * missing; otherwise printer.cfg is not touched.
     * Does NOT restart Klipper — same rule as install_files().
     *
     * @param on_success Called when the new file is uploaded
     * @param on_error Called if the installed file cannot be read (a missing
     *                 one is fine) or the upload fails
     */
    void update_files(SuccessCallback on_success, ErrorCallback on_error);

    /**
     * @brief Make helix_macros.cfg load moonraker-timelapse's timelapse.cfg
     *
     * Adds timelapse_include_line(@p repo_dir) to the helix_macros.cfg on the
     * printer, which update_files() then keeps and uninstall() removes with the
     * file. The caller decides it is needed: Klipper has the helper macros
     * loaded, no TIMELAPSE_TAKE_FRAME, and @p repo_dir is the checkout's
     * absolute path on the Klipper host. Writes nothing when a timelapse include
     * is there already. Does NOT restart Klipper; the macros load at the next
     * restart.
     *
     * @param on_success Called when helix_macros.cfg carries the include
     * @param on_error Called when helix_macros.cfg could not be read or written
     */
    void include_timelapse_macros(const std::string& repo_dir, SuccessCallback on_success,
                                  ErrorCallback on_error);

    /**
     * @brief The include line for the macro file in the checkout at @p repo_dir
     *
     * The real file by absolute path, globbed so it matches nothing once the
     * checkout is gone: Klipper refuses to start on a plain include whose file
     * is missing and skips a glob that matches nothing. Never the config-root
     * timelapse.cfg, a symlink into the checkout that a glob still matches
     * after the checkout is deleted, and that Klipper then cannot open.
     */
    [[nodiscard]] static std::string timelapse_include_line(const std::string& repo_dir);

    /// The live timelapse include line in helix_macros.cfg @p content, or empty.
    [[nodiscard]] static std::string find_timelapse_include(const std::string& content);

    /// Whether helix_macros.cfg @p content has a timelapse include as a live line.
    [[nodiscard]] static bool has_timelapse_include(const std::string& content);

    /// The [save_variables] section helix_macros.cfg carries on a printer
    /// without one: kHelixVariablesFilename beside @p config_file (printer.info's
    /// absolute printer.cfg path). Empty when the path has no directory.
    [[nodiscard]] static std::string save_variables_block(const std::string& config_file);

    /// The [save_variables] section an installed helix_macros.cfg carries,
    /// normalized to save_variables_block()'s form; empty when it has none.
    [[nodiscard]] static std::string find_save_variables(const std::string& content);

    /// @p content with @p block appended under its comment; unchanged when
    /// @p block is empty.
    [[nodiscard]] static std::string with_save_variables(const std::string& content,
                                                         const std::string& block);

    /// @p content with @p line appended, unless it has a timelapse include already.
    [[nodiscard]] static std::string with_timelapse_include(const std::string& content,
                                                            const std::string& line);

    /**
     * @brief Request a Klipper restart to load staged macro files
     *
     * The caller owns the timing and must refuse to call this while a print
     * is active; this is a thin pass-through to the API's restart request.
     *
     * @param on_success Called when the restart request is accepted
     * @param on_error Called if the restart request fails
     */
    void request_restart(SuccessCallback on_success, ErrorCallback on_error);

    /**
     * @brief Whether install_files()/update_files() also stage helix_skips.cfg
     *
     * True when discovery found a leveling step the skip wrappers can wrap
     * (PrinterDiscovery::skip_wrappable()).
     */
    [[nodiscard]] bool stages_skips() const;

    /**
     * @brief Remove helix_skips.cfg and its include, leaving the helper macros
     *
     * The way back when Klipper will not start with the skip wrappers loaded.
     * Does not restart Klipper.
     */
    void remove_skips(SuccessCallback on_success, ErrorCallback on_error);

    /**
     * @brief Uninstall Helix macros from printer
     *
     * Removes both include lines from printer.cfg (backed up first), then deletes
     * helix_macros.cfg and helix_skips.cfg. A missing file counts as deleted. When
     * the macros are loaded but printer.cfg has no include of them, any other config
     * file that includes them stops the uninstall before anything changes; on_error
     * then carries method == kUninstallBlockedMethod and the line to remove.
     * Does NOT restart Klipper: the caller restarts it when no job holds the machine.
     *
     * @param on_success Called when uninstall completes
     * @param on_error Called if uninstall fails
     */
    void uninstall(SuccessCallback on_success, ErrorCallback on_error);

    // Macro Content

    /**
     * @brief Get the macro configuration file content
     *
     * Reads and returns the complete helix_macros.cfg content from disk.
     *
     * @return String containing complete cfg file content, or empty if not found
     */
    [[nodiscard]] static std::string get_macro_content();

    /**
     * @brief The helix_macros.cfg content to stage on this printer
     *
     * Every printer gets the pack with the hidden signal names. A printer that
     * had the visible names, calls one, or recorded one from a sliced file
     * (signal_macros::recorded_signal_names()) gets a forwarder for each
     * visible name (signal_macros::alias_block) after the pack.
     *
     * @param hardware Discovery snapshot with the printer's macro names
     * @return Complete cfg file content, or empty if the file is not found
     */
    [[nodiscard]] static std::string macro_content_for(const PrinterDiscovery& hardware);

    /// macro_content_for with the recorded signal names given.
    [[nodiscard]] static std::string macro_content_for(const PrinterDiscovery& hardware,
                                                       const std::vector<std::string>& extra_names);

    /**
     * @brief Get the version from the local macro file
     *
     * Parses the version from the file header (e.g., "# helix_macros v2.0.0").
     *
     * @return Version string (e.g., "2.0.0"), or empty if not found
     */
    [[nodiscard]] static std::string get_version();

    /**
     * @brief Get list of macro names that will be installed
     *
     * @return Vector of macro names (e.g., "HELIX_START_PRINT")
     */
    [[nodiscard]] static std::vector<std::string> get_macro_names();

    /**
     * @brief Every section name the bundled pack defines, for signal_macros::scan()
     *
     * The signal macros appear under both spellings, since an earlier pack
     * defined them without the underscore.
     *
     * @return Section names as configfile.settings keys them ("gcode_macro _helix_ready")
     */
    [[nodiscard]] static std::vector<std::string> pack_section_names();

  private:
    IMoonrakerAPI& api_;
    const PrinterDiscovery& hardware_;

    /// Async callback safety guard (prevents use-after-free)
    helix::AsyncLifetimeGuard lifetime_;

    /// Upload one file to the printer's config root.
    void upload_macro_file(const std::string& filename, const std::string& content,
                           SuccessCallback on_success, ErrorCallback on_error);

    /// update_files() once it knows whether to keep the timelapse include.
    /// @p timelapse_include is the installed file's include line to keep, or empty.
    /// @p installed_save_variables is the installed file's [save_variables]
    /// section to keep, or empty.
    void stage_update(const std::string& timelapse_include,
                      const std::string& installed_save_variables, SuccessCallback on_success,
                      ErrorCallback on_error);

    /// stage_update() once the content is built.
    void upload_update(const std::string& content, SuccessCallback on_success,
                       ErrorCallback on_error);

    /// The [save_variables] section the staged file carries: @p installed when
    /// the current file has one, nothing when the printer has its own, else a
    /// new one beside printer.cfg. @p then runs on the main thread.
    void resolve_save_variables(const std::string& installed,
                                std::function<void(const std::string&)> then);

    /// Upload helix_skips.cfg when stages_skips(); succeed at once otherwise.
    void upload_skips_file(SuccessCallback on_success, ErrorCallback on_error);

    /**
     * @brief Add the helix_macros.cfg include (and, with_skips, the
     *        helix_skips.cfg one) to printer.cfg in one edit, backing up the
     *        original first. Writes nothing when both are already there.
     */
    void add_include_to_config(bool with_skips, SuccessCallback on_success, ErrorCallback on_error);

    /// Back up @p original as printer.cfg.helixbak-<time>, then write @p modified over
    /// printer.cfg. A failed backup writes nothing.
    void write_printer_cfg_with_backup(const std::string& original, const std::string& modified,
                                       SuccessCallback on_success, ErrorCallback on_error);

    /// Remove these include lines from printer.cfg in one edit, backed up first. With
    /// @p check_other_files, printer.cfg having none while the macros are loaded sends
    /// the search on to the other config files (find_includes_elsewhere).
    void remove_include_from_config(std::vector<std::string> filenames, bool check_other_files,
                                    SuccessCallback on_success, ErrorCallback on_error);

    /// Succeeds when no config file other than printer.cfg has a live include of
    /// @p filenames; otherwise (or when that cannot be told) fails with an
    /// uninstall_blocked() error naming the line to remove.
    void find_includes_elsewhere(std::vector<std::string> filenames, SuccessCallback on_clear,
                                 ErrorCallback on_error);
    void scan_for_include(std::vector<std::string> filenames, std::vector<std::string> candidates,
                          size_t index, SuccessCallback on_clear, ErrorCallback on_error);

    /// Delete a file from the config root; a missing file counts as deleted.
    void delete_macro_file(const std::string& filename, SuccessCallback on_success,
                           ErrorCallback on_error);
};

} // namespace helix
