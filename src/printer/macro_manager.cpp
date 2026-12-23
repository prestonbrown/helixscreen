// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_manager.h"

#include "core/data_root_resolver.h"
#include "core/text_io.h"
#include "helix_regex.h"
#include "json_utils.h"
#include "preprint_skip_wrappers.h"
#include "printer_discovery.h"
#include "signal_macro_names.h"
#include "sliced_signal_names.h"
#include "timelapse_local_installer.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <sstream>
#include <utility>

namespace helix {

// File Loading Helpers

namespace {

/**
 * @brief Load macro content from config file
 * @return File content, or empty string if not found
 *
 * Resolves via find_readable: writable config dir (user override), then
 * shipped seed under HELIX_DATA_DIR/assets/config/. Falls back to
 * /opt/helixscreen/config/ for legacy AD5M Klipper-mod installs.
 */
std::string load_macro_file() {
    const std::vector<std::string> paths = {
        helix::find_readable("helix_macros.cfg"),
        "/opt/helixscreen/config/helix_macros.cfg", // Legacy AD5M install
    };

    for (const auto& path : paths) {
        std::ifstream file(path);
        if (file) {
            std::stringstream buffer;
            buffer << file.rdbuf();
            spdlog::debug("[MacroManager] Loaded macro file from {}", path);
            return buffer.str();
        }
    }

    spdlog::warn("[MacroManager] Could not find helix_macros.cfg in any expected location");
    return "";
}

/**
 * @brief Parse version from file header comment
 * @param content File content
 * @return Version string (e.g., "2.0.0"), or empty if not found
 *
 * Looks for pattern: # helix_macros v<version>
 */
std::string parse_file_version(const std::string& content) {
    static const helix::Regex version_pattern(R"(#\s*helix_macros\s+v(\d+\.\d+\.\d+))");
    helix::RegexMatch match;
    if (helix::regex_search(content, match, version_pattern)) {
        return match[1].str();
    }
    return "";
}

/**
 * @brief Every [gcode_macro NAME] section name in file content, internal ones included
 * @param content File content
 */
std::vector<std::string> parse_section_macro_names(const std::string& content) {
    std::vector<std::string> names;
    // Anchored to line start: a real Klipper section header always starts in
    // column 0, so this does not also match one quoted inside a comment.
    static const helix::Regex macro_pattern(R"(^\[gcode_macro\s+(\w+)\])");

    std::istringstream stream(content);
    std::string line;
    while (std::getline(stream, line)) {
        helix::RegexMatch match;
        if (helix::regex_search(line, match, macro_pattern)) {
            names.push_back(match[1].str());
        }
    }
    return names;
}

/**
 * @brief Parse the macro names people run themselves from file content
 * @param content File content
 * @return Names without a leading underscore
 */
std::vector<std::string> parse_macro_names(const std::string& content) {
    std::vector<std::string> names = parse_section_macro_names(content);
    names.erase(std::remove_if(names.begin(), names.end(),
                               [](const std::string& n) { return n.empty() || n[0] == '_'; }),
                names.end());
    return names;
}

/**
 * @brief Append the forwarder block after the pack
 *
 * The forwarders come last so the pack's own sections stay byte-identical to
 * the bundled file; a separating comment marks where they start.
 */
std::string with_alias_block(std::string content, const std::string& block) {
    if (block.empty()) {
        return content;
    }
    if (content.back() != '\n') {
        content += '\n';
    }
    content += "\n# Forwarders that keep the signal names without the leading underscore\n"
               "# callable. HelixScreen writes them; a macro update rewrites the list.\n\n";
    content += block;
    return content;
}

/**
 * @brief Infer the installed pack version from which rung macros exist
 * @param hardware Discovery snapshot with the printer's macro names
 *
 * The installed pack exposes no queryable version, so infer it from which
 * macros exist - each rung is the newest macro whose presence brackets the
 * install. Adding a macro to the pack means adding a rung here (and a
 * matching version bump in helix_macros.cfg).
 */
std::optional<std::string> parse_installed_version(const PrinterDiscovery& hardware) {
    if (hardware.has_macro("_HELIX_MATERIAL_PA_LANE")) {
        return "2.5.0";
    }

    if (hardware.has_macro("_HELIX_MATERIAL_PA")) {
        return "2.4.0";
    }

    // has_helix_macro() only sees names starting HELIX_.
    if (hardware.has_helix_macro("HELIX_MATERIAL_OFFSET")) {
        return "2.3.0";
    }

    if (hardware.has_macro("_HELIX_PLAN")) {
        return "2.2.0";
    }

    if (hardware.has_helix_macro("HELIX_UNLOAD_FILAMENT")) {
        return "2.1.0";
    }

    if (hardware.has_helix_macro("HELIX_READY")) {
        return "2.0.0";
    }

    // Check for legacy v1.x macros
    if (hardware.has_helix_macro("HELIX_START_PRINT")) {
        return "1.0.0";
    }

    return std::nullopt;
}

/**
 * @brief Timestamped sibling name for a printer.cfg backup
 *
 * The upload overwrites printer.cfg wholesale, so the pre-edit content must
 * be recoverable from the printer itself; a timestamp keeps every install's
 * backup distinct.
 */
std::string printer_cfg_backup_name() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    char stamp[24] = {};
    std::tm tm_buf{};
    localtime_r(&now, &tm_buf);
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm_buf);
    return std::string("printer.cfg.helixbak-") + stamp;
}

std::string include_line(const std::string& filename) {
    return "[include " + filename + "]";
}

/// printer.cfg with the include placed after its last [include] line, or at
/// the very top when it has none.
std::string with_include_after_last(const std::string& content, const std::string& filename) {
    std::istringstream input(content);
    std::string line;
    size_t last_include_end = 0;
    size_t current_pos = 0;
    while (std::getline(input, line)) {
        current_pos += line.length() + 1; // +1 for newline
        std::string lower_line = helix::text_io::to_lower(line);
        if (lower_line.find("[include ") == 0 || lower_line.find("[include\t") == 0) {
            last_include_end = current_pos;
        }
    }
    if (last_include_end > 0) {
        return content.substr(0, last_include_end) + include_line(filename) + "\n" +
               content.substr(last_include_end);
    }
    return include_line(filename) + "\n" + content;
}

/// The path a live `[include ...]` line names, read as Klipper reads it: a
/// trailing " #" or " ;" comment cut, whitespace trimmed, a leading "./"
/// dropped. Empty for a comment, a blank line or any other line.
std::string include_target(std::string_view raw) {
    std::string line(raw);
    for (size_t i = 1; i < line.size(); ++i) {
        if ((line[i] == '#' || line[i] == ';') && (line[i - 1] == ' ' || line[i - 1] == '\t')) {
            line.resize(i);
            break;
        }
    }
    const std::string_view t = helix::text_io::trim(line);
    constexpr std::string_view kOpen = "[include";
    if (t.size() < kOpen.size() + 2 || t.back() != ']' ||
        helix::text_io::to_lower(std::string(t.substr(0, kOpen.size()))) != kOpen ||
        (t[kOpen.size()] != ' ' && t[kOpen.size()] != '\t')) {
        return {};
    }
    std::string path(helix::text_io::trim(t.substr(kOpen.size(), t.size() - kOpen.size() - 1)));
    while (path.rfind("./", 0) == 0) {
        path.erase(0, 2);
    }
    return path;
}

/// Whether @p content has a live include of exactly this config-root file;
/// a commented-out one does not count.
bool has_include(const std::string& content, const std::string& filename) {
    std::istringstream input(content);
    std::string line;
    while (std::getline(input, line)) {
        if (include_target(line) == filename) {
            return true;
        }
    }
    return false;
}

/// The first live include in @p content that names one of @p files, as its
/// own path or the last part of a longer one (another file's include is
/// relative to that file's folder). Empty when there is none.
std::string include_of_any(const std::string& content, const std::vector<std::string>& files) {
    std::istringstream input(content);
    std::string line;
    while (std::getline(input, line)) {
        const std::string target = include_target(line);
        for (const auto& f : files) {
            if (!target.empty() &&
                (target == f || (target.size() > f.size() &&
                                 target.compare(target.size() - f.size(), f.size(), f) == 0 &&
                                 target[target.size() - f.size() - 1] == '/'))) {
                return std::string(helix::text_io::trim(line));
            }
        }
    }
    return {};
}

/// printer.cfg with both includes the install needs. The skip wrappers go on
/// the very first line: Klipper merges same-named macro sections with the later
/// one winning, so every user macro must load after ours.
std::string with_includes(const std::string& content, bool with_skips) {
    std::string out = content;
    if (!has_include(out, kHelixMacrosFilename)) {
        out = with_include_after_last(out, kHelixMacrosFilename);
    }
    if (with_skips && !has_include(out, skip_wrappers::FILENAME)) {
        out = include_line(skip_wrappers::FILENAME) + "\n" + out;
    }
    return out;
}

/// printer.cfg without the live include lines for these files, a trailing
/// comment on the line going with it. Other lines, commented-out includes
/// among them, are kept byte for byte.
std::string without_includes(const std::string& content, const std::vector<std::string>& files) {
    std::string out;
    size_t start = 0;
    while (start < content.size()) {
        size_t end = content.find('\n', start);
        end = end == std::string::npos ? content.size() : end + 1;
        const std::string_view line(content.data() + start, end - start);
        const std::string target = include_target(line);
        const bool drop =
            !target.empty() && std::find(files.begin(), files.end(), target) != files.end();
        if (!drop) {
            out.append(line);
        }
        start = end;
    }
    return out;
}

} // anonymous namespace

// MacroManager Implementation

MacroManager::MacroManager(IMoonrakerAPI& api, const PrinterDiscovery& hardware)
    : api_(api), hardware_(hardware) {}

MacroManager::~MacroManager() = default;

bool MacroManager::is_installed() const {
    return hardware_.has_helix_macros();
}

MacroInstallStatus MacroManager::get_status() const {
    return evaluate_status(hardware_);
}

MacroInstallStatus MacroManager::evaluate_status(const PrinterDiscovery& hardware) {
    return evaluate_status(hardware, signal_macros::recorded_signal_names());
}

MacroInstallStatus MacroManager::evaluate_status(const PrinterDiscovery& hardware,
                                                 const std::vector<std::string>& extra_names) {
    // No objects list consumed yet: the printer has not told us anything,
    // and "no helix macros found" in that vacuum would be a claim, not an
    // observation.
    if (!hardware.objects_reported()) {
        return MacroInstallStatus::UNKNOWN;
    }

    if (!hardware.has_helix_macros()) {
        return MacroInstallStatus::NOT_INSTALLED;
    }

    auto installed_version = parse_installed_version(hardware);
    if (!installed_version) {
        // Has macros but can't determine version - assume installed
        return MacroInstallStatus::INSTALLED;
    }

    std::string local_version = get_version();
    if (local_version.empty()) {
        // Can't read local file - assume installed
        return MacroInstallStatus::INSTALLED;
    }

    if (version_less(*installed_version, local_version)) {
        return MacroInstallStatus::OUTDATED;
    }

    // A step the skip wrappers could wrap but the loaded file does not: the
    // file or its include is missing, or the printer has a leveling section the
    // file lacks. Updating stages it.
    const auto& active = hardware.skip_active();
    for (auto op : hardware.skip_wrappable()) {
        if (std::find(active.begin(), active.end(), op) == active.end()) {
            return MacroInstallStatus::OUTDATED;
        }
    }

    // The loaded signal names differ from what an update would stage: the old
    // visible pack, a called or recorded name with no definition, or a forwarder
    // nothing needs.
    const auto& scan = hardware.signal_macro_scan();
    if (scan && signal_macros::drift(*scan, extra_names, signal_macros::retired_signal_names()) !=
                    signal_macros::SignalNameDrift::None) {
        return MacroInstallStatus::OUTDATED;
    }

    return MacroInstallStatus::INSTALLED;
}

bool MacroManager::version_less(const std::string& a, const std::string& b) {
    auto next_component = [](const std::string& v, size_t& pos) {
        if (pos == std::string::npos) {
            return 0L;
        }
        size_t end = v.find('.', pos);
        std::string part = v.substr(pos, end == std::string::npos ? end : end - pos);
        pos = end == std::string::npos ? end : end + 1;
        // Non-numeric components fall back to 0 rather than aborting the parse
        long value = 0;
        try {
            value = std::stol(part);
        } catch (const std::exception&) {
        }
        return value;
    };

    size_t pa = 0, pb = 0;
    while (pa != std::string::npos || pb != std::string::npos) {
        long ca = next_component(a, pa);
        long cb = next_component(b, pb);
        if (ca != cb) {
            return ca < cb;
        }
    }
    return false;
}

std::string MacroManager::get_installed_version() const {
    auto version = parse_installed_version(hardware_);
    return version.value_or("");
}

bool MacroManager::update_available() const {
    return get_status() == MacroInstallStatus::OUTDATED;
}

void MacroManager::install_files(SuccessCallback on_success, ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Staging macro files...");

    // upload_macro_file() lands both callbacks on the main thread, so this
    // continuation runs there. Every chain that follows hops its own terminal
    // callbacks to main too (see the queue pin test), because the caller's
    // continuation touches LVGL-adjacent state.
    resolve_save_variables({}, [this, on_success, on_error](const std::string& save_vars) {
        upload_macro_file(
            kHelixMacrosFilename, with_save_variables(macro_content_for(hardware_), save_vars),
            [this, on_success, on_error]() {
                upload_skips_file(
                    [this, on_success, on_error]() {
                        spdlog::info(
                            "[HelixMacroManager] Macro files uploaded, adding includes...");
                        add_include_to_config(stages_skips(), on_success, on_error);
                    },
                    on_error);
            },
            on_error);
    });
}

void MacroManager::update_files(SuccessCallback on_success, ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Staging macro update...");

    // The installed file decides whether the regenerated one keeps the
    // timelapse include; a regeneration that dropped it would silently stop
    // timelapse frames.
    auto token = lifetime_.token();
    api_.transfers().download_file(
        "config", kHelixMacrosFilename,
        [this, token, on_success, on_error](const std::string& installed) {
            token.defer("MacroManager::update_stage",
                        [this, keep = find_timelapse_include(installed),
                         save_vars = find_save_variables(installed), on_success,
                         on_error]() { stage_update(keep, save_vars, on_success, on_error); });
        },
        lifetime_.bg_cb("MacroManager::update_read_failed",
                        [this, on_success, on_error](const MoonrakerError& err) {
                            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND) {
                                stage_update({}, {}, on_success, on_error);
                                return;
                            }
                            spdlog::error("[HelixMacroManager] Failed to read the installed {}: {}",
                                          kHelixMacrosFilename, err.message);
                            if (on_error) {
                                on_error(err);
                            }
                        }));
}

void MacroManager::stage_update(const std::string& timelapse_include,
                                const std::string& installed_save_variables,
                                SuccessCallback on_success, ErrorCallback on_error) {
    resolve_save_variables(installed_save_variables, [this, timelapse_include, on_success,
                                                      on_error](const std::string& save_vars) {
        std::string content = with_save_variables(macro_content_for(hardware_), save_vars);
        if (!timelapse_include.empty()) {
            content = with_timelapse_include(content, timelapse_include);
        }
        upload_update(content, on_success, on_error);
    });
}

void MacroManager::upload_update(const std::string& content, SuccessCallback on_success,
                                 ErrorCallback on_error) {
    upload_macro_file(
        kHelixMacrosFilename, content,
        [this, on_success, on_error]() {
            if (!stages_skips()) {
                if (on_success) {
                    on_success();
                }
                return;
            }
            // printer.cfg may still lack the helix_skips.cfg include.
            upload_skips_file([this, on_success,
                               on_error]() { add_include_to_config(true, on_success, on_error); },
                              on_error);
        },
        on_error);
}

void MacroManager::include_timelapse_macros(const std::string& repo_dir, SuccessCallback on_success,
                                            ErrorCallback on_error) {
    const std::string line = timelapse_include_line(repo_dir);
    spdlog::info("[HelixMacroManager] Adding {} to {}", line, kHelixMacrosFilename);

    auto token = lifetime_.token();
    api_.transfers().download_file(
        "config", kHelixMacrosFilename,
        [this, token, line, on_success, on_error](const std::string& content) {
            if (has_timelapse_include(content)) {
                spdlog::info("[HelixMacroManager] {} already includes the timelapse macros",
                             kHelixMacrosFilename);
                token.defer("MacroManager::timelapse_include_present", [on_success]() {
                    if (on_success) {
                        on_success();
                    }
                });
                return;
            }
            token.defer(
                "MacroManager::timelapse_include_upload",
                [this, on_success, on_error, updated = with_timelapse_include(content, line)]() {
                    upload_macro_file(kHelixMacrosFilename, updated, on_success, on_error);
                });
        },
        lifetime_.bg_cb("MacroManager::timelapse_include_read_failed",
                        [on_error](const MoonrakerError& err) {
                            spdlog::warn("[HelixMacroManager] Could not read {}: {}",
                                         kHelixMacrosFilename, err.message);
                            if (on_error) {
                                on_error(err);
                            }
                        }));
}

std::string MacroManager::timelapse_include_line(const std::string& repo_dir) {
    std::string file = repo_dir + "/" + kTimelapseMacroFile;
    // The last character as a one-letter class: a glob matching only this file.
    file.insert(file.size() - 1, "[");
    file += "]";
    return "[include " + file + "]";
}

std::string MacroManager::find_timelapse_include(const std::string& content) {
    static const std::string suffix = std::string("/") + kTimelapseMacroFile;
    // timelapse.cfg globbed as timelapse.cf[g], as timelapse_include_line() writes it.
    const std::string globbed_suffix = suffix.substr(0, suffix.size() - 1) + "[g]]";
    std::istringstream input(content);
    std::string line;
    while (std::getline(input, line)) {
        const std::string_view t = helix::text_io::trim(line);
        if (t.rfind("[include /", 0) == 0 && t.size() > globbed_suffix.size() &&
            t.compare(t.size() - globbed_suffix.size(), globbed_suffix.size(), globbed_suffix) ==
                0) {
            return std::string(t);
        }
    }
    return {};
}

bool MacroManager::has_timelapse_include(const std::string& content) {
    return !find_timelapse_include(content).empty();
}

std::string MacroManager::with_timelapse_include(const std::string& content,
                                                 const std::string& line) {
    if (has_timelapse_include(content)) {
        return content;
    }
    std::string out = content;
    if (!out.empty() && out.back() != '\n') {
        out += '\n';
    }
    out += "\n# moonraker-timelapse's macros, added by the HelixScreen timelapse setup\n";
    out += line;
    out += '\n';
    return out;
}

std::string MacroManager::save_variables_block(const std::string& config_file) {
    const size_t slash = config_file.rfind('/');
    if (slash == std::string::npos || slash == 0) {
        return {};
    }
    return "[save_variables]\nfilename: " + config_file.substr(0, slash + 1) +
           kHelixVariablesFilename + "\n";
}

std::string MacroManager::find_save_variables(const std::string& content) {
    std::istringstream input(content);
    std::string line;
    bool in_section = false;
    while (std::getline(input, line)) {
        const std::string_view t = helix::text_io::trim(line);
        if (!line.empty() && line[0] == '[') {
            in_section = helix::text_io::to_lower(t) == "[save_variables]";
            continue;
        }
        if (in_section && helix::text_io::to_lower(t).rfind("filename", 0) == 0) {
            const size_t sep = t.find_first_of(":=");
            if (sep != std::string_view::npos) {
                const std::string_view path = helix::text_io::trim(t.substr(sep + 1));
                if (!path.empty()) {
                    return "[save_variables]\nfilename: " + std::string(path) + "\n";
                }
            }
        }
    }
    return {};
}

std::string MacroManager::with_save_variables(const std::string& content,
                                              const std::string& block) {
    if (block.empty() || content.empty()) {
        return content;
    }
    std::string out = content;
    if (out.back() != '\n') {
        out += '\n';
    }
    out += "\n# Per-material Z offsets and pressure advance (HELIX_MATERIAL_OFFSET) are kept\n"
           "# here. HelixScreen adds this section only to a printer that had no\n"
           "# [save_variables] of its own.\n";
    out += block;
    return out;
}

void MacroManager::resolve_save_variables(const std::string& installed,
                                          std::function<void(const std::string&)> then) {
    // The section this file already carries is ours, and dropping it would
    // strand the offsets stored through it.
    if (!installed.empty() || hardware_.has_save_variables()) {
        then(installed);
        return;
    }
    // Klipper's save_variables takes an absolute path and the config directory
    // is wherever this printer keeps printer.cfg.
    api_.get_client().send_jsonrpc(
        "printer.info", json::object(),
        lifetime_.bg_cb("MacroManager::save_variables_path",
                        [then](const json& response) {
                            const json* result = helix::json_util::find_member(response, "result");
                            const std::string config_file =
                                result ? helix::json_util::safe_string(*result, "config_file", "")
                                       : std::string();
                            const std::string block = save_variables_block(config_file);
                            if (block.empty()) {
                                spdlog::warn("[HelixMacroManager] printer.info names no config "
                                             "file; [save_variables] not added");
                            }
                            then(block);
                        }),
        lifetime_.bg_cb("MacroManager::save_variables_path_failed",
                        [then](const MoonrakerError& err) {
                            spdlog::warn("[HelixMacroManager] printer.info failed ({}); "
                                         "[save_variables] not added",
                                         err.message);
                            then({});
                        }));
}

bool MacroManager::stages_skips() const {
    return !hardware_.skip_wrappable().empty();
}

void MacroManager::request_restart(SuccessCallback on_success, ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Requesting Klipper restart...");

    // printer.restart completes on the WebSocket loop; the caller's
    // continuation touches LVGL-adjacent state, so hop it to main.
    api_.restart_klipper(
        lifetime_.bg_cb("MacroManager::restart_done",
                        [on_success]() {
                            spdlog::info("[HelixMacroManager] Klipper restart initiated");
                            if (on_success) {
                                on_success();
                            }
                        }),
        lifetime_.bg_cb("MacroManager::restart_failed", [on_error](const MoonrakerError& err) {
            spdlog::error("[HelixMacroManager] Klipper restart "
                          "request failed: {}",
                          err.message);
            if (on_error) {
                on_error(err);
            }
        }));
}

void MacroManager::uninstall(SuccessCallback on_success, ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Starting macro uninstall...");

    auto token = lifetime_.token();

    // Includes first, files after: a printer.cfg that still names a deleted
    // file stops Klipper from starting, while leftover files are harmless, so
    // a retry after a partial run finishes the job. Restarting Klipper is the
    // caller's call: it knows whether a print is running.
    remove_include_from_config(
        {kHelixMacrosFilename, skip_wrappers::FILENAME}, true,
        [this, token, on_success, on_error]() {
            token.defer("MacroManager::uninstall_delete", [this, on_success, on_error]() {
                delete_macro_file(
                    kHelixMacrosFilename,
                    [this, on_success, on_error]() {
                        delete_macro_file(skip_wrappers::FILENAME, on_success, on_error);
                    },
                    on_error);
            });
        },
        on_error);
}

void MacroManager::remove_skips(SuccessCallback on_success, ErrorCallback on_error) {
    spdlog::warn("[HelixMacroManager] Removing {} and its include", skip_wrappers::FILENAME);

    auto token = lifetime_.token();
    remove_include_from_config(
        {skip_wrappers::FILENAME}, false,
        [this, token, on_success, on_error]() {
            token.defer("MacroManager::remove_skips_delete", [this, on_success, on_error]() {
                delete_macro_file(skip_wrappers::FILENAME, on_success, on_error);
            });
        },
        on_error);
}

std::string MacroManager::get_macro_content() {
    return load_macro_file();
}

std::string MacroManager::macro_content_for(const PrinterDiscovery& hardware) {
    return macro_content_for(hardware, signal_macros::recorded_signal_names());
}

std::string MacroManager::macro_content_for(const PrinterDiscovery& hardware,
                                            const std::vector<std::string>& extra_names) {
    std::string content = get_macro_content();
    if (content.empty()) {
        return content;
    }
    if (!hardware.signal_macro_scan() && !hardware.has_helix_macro("HELIX_READY") &&
        extra_names.empty()) {
        return content;
    }
    const auto& scan = hardware.signal_macro_scan();
    if (scan) {
        return with_alias_block(std::move(content),
                                signal_macros::alias_block(signal_macros::names_to_alias(
                                    *scan, extra_names, signal_macros::retired_signal_names())));
    }
    std::vector<std::string> all(signal_macros::kVisibleNames.begin(),
                                 signal_macros::kVisibleNames.end());
    return with_alias_block(std::move(content), signal_macros::alias_block(all));
}

std::string MacroManager::get_version() {
    std::string content = load_macro_file();
    return parse_file_version(content);
}

std::vector<std::string> MacroManager::pack_section_names() {
    std::vector<std::string> sections;
    for (const auto& name : parse_section_macro_names(load_macro_file())) {
        sections.push_back("gcode_macro " + text_io::to_lower(name));
    }
    for (auto visible : signal_macros::kVisibleNames) {
        const std::string name(visible);
        for (const auto& spelling : {name, signal_macros::hidden_name(name)}) {
            std::string key = "gcode_macro " + text_io::to_lower(spelling);
            if (std::find(sections.begin(), sections.end(), key) == sections.end()) {
                sections.push_back(std::move(key));
            }
        }
    }
    return sections;
}

std::vector<std::string> MacroManager::get_macro_names() {
    std::string content = load_macro_file();
    if (content.empty()) {
        return {};
    }
    return parse_macro_names(content);
}

// Private Implementation

void MacroManager::upload_macro_file(const std::string& filename, const std::string& content,
                                     SuccessCallback on_success, ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Uploading {} ({} bytes) to printer config directory",
                 filename, content.size());

    // Upload to config root (not gcodes)
    // The path is "" because we upload directly to the config directory.
    // Completion arrives on the HttpExecutor lane; every continuation in the
    // install/update chains touches api_ state or LVGL-adjacent subjects, so
    // both callbacks hop to the main thread here.
    api_.transfers().upload_file_with_name(
        "config", "", filename, content,
        lifetime_.bg_cb("MacroManager::upload_done",
                        [on_success, filename]() {
                            spdlog::info("[HelixMacroManager] Successfully uploaded {}", filename);
                            if (on_success) {
                                on_success();
                            }
                        }),
        lifetime_.bg_cb(
            "MacroManager::upload_failed", [on_error, filename](const MoonrakerError& err) {
                spdlog::error("[HelixMacroManager] Failed to upload {}: {}", filename, err.message);
                if (on_error) {
                    on_error(err);
                }
            }));
}

void MacroManager::upload_skips_file(SuccessCallback on_success, ErrorCallback on_error) {
    if (!stages_skips()) {
        if (on_success) {
            on_success();
        }
        return;
    }
    upload_macro_file(skip_wrappers::FILENAME, skip_wrappers::generate(hardware_.skip_wrappable()),
                      on_success, on_error);
}

void MacroManager::add_include_to_config(bool with_skips, SuccessCallback on_success,
                                         ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Adding include lines to printer.cfg");

    auto token = lifetime_.token();

    api_.transfers().download_file(
        "config", "printer.cfg",
        // Download success — runs on HTTP bg thread.
        // L081 Mechanism C: do pure parsing/construction locally on BG, then defer
        // the api_-> kick-off to main thread.
        [this, token, with_skips, on_success, on_error](const std::string& content) {
            std::string modified_content = with_includes(content, with_skips);
            if (modified_content == content) {
                spdlog::info("[HelixMacroManager] Include lines already present in printer.cfg");
                token.defer("MacroManager::include_already_present", [on_success]() {
                    if (on_success) {
                        on_success();
                    }
                });
                return;
            }

            token.defer("MacroManager::add_include_upload",
                        [this, on_success, on_error, original_content = content,
                         modified_content = std::move(modified_content)]() {
                            write_printer_cfg_with_backup(original_content, modified_content,
                                                          on_success, on_error);
                        });
        },
        // Download error — fires on the HTTP lane; hop the caller's continuation.
        lifetime_.bg_cb("MacroManager::download_failed", [on_error](const MoonrakerError& err) {
            spdlog::error("[HelixMacroManager] Failed to download printer.cfg: {}", err.message);
            if (on_error) {
                on_error(err);
            }
        }));
}

void MacroManager::write_printer_cfg_with_backup(const std::string& original,
                                                 const std::string& modified,
                                                 SuccessCallback on_success,
                                                 ErrorCallback on_error) {
    // The upload overwrites printer.cfg wholesale, so the original goes to a
    // sibling first, and a failed backup means no overwrite. The backup's
    // completion fires on the HTTP lane; bg_cb hops the follow-up to main.
    const std::string backup_name = printer_cfg_backup_name();
    api_.transfers().upload_file_with_name(
        "config", "", backup_name, original,
        lifetime_.bg_cb(
            "MacroManager::backup_done",
            [this, on_success, on_error, backup_name, modified]() {
                spdlog::info("[HelixMacroManager] Backed up printer.cfg to {}", backup_name);
                api_.transfers().upload_file_with_name(
                    "config", "", "printer.cfg", modified,
                    lifetime_.bg_cb("MacroManager::printer_cfg_written",
                                    [on_success]() {
                                        spdlog::info("[HelixMacroManager] Wrote printer.cfg");
                                        if (on_success) {
                                            on_success();
                                        }
                                    }),
                    lifetime_.bg_cb("MacroManager::printer_cfg_write_failed",
                                    [on_error](const MoonrakerError& err) {
                                        spdlog::error("[HelixMacroManager] Failed to upload "
                                                      "modified printer.cfg: {}",
                                                      err.message);
                                        if (on_error) {
                                            on_error(err);
                                        }
                                    }));
            }),
        lifetime_.bg_cb("MacroManager::backup_failed",
                        [on_error, backup_name](const MoonrakerError& err) {
                            spdlog::error("[HelixMacroManager] Backup upload of {} failed - "
                                          "refusing to overwrite printer.cfg: {}",
                                          backup_name, err.message);
                            if (on_error) {
                                on_error(err);
                            }
                        }));
}

void MacroManager::remove_include_from_config(std::vector<std::string> filenames,
                                              bool check_other_files, SuccessCallback on_success,
                                              ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Removing include lines from printer.cfg");

    auto token = lifetime_.token();

    api_.transfers().download_file(
        "config", "printer.cfg",
        // Download success - runs on the HTTP bg thread: parse here, then hop
        // to main for everything that touches api_.
        [this, token, filenames, check_other_files, on_success,
         on_error](const std::string& content) {
            std::string modified_content = without_includes(content, filenames);
            if (modified_content == content) {
                spdlog::info("[HelixMacroManager] Include lines not found in printer.cfg");
                // Loaded macros with no include here come from another file; deleting
                // theirs would stop Klipper from starting.
                token.defer("MacroManager::include_not_found",
                            [this, filenames, check_other_files, on_success, on_error]() {
                                if (check_other_files && hardware_.has_helix_macros()) {
                                    find_includes_elsewhere(filenames, on_success, on_error);
                                } else if (on_success) {
                                    on_success();
                                }
                            });
                return;
            }
            token.defer("MacroManager::remove_include_upload",
                        [this, on_success, on_error, original = content,
                         modified = std::move(modified_content)]() {
                            write_printer_cfg_with_backup(original, modified, on_success, on_error);
                        });
        },
        // Download error - fires on the HTTP lane; hop the caller's continuation.
        lifetime_.bg_cb("MacroManager::remove_include_download_failed",
                        [on_error](const MoonrakerError& err) {
                            spdlog::error("[HelixMacroManager] Failed to download printer.cfg: {}",
                                          err.message);
                            if (on_error) {
                                on_error(err);
                            }
                        }));
}

namespace {

/// The error that stops an uninstall, saying what to do about it.
MoonrakerError uninstall_blocked(const std::string& message) {
    MoonrakerError err;
    err.type = MoonrakerErrorType::VALIDATION_ERROR;
    err.method = kUninstallBlockedMethod;
    err.message = message;
    return err;
}

bool is_config_text_file(const std::string& path) {
    const auto ends = [&](const char* ext) {
        const std::string e(ext);
        return path.size() > e.size() && path.compare(path.size() - e.size(), e.size(), e) == 0;
    };
    return ends(".cfg") || ends(".conf");
}

} // namespace

void MacroManager::find_includes_elsewhere(std::vector<std::string> filenames,
                                           SuccessCallback on_clear, ErrorCallback on_error) {
    spdlog::info("[HelixMacroManager] Looking for other config files that include the macros");
    auto token = lifetime_.token();
    api_.files().list_files(
        "config", "", true,
        [this, token, filenames, on_clear, on_error](const std::vector<FileInfo>& listing) {
            std::vector<std::string> candidates;
            for (const auto& f : listing) {
                const std::string& path = f.path.empty() ? f.filename : f.path;
                if (!f.is_dir && path != "printer.cfg" && is_config_text_file(path) &&
                    std::find(filenames.begin(), filenames.end(), path) == filenames.end()) {
                    candidates.push_back(path);
                }
            }
            token.defer(
                "MacroManager::scan_includes",
                [this, filenames, candidates = std::move(candidates), on_clear, on_error]() {
                    scan_for_include(filenames, candidates, 0, on_clear, on_error);
                });
        },
        lifetime_.bg_cb("MacroManager::scan_list_failed", [on_error](const MoonrakerError& err) {
            spdlog::warn("[HelixMacroManager] Could not list config files: {}", err.message);
            if (on_error) {
                on_error(
                    uninstall_blocked("Could not check whether another config file includes the "
                                      "helper macros, so nothing was removed. Remove their "
                                      "[include] lines from your config files first."));
            }
        }));
}

void MacroManager::scan_for_include(std::vector<std::string> filenames,
                                    std::vector<std::string> candidates, size_t index,
                                    SuccessCallback on_clear, ErrorCallback on_error) {
    if (index >= candidates.size()) {
        if (on_clear) {
            on_clear();
        }
        return;
    }
    auto token = lifetime_.token();
    const std::string path = candidates[index];
    api_.transfers().download_file(
        "config", path,
        [this, token, filenames, candidates, index, path, on_clear,
         on_error](const std::string& content) {
            const std::string line = include_of_any(content, filenames);
            token.defer("MacroManager::scan_next", [this, filenames, candidates, index, path, line,
                                                    on_clear, on_error]() {
                if (!line.empty()) {
                    spdlog::warn("[HelixMacroManager] {} still includes the helper macros", path);
                    if (on_error) {
                        on_error(uninstall_blocked("Nothing was removed: " + path +
                                                   " still has \"" + line +
                                                   "\". Take that line out, then try "
                                                   "again."));
                    }
                    return;
                }
                scan_for_include(filenames, candidates, index + 1, on_clear, on_error);
            });
        },
        lifetime_.bg_cb(
            "MacroManager::scan_read_failed", [path, on_error](const MoonrakerError& err) {
                spdlog::warn("[HelixMacroManager] Could not read {}: {}", path, err.message);
                if (on_error) {
                    on_error(uninstall_blocked("Could not read " + path +
                                               " to check for an [include] of "
                                               "the helper macros, so nothing was removed."));
                }
            }));
}

void MacroManager::delete_macro_file(const std::string& filename, SuccessCallback on_success,
                                     ErrorCallback on_error) {
    // Use IMoonrakerAPI to delete the file. Both completions hop to main like
    // every other terminal callback in this class.
    api_.files().delete_file(
        "config/" + filename,
        lifetime_.bg_cb("MacroManager::delete_done",
                        [on_success]() {
                            if (on_success) {
                                on_success();
                            }
                        }),
        lifetime_.bg_cb("MacroManager::delete_failed", [on_success,
                                                        on_error](const MoonrakerError& err) {
            // Already gone is fine. Moonraker answers a missing file
            // with 400 "Invalid file path", not 404.
            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND ||
                (err.code == 400 && err.message.find("Invalid file path") != std::string::npos)) {
                spdlog::debug("[HelixMacroManager] Macro file already deleted");
                if (on_success) {
                    on_success(); // Continue with success path
                }
            } else if (on_error) {
                on_error(err);
            }
        }));
}

} // namespace helix
