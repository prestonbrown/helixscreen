// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "klipper_config_editor.h"

#include "app_globals.h"
#include "core/http_executor.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "helix_plugin_features.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_config_includes.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "notice.h"
#include "platform_info.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"
#include "src/api/moonraker_gcode_guards.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <set>
#include <thread>

namespace helix::system {

std::optional<ConfigKey> ConfigStructure::find_key(const std::string& section,
                                                   const std::string& key) const {
    auto it = sections.find(section);
    if (it == sections.end())
        return std::nullopt;

    // Klipper keeps the last of a repeated key, so that is the line an edit must reach.
    for (auto k = it->second.keys.rbegin(); k != it->second.keys.rend(); ++k) {
        if (k->name == key)
            return *k;
    }
    return std::nullopt;
}

// How long the destructor is willing to wait for a health monitor to notice the
// cancel flag. The monitor checks it once per poll (500ms by default), so a live
// one is gone in well under a second; the bound only exists so a wedged worker
// cannot stall shutdown on the main thread.
static constexpr auto kMonitorJoinTimeout = std::chrono::seconds(3);

KlipperConfigEditor::~KlipperConfigEditor() {
    cancel_restart_monitors();
}

void KlipperConfigEditor::track_restart_monitor(std::future<void> monitor) {
    std::lock_guard<std::mutex> lock(monitor_mutex_);

    // Re-entrancy: a second safe_edit_value()/safe_multi_edit() while a monitor
    // is still polling keeps BOTH futures. The older monitor is still running
    // and still has to be waited for, so overwriting a single slot would leave
    // it unjoined — exactly the bug this member exists to prevent. Monitors that
    // already finished are pruned here so repeated saves don't accumulate.
    restart_monitors_.erase(std::remove_if(restart_monitors_.begin(), restart_monitors_.end(),
                                           [](const std::future<void>& f) {
                                               return !f.valid() ||
                                                      f.wait_for(std::chrono::seconds(0)) ==
                                                          std::future_status::ready;
                                           }),
                            restart_monitors_.end());

    restart_monitors_.push_back(std::move(monitor));
}

void KlipperConfigEditor::cancel_restart_monitors() {
    monitor_cancel_->store(true);

    std::vector<std::future<void>> pending;
    {
        std::lock_guard<std::mutex> lock(monitor_mutex_);
        pending.swap(restart_monitors_);
    }

    // wait_until(), never get(): the promise is BROKEN (std::future_error) when
    // the executor stopped before the item ran, and a destructor must not throw.
    // A broken promise still makes the future ready, so that case returns
    // immediately. The whole set shares one deadline.
    //
    // This would self-deadlock if an editor were ever destroyed ON an
    // HttpExecutor worker — the worker would be waiting for its own item. Today
    // the owning panels are destroyed on the main thread by
    // StaticPanelRegistry::destroy_all(); keep it that way.
    const auto deadline = std::chrono::steady_clock::now() + kMonitorJoinTimeout;
    for (auto& monitor : pending) {
        if (!monitor.valid())
            continue;
        // valid() holds here, so wait_until cannot throw future_error for a
        // missing shared state.
        if (monitor.wait_until(deadline) != std::future_status::ready) {
            spdlog::warn("[ConfigEditor] Restart monitor did not finish within {}s — "
                         "giving up the wait",
                         kMonitorJoinTimeout.count());
        }
    }
}

ConfigStructure KlipperConfigEditor::parse_structure(const std::string& content) {
    ConfigStructure result;

    if (content.empty()) {
        result.total_lines = 0;
        return result;
    }

    // Split content into lines
    std::vector<std::string> lines;
    for (std::string_view sv : helix::text_io::lines(content)) {
        lines.push_back(std::string(sv));
    }

    result.total_lines = static_cast<int>(lines.size());

    std::string current_section;
    ConfigKey* current_multiline_key = nullptr;

    for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
        const auto& raw_line = lines[i];

        // Check for SAVE_CONFIG boundary
        if (raw_line.find("#*# <") != std::string::npos &&
            raw_line.find("SAVE_CONFIG") != std::string::npos) {
            result.save_config_line = i;
            // Stop parsing structured content after SAVE_CONFIG
            break;
        }

        // Check if this is a continuation of a multi-line value
        if (current_multiline_key != nullptr) {
            // Empty lines are preserved within multi-line values; in a CRLF file one is "\r"
            if (raw_line.empty() || raw_line == "\r") {
                current_multiline_key->end_line = i;
                continue;
            }
            // Indented lines (space or tab) continue the multi-line value
            if (raw_line[0] == ' ' || raw_line[0] == '\t') {
                current_multiline_key->end_line = i;
                continue;
            }
            // Klipper strips a comment line before it reads the value, so one at the
            // left edge leaves the value open for the indented lines after it.
            if (raw_line[0] == '#' || raw_line[0] == ';') {
                continue;
            }
            // Non-indented, non-empty line ends the multi-line value
            current_multiline_key = nullptr;
        }

        // Skip empty lines outside multi-line values
        if (raw_line.empty())
            continue;

        // Check for section header: [section_name]
        if (raw_line[0] == '[') {
            auto close_bracket = raw_line.find(']');
            if (close_bracket != std::string::npos) {
                // Finalize previous section's line_end
                if (!current_section.empty()) {
                    result.sections[current_section].line_end = i - 1;
                }

                std::string section_name = raw_line.substr(1, close_bracket - 1);

                // Check for include directive
                const std::string include_prefix = "include ";
                if (section_name.substr(0, include_prefix.size()) == include_prefix) {
                    std::string path = section_name.substr(include_prefix.size());
                    result.includes.push_back(path);
                    current_section.clear();
                    continue;
                }

                current_section = section_name;
                auto& sec = result.sections[current_section];
                if (sec.name.empty()) {
                    sec.name = current_section;
                    sec.line_start = i;
                }
                continue;
            }
        }

        // Skip full-line comments
        if (raw_line[0] == '#' || raw_line[0] == ';')
            continue;

        // If we're not in a section, skip
        if (current_section.empty())
            continue;

        // Parse key-value pair: find first ':' or '='
        std::string delimiter;
        size_t delim_pos = std::string::npos;

        // Find the first delimiter (: or =)
        size_t colon_pos = raw_line.find(':');
        size_t equals_pos = raw_line.find('=');

        if (colon_pos != std::string::npos && equals_pos != std::string::npos) {
            delim_pos = std::min(colon_pos, equals_pos);
        } else if (colon_pos != std::string::npos) {
            delim_pos = colon_pos;
        } else if (equals_pos != std::string::npos) {
            delim_pos = equals_pos;
        }

        if (delim_pos == std::string::npos)
            continue;

        delimiter = std::string(1, raw_line[delim_pos]);

        // Extract key name and lowercase it
        std::string key_name = raw_line.substr(0, delim_pos);
        key_name = helix::text_io::to_lower(std::string(helix::text_io::trim(key_name)));

        // Extract value (after delimiter, trimming leading whitespace)
        std::string value;
        if (delim_pos + 1 < raw_line.size()) {
            value = raw_line.substr(delim_pos + 1);
            // Trim leading whitespace from value
            size_t first_non_space = value.find_first_not_of(" \t");
            if (first_non_space != std::string::npos) {
                value = value.substr(first_non_space);
            } else {
                value.clear();
            }
        }

        ConfigKey key;
        key.name = key_name;
        key.value = value;
        key.delimiter = delimiter;
        key.line_number = i;
        key.end_line = i;

        // Check if this is the start of a multi-line value
        // (empty value or value that will have indented continuation lines)
        if (value.empty()) {
            key.is_multiline = true;
        }

        result.sections[current_section].keys.push_back(key);

        // Track pointer for multi-line continuation detection
        // Even non-empty values can have continuations
        current_multiline_key = &result.sections[current_section].keys.back();
    }

    // Finalize the last section's line_end
    if (!current_section.empty()) {
        int last_line =
            result.save_config_line >= 0 ? result.save_config_line - 1 : result.total_lines - 1;
        result.sections[current_section].line_end = last_line;
    }

    // Blank and left-edge comment lines after a value are not part of it.
    for (auto& [name, sec] : result.sections) {
        for (auto& key : sec.keys) {
            while (key.end_line > key.line_number &&
                   (helix::text_io::trim(lines[key.end_line]).empty() ||
                    lines[key.end_line][0] == '#' || lines[key.end_line][0] == ';')) {
                --key.end_line;
            }
        }
    }

    return result;
}

// True when every edit is an ADD_KEY, i.e. the whole list reads "make sure this
// key says X" and carries no assumption that the section already exists.
bool all_add_key(const std::vector<ConfigEdit>& edits) {
    return !edits.empty() && std::all_of(edits.begin(), edits.end(), [](const ConfigEdit& e) {
        return e.type == ConfigEdit::Type::ADD_KEY;
    });
}

namespace {

/// What the user reads when an edit stops before anything is written. The detail (section,
/// key, file) goes to the log; the screen says what became of the setting and the config.
std::string not_saved_text(const std::string& detail) {
    spdlog::warn("[ConfigEditor] Edit not saved: {}", detail);
    return lv_tr("The change was not saved. Your config was not changed.");
}

/// The same once files were written and then put back.
std::string not_saved_put_back_text(const std::string& detail) {
    spdlog::warn("[ConfigEditor] Edit not saved: {}", detail);
    return lv_tr("The change was not saved. Your config was put back.");
}

// The one file every Klipper install has and every include chain starts from.
// Also the home for a section no active file declares yet.
constexpr const char* kRootConfigFile = "printer.cfg";

// Split content into lines, preserving the ability to rejoin with \n
std::vector<std::string> split_lines(const std::string& content) {
    std::vector<std::string> lines;
    for (std::string_view sv : helix::text_io::lines(content)) {
        lines.push_back(std::string(sv));
    }
    return lines;
}

// Rejoin lines with \n, adding trailing newline if original had one
std::string join_lines(const std::vector<std::string>& lines, bool trailing_newline) {
    std::string result;
    for (size_t i = 0; i < lines.size(); ++i) {
        result += lines[i];
        if (i + 1 < lines.size() || trailing_newline) {
            result += '\n';
        }
    }
    return result;
}

} // namespace

size_t KlipperConfigEditor::inline_comment_start(const std::string& value) {
    for (size_t i = 0; i < value.size(); ++i) {
        if ((value[i] == '#' || value[i] == ';') &&
            (i == 0 || value[i - 1] == ' ' || value[i - 1] == '\t'))
            return i;
    }
    return std::string::npos;
}

std::string KlipperConfigEditor::config_value(const std::string& raw) {
    const size_t cut = inline_comment_start(raw);
    return std::string(helix::text_io::trim(cut == std::string::npos ? raw : raw.substr(0, cut)));
}

bool KlipperConfigEditor::config_values_equal(const std::string& a, const std::string& b) {
    const std::string left = config_value(a);
    const std::string right = config_value(b);
    if (left == right)
        return true;
    char* left_end = nullptr;
    char* right_end = nullptr;
    const double x = std::strtod(left.c_str(), &left_end);
    const double y = std::strtod(right.c_str(), &right_end);
    if (left.empty() || right.empty() || *left_end != '\0' || *right_end != '\0')
        return false;
    return std::fabs(x - y) <= 1e-9 * std::max(1.0, std::fabs(y));
}

std::optional<std::string> KlipperConfigEditor::set_value(const std::string& content,
                                                          const std::string& section,
                                                          const std::string& key,
                                                          const std::string& new_value) {
    auto structure = parse_structure(content);
    auto found = structure.find_key(section, key);
    if (!found.has_value())
        return std::nullopt;

    auto lines = split_lines(content);
    int target = found->line_number;
    if (target < 0 || target >= static_cast<int>(lines.size()))
        return std::nullopt;

    const auto& raw_line = lines[target];

    // Find the delimiter position in the raw line (first : or =)
    size_t delim_pos = std::string::npos;
    size_t colon_pos = raw_line.find(':');
    size_t equals_pos = raw_line.find('=');
    if (colon_pos != std::string::npos && equals_pos != std::string::npos)
        delim_pos = std::min(colon_pos, equals_pos);
    else if (colon_pos != std::string::npos)
        delim_pos = colon_pos;
    else if (equals_pos != std::string::npos)
        delim_pos = equals_pos;

    if (delim_pos == std::string::npos)
        return std::nullopt;

    // Preserve everything up to and including the delimiter plus any whitespace after it
    size_t value_start = delim_pos + 1;
    // Preserve the spacing between delimiter and value
    while (value_start < raw_line.size() &&
           (raw_line[value_start] == ' ' || raw_line[value_start] == '\t')) {
        ++value_start;
    }

    // Reconstruct: key + delimiter + spacing + new_value
    std::string prefix = raw_line.substr(0, delim_pos + 1);
    // Restore the original spacing between delimiter and old value
    std::string spacing = raw_line.substr(delim_pos + 1, value_start - (delim_pos + 1));
    // A bare `key:` has no spacing to preserve.
    if (spacing.empty() && !new_value.empty())
        spacing = " ";
    // An inline comment stays, in its column where the new value leaves room. Klipper
    // ends a value at a `#` or `;` that starts it or follows whitespace.
    std::string comment;
    size_t comment_col = std::string::npos;
    {
        const size_t rel = inline_comment_start(raw_line.substr(value_start));
        if (rel != std::string::npos) {
            comment_col = value_start + rel;
            comment = raw_line.substr(comment_col);
        }
    }
    std::string line = prefix + spacing + new_value;
    if (!comment.empty()) {
        line += line.size() < comment_col ? std::string(comment_col - line.size(), ' ') : " ";
        line += comment;
    }
    lines[target] = line;

    bool trailing = !content.empty() && content.back() == '\n';
    return join_lines(lines, trailing);
}

std::optional<std::string> KlipperConfigEditor::add_key(const std::string& content,
                                                        const std::string& section,
                                                        const std::string& key,
                                                        const std::string& value,
                                                        const std::string& delimiter) {
    auto structure = parse_structure(content);
    auto sec_it = structure.sections.find(section);
    if (sec_it == structure.sections.end())
        return std::nullopt;

    auto lines = split_lines(content);
    const auto& sec = sec_it->second;

    // Find insert position: after the last key line, or after section header if no keys
    int insert_after = sec.line_start;
    if (!sec.keys.empty()) {
        // Use the end_line of the last key (handles multi-line values)
        for (const auto& k : sec.keys) {
            if (k.end_line > insert_after)
                insert_after = k.end_line;
        }
    }

    // Insert the new line after insert_after
    std::string new_line = key + delimiter + value;
    lines.insert(lines.begin() + insert_after + 1, new_line);

    bool trailing = !content.empty() && content.back() == '\n';
    return join_lines(lines, trailing);
}

std::optional<std::string> KlipperConfigEditor::insert_value_line(const std::string& content,
                                                                  const std::string& section,
                                                                  const std::string& key,
                                                                  int before_line,
                                                                  const std::string& line) {
    const auto found = parse_structure(content).find_key(section, key);
    if (!found || before_line <= found->line_number || before_line > found->end_line + 1)
        return std::nullopt;

    const auto lines = split_lines(content);
    std::string indent;
    for (int i = found->line_number + 1; i <= found->end_line; ++i) {
        const size_t text = lines[i].find_first_not_of(" \t\r");
        if (text == std::string::npos || text == 0 || lines[i][text] == '#' ||
            lines[i][text] == ';')
            continue;
        if (indent.empty() || text < indent.size())
            indent = lines[i].substr(0, text);
    }
    if (indent.empty())
        indent = "    ";

    size_t offset = 0;
    for (int i = 0; i < before_line && offset != std::string::npos; ++i) {
        const size_t newline = content.find('\n', offset);
        offset = newline == std::string::npos ? newline : newline + 1;
    }
    const std::string eol = content.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::string result = content;
    if (offset == std::string::npos) // appending to a file with no final newline
        result += eol + indent + line;
    else
        result.insert(offset, indent + line + eol);
    return result;
}

std::optional<std::string> KlipperConfigEditor::add_section(const std::string& content,
                                                            const std::string& section) const {
    auto structure = parse_structure(content);
    if (structure.sections.count(section))
        return std::nullopt;

    auto lines = split_lines(content);

    // Everything from the `#*# <--- SAVE_CONFIG` line down is Klipper's, and it
    // rewrites that block wholesale — a section written into or below it would be
    // lost on the next SAVE_CONFIG. Insert above it instead.
    size_t insert_at = lines.size();
    if (structure.save_config_line >= 0 &&
        structure.save_config_line <= static_cast<int>(lines.size())) {
        insert_at = static_cast<size_t>(structure.save_config_line);
    }

    std::vector<std::string> block;
    if (insert_at > 0 && !lines[insert_at - 1].empty())
        block.push_back(""); // blank line separating us from what came before
    block.push_back("[" + section + "]");
    if (insert_at < lines.size())
        block.push_back(""); // and from the SAVE_CONFIG block that follows

    lines.insert(lines.begin() + static_cast<long>(insert_at), block.begin(), block.end());

    // Always terminate: a file that lacked a trailing newline would otherwise end
    // mid-section-header once keys get appended.
    return join_lines(lines, true);
}

std::optional<std::string> KlipperConfigEditor::remove_key(const std::string& content,
                                                           const std::string& section,
                                                           const std::string& key) const {
    auto structure = parse_structure(content);
    auto found = structure.find_key(section, key);
    if (!found.has_value())
        return std::nullopt;

    auto lines = split_lines(content);
    int start = found->line_number;
    int end = found->end_line;

    // Comment out the key line and any continuation lines
    for (int i = start; i <= end && i < static_cast<int>(lines.size()); ++i) {
        lines[i] = "#" + lines[i];
    }

    bool trailing = !content.empty() && content.back() == '\n';
    return join_lines(lines, trailing);
}

// Path/glob utilities are now in klipper_config_includes.h

std::map<std::string, SectionLocation>
KlipperConfigEditor::resolve_includes(const std::map<std::string, std::string>& files,
                                      const std::string& root_file, int max_depth) const {
    // Klipper reads each include where its line stands, so a section's owner is
    // the file of its last header in that read order, not the includer's own
    // header after all of its includes.
    std::vector<ConfigSegment> read_order;
    (void)resolve_active_files(files, root_file, max_depth, &read_order);

    std::map<std::string, ConfigStructure> structures;
    std::map<std::string, SectionLocation> result;
    for (const auto& segment : read_order) {
        const std::string& content = files.at(segment.file);
        auto parsed = structures.find(segment.file);
        if (parsed == structures.end()) {
            parsed = structures.emplace(segment.file, parse_structure(content)).first;
        }
        const ConfigStructure& structure = parsed->second;

        int line_index =
            static_cast<int>(std::count(content.begin(), content.begin() + segment.begin, '\n'));
        const std::string text = content.substr(segment.begin, segment.end - segment.begin);
        for (std::string_view line : helix::text_io::lines(text)) {
            const int index = line_index++;
            // Everything from the SAVE_CONFIG line down belongs to Klipper.
            if (structure.save_config_line >= 0 && index >= structure.save_config_line)
                break;
            if (line.empty() || line[0] != '[')
                continue;
            const size_t close = line.find(']');
            if (close == std::string_view::npos)
                continue;
            auto section = structure.sections.find(std::string(line.substr(1, close - 1)));
            if (section != structure.sections.end()) {
                result[section->first] = SectionLocation{segment.file, section->second};
            }
        }
    }
    return result;
}

// Moonraker Integration — Async file operations

std::map<std::string, SectionLocation> KlipperConfigEditor::get_section_map() const {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    return section_map_;
}

std::optional<std::string> KlipperConfigEditor::get_cached_file(const std::string& path) const {
    std::lock_guard<std::mutex> lock(cache_mutex_);
    auto it = file_cache_.find(path);
    if (it == file_cache_.end())
        return std::nullopt;
    return it->second;
}

void KlipperConfigEditor::load_config_files(IMoonrakerAPI& api, SectionMapCallback on_complete,
                                            ErrorCallback on_error) {
    spdlog::info("[ConfigEditor] Loading config files from printer");

    // Listing and downloading is delegated to resolve_active_config_files_with_content():
    // it lists the directories the includes name, which is the only way a glob
    // include ([include conf.d/*.cfg]) can be followed — the pattern names files we
    // do not know about until Moonraker lists them — and downloads the files the
    // include chain from printer.cfg reaches. resolve_includes() then does the pure
    // section -> file mapping over that content, globs included.
    resolve_active_config_files_with_content(
        api,
        [this, token = lifetime_token_,
         on_complete](const std::set<std::string>& active_files,
                      const std::map<std::string, std::string>& contents) {
            // The download finishes on a worker thread, possibly after the owner of this
            // editor is gone: the token drops the work then, and the owner's thread does it
            // otherwise.
            token.defer(
                "KlipperConfigEditor::loaded", [this, on_complete, active_files, contents]() {
                    auto section_map = resolve_includes(contents, kRootConfigFile);

                    {
                        std::lock_guard<std::mutex> lock(cache_mutex_);
                        file_cache_ = contents;
                        section_map_ = section_map;
                    }

                    spdlog::info("[ConfigEditor] Resolved {} sections across {} active files "
                                 "({} downloaded)",
                                 section_map.size(), active_files.size(), contents.size());

                    if (on_complete)
                        on_complete(section_map);
                });
        },
        [on_error](const std::string& err) {
            spdlog::error("[ConfigEditor] Failed to load config files: {}", err);
            if (on_error)
                on_error(lv_tr("The printer's config could not be read, so nothing was changed."));
        });
}

namespace {

constexpr const char* kBackupSuffix = ".helix_backup";

/// Create each directory of @p dirs in turn, then run @p done. A directory
/// that already exists answers with an error, which is what most of these are.
void create_config_dirs(IMoonrakerAPI& api, std::vector<std::string> dirs, std::size_t index,
                        helix::SharedCallback<void()> done) {
    if (index >= dirs.size()) {
        done();
        return;
    }
    const std::string dir = "config/" + dirs[index];
    auto next = [&api, dirs, index, done]() { create_config_dirs(api, dirs, index + 1, done); };
    api.files().create_directory(dir, next, [next](const MoonrakerError&) { next(); });
}

} // namespace

std::string config_backup_path(const std::string& file) {
    return std::string(kConfigBackupDir) + "/" + file + kBackupSuffix;
}

std::optional<std::string> config_backup_original(const std::string& path) {
    const std::string prefix = std::string(kConfigBackupDir) + "/";
    const std::string suffix = kBackupSuffix;
    if (path.size() <= prefix.size() + suffix.size() || path.compare(0, prefix.size(), prefix) ||
        path.compare(path.size() - suffix.size(), suffix.size(), suffix)) {
        return std::nullopt;
    }
    return path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
}

namespace {

/// A callback that runs @p fn on the main thread, and only while the editor lives. Transfers
/// and the client answer on worker threads, where touching the editor races its destruction:
/// the token is copied by the caller on the owner's thread and never read through `this`.
template <typename F> auto on_main_while_alive(const LifetimeToken& token, const char* tag, F fn) {
    return [token, tag, fn = std::move(fn)](auto... args) {
        token.defer(tag, [fn, args...]() mutable { fn(args...); });
    };
}

/// Copies each file's backup over it and reports the files that could not be put back.
void restore_config_backups_each(
    IMoonrakerAPI& api, std::vector<std::string> files,
    helix::SharedCallback<void(const std::vector<std::string>& failed)> done) {
    if (files.empty()) {
        if (done)
            done({});
        return;
    }
    struct Tally {
        std::mutex mutex;
        std::vector<std::string> failed;
        size_t pending;
    };
    auto tally = std::make_shared<Tally>();
    tally->pending = files.size();
    auto settle = [tally, done]() {
        std::vector<std::string> failed;
        {
            std::lock_guard<std::mutex> lock(tally->mutex);
            if (--tally->pending != 0)
                return;
            failed = tally->failed;
        }
        if (done)
            done(failed);
    };
    for (const auto& file : files) {
        const std::string source = "config/" + config_backup_path(file);
        spdlog::info("[ConfigEditor] Restoring {} -> {}", source, file);
        api.files().copy_file(
            source, "config/" + file, [settle]() { settle(); },
            [settle, tally, source, file](const MoonrakerError& err) {
                spdlog::error("[ConfigEditor] Failed to restore {}: {}", source, err.message);
                {
                    std::lock_guard<std::mutex> lock(tally->mutex);
                    tally->failed.push_back(file);
                }
                settle();
            });
    }
}

std::string restore_failure_text(const std::vector<std::string>& failed) {
    std::string names;
    for (const auto& file : failed)
        names += (names.empty() ? "" : ", ") + file;
    return fmt::format(fmt::runtime(lv_tr("Failed to restore {}; its backup is kept in {}")), names,
                       kConfigBackupDir);
}

/// The edit stopped and some of what it had written could not be put back.
std::string not_saved_restore_failure_text(const std::string& detail,
                                           const std::vector<std::string>& failed) {
    spdlog::warn("[ConfigEditor] Edit not saved: {}", detail);
    std::string names;
    for (const auto& file : failed)
        names += (names.empty() ? "" : ", ") + file;
    return fmt::format(
        fmt::runtime(lv_tr("The change was not saved, and {} could not be put back. Its backup "
                           "is kept in {}.")),
        names, kConfigBackupDir);
}

void restore_config_backups(IMoonrakerAPI& api, std::vector<std::string> files,
                            helix::SharedCallback<void()> done,
                            helix::SharedCallback<void(const std::string&)> fail) {
    restore_config_backups_each(api, std::move(files),
                                [done, fail](const std::vector<std::string>& failed) {
                                    if (!failed.empty()) {
                                        if (fail)
                                            fail(restore_failure_text(failed));
                                    } else if (done) {
                                        done();
                                    }
                                });
}

void delete_config_backups(IMoonrakerAPI& api, std::vector<std::string> files,
                           helix::SharedCallback<void()> done) {
    if (files.empty()) {
        if (done)
            done();
        return;
    }
    auto pending = std::make_shared<std::atomic<size_t>>(files.size());
    auto settle = [pending, done]() {
        if (pending->fetch_sub(1) - 1 == 0 && done)
            done();
    };
    for (const auto& file : files) {
        const std::string backup = "config/" + config_backup_path(file);
        api.files().delete_file(
            backup, [settle]() { settle(); },
            [settle, backup](const MoonrakerError& err) {
                // Non-fatal: the backup is left, and the next edit overwrites it.
                spdlog::warn("[ConfigEditor] Failed to delete backup {}: {}", backup, err.message);
                settle();
            });
    }
}

} // namespace

void KlipperConfigEditor::backup_file(IMoonrakerAPI& api, const std::string& file_path,
                                      SuccessCallback on_success, ErrorCallback on_error) {
    const std::string backup = config_backup_path(file_path);
    std::string source = "config/" + file_path;
    std::string dest = "config/" + backup;

    // Moonraker copies into an existing directory only.
    std::vector<std::string> dirs;
    for (size_t slash = backup.find('/'); slash != std::string::npos;
         slash = backup.find('/', slash + 1)) {
        dirs.push_back(backup.substr(0, slash));
    }

    spdlog::info("[ConfigEditor] Creating backup: {} -> {}", source, dest);

    create_config_dirs(
        api, std::move(dirs), 0, [&api, source, dest, file_path, on_success, on_error]() {
            api.files().copy_file(
                source, dest,
                [file_path, on_success]() {
                    spdlog::debug("[ConfigEditor] Backup created for {}", file_path);
                    if (on_success)
                        on_success();
                },
                [file_path, on_error](const MoonrakerError& err) {
                    spdlog::error("[ConfigEditor] Failed to backup {}: {}", file_path, err.message);
                    if (on_error)
                        on_error(
                            not_saved_text("Failed to backup " + file_path + ": " + err.message));
                });
        });
}

void KlipperConfigEditor::edit_value(IMoonrakerAPI& api, const std::string& section,
                                     const std::string& key, const std::string& new_value,
                                     SuccessCallback on_success, ErrorCallback on_error) {
    if (refuse_while_restart_blocked(section, on_error)) {
        return;
    }
    // Look up section in cached section map
    std::string file_path;
    {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        auto it = section_map_.find(section);
        if (it == section_map_.end()) {
            spdlog::error("[ConfigEditor] Section [{}] not found in section map", section);
            if (on_error)
                on_error(not_saved_text("Section [" + section + "] not found"));
            return;
        }
        file_path = it->second.file_path;
    }

    spdlog::info("[ConfigEditor] Editing [{}] {}: {} in {}", section, key, new_value, file_path);

    // Step 1: Create backup of the file
    backup_file(
        api, file_path,
        on_main_while_alive(
            lifetime_token_, "KlipperConfigEditor::edit_backed_up",
            [this, &api, file_path, section, key, new_value, on_success,
             on_error_plain = on_error]() {
                // A failure from here on leaves the file as it was, so the backup has no use.
                auto on_error = [&api, file_path, on_error_plain](const std::string& error) {
                    delete_config_backups(api, {file_path}, [on_error_plain, error]() {
                        if (on_error_plain)
                            on_error_plain(error);
                    });
                };
                // Step 2: Get content (from cache or re-download)
                std::optional<std::string> cached_content;
                {
                    std::lock_guard<std::mutex> lock(cache_mutex_);
                    auto it = file_cache_.find(file_path);
                    if (it != file_cache_.end())
                        cached_content = it->second;
                }

                const LifetimeToken token = lifetime_token_;
                auto do_edit = [this, token, &api, file_path, section, key, new_value, on_success,
                                on_error](const std::string& content) {
                    // Step 3: Apply the edit
                    auto modified = set_value(content, section, key, new_value);
                    if (!modified.has_value()) {
                        spdlog::error("[ConfigEditor] set_value failed for [{}] {} in {}", section,
                                      key, file_path);
                        on_error(not_saved_text("Failed to set [" + section + "] " + key + " in " +
                                                file_path));
                        return;
                    }

                    // Step 4: Upload modified content
                    api.transfers().upload_file(
                        "config", file_path, *modified,
                        on_main_while_alive(
                            token, "KlipperConfigEditor::edit_uploaded",
                            [this, file_path, modified, on_success]() {
                                // Step 5: Update cache with new content
                                {
                                    std::lock_guard<std::mutex> lock(cache_mutex_);
                                    file_cache_[file_path] = *modified;
                                }
                                spdlog::info("[ConfigEditor] Successfully edited {}", file_path);
                                if (on_success)
                                    on_success();
                            }),
                        [file_path, on_error](const MoonrakerError& err) {
                            spdlog::error("[ConfigEditor] Failed to upload modified {}: {}",
                                          file_path, err.message);
                            on_error(not_saved_text("Failed to upload " + file_path + ": " +
                                                    err.message));
                        });
                };

                if (cached_content.has_value()) {
                    do_edit(*cached_content);
                } else {
                    // Re-download if not cached
                    api.transfers().download_file(
                        "config", file_path,
                        on_main_while_alive(
                            token, "KlipperConfigEditor::edit_downloaded",
                            [do_edit](const std::string& content) { do_edit(content); }),
                        [file_path, on_error](const MoonrakerError& err) {
                            spdlog::error("[ConfigEditor] Failed to download {}: {}", file_path,
                                          err.message);
                            on_error(not_saved_text("Failed to download " + file_path + ": " +
                                                    err.message));
                        });
                }
            }),
        on_error);
}

std::optional<std::string>
KlipperConfigEditor::apply_edits(const std::string& content, const std::string& section,
                                 const std::vector<ConfigEdit>& edits) const {
    std::string current = content;

    auto structure = parse_structure(content);
    if (structure.sections.find(section) == structure.sections.end()) {
        // A printer that has never been calibrated has no [input_shaper] at all,
        // so an edit list made purely of ADD_KEY ("make sure this key says X")
        // creates the section. SET_VALUE and REMOVE_KEY name something that is
        // supposed to already be there, so a missing section stays an error for
        // them — inventing a section to satisfy a SET_VALUE would hide a typo in
        // the section name.
        bool all_add_key = !edits.empty();
        for (const auto& edit : edits) {
            if (edit.type != ConfigEdit::Type::ADD_KEY) {
                all_add_key = false;
                break;
            }
        }

        if (!all_add_key) {
            spdlog::debug("[ConfigEditor] apply_edits: section [{}] not found", section);
            return std::nullopt;
        }

        auto created = add_section(current, section);
        if (!created.has_value()) {
            spdlog::error("[ConfigEditor] apply_edits: failed to create section [{}]", section);
            return std::nullopt;
        }
        spdlog::info("[ConfigEditor] apply_edits: created missing section [{}]", section);
        current = *created;
    }

    // Empty edits = no-op success
    if (edits.empty()) {
        return current;
    }

    for (const auto& edit : edits) {
        std::optional<std::string> result;

        switch (edit.type) {
        case ConfigEdit::Type::SET_VALUE:
            result = set_value(current, section, edit.key, edit.value);
            if (!result.has_value()) {
                spdlog::error("[ConfigEditor] apply_edits: SET_VALUE failed for [{}] {}", section,
                              edit.key);
                return std::nullopt;
            }
            current = *result;
            break;

        case ConfigEdit::Type::ADD_KEY: {
            // If key already exists, use set_value instead to avoid duplicates
            auto check = parse_structure(current);
            auto existing = check.find_key(section, edit.key);
            if (existing.has_value()) {
                result = set_value(current, section, edit.key, edit.value);
            } else {
                result = add_key(current, section, edit.key, edit.value);
            }
            if (!result.has_value()) {
                spdlog::error("[ConfigEditor] apply_edits: ADD_KEY failed for [{}] {}", section,
                              edit.key);
                return std::nullopt;
            }
            current = *result;
            break;
        }

        case ConfigEdit::Type::ADD_IF_ABSENT:
            if (parse_structure(current).find_key(section, edit.key).has_value()) {
                spdlog::debug("[ConfigEditor] apply_edits: [{}] {} already set, kept", section,
                              edit.key);
                break;
            }
            result = add_key(current, section, edit.key, edit.value);
            if (!result.has_value()) {
                spdlog::error("[ConfigEditor] apply_edits: ADD_IF_ABSENT failed for [{}] {}",
                              section, edit.key);
                return std::nullopt;
            }
            current = *result;
            break;

        case ConfigEdit::Type::REMOVE_KEY:
            result = remove_key(current, section, edit.key);
            if (!result.has_value()) {
                spdlog::debug("[ConfigEditor] apply_edits: REMOVE_KEY skipped (key [{}] {} not "
                              "found)",
                              section, edit.key);
                // Not finding a key to remove is not fatal
            } else {
                current = *result;
            }
            break;
        }
    }

    return current;
}

namespace {

ConfigStructure autosave_structure(const std::string& root_content);

struct KeyDefinition {
    std::string file;
    std::string value;
};

/// Every definition of [section] @p key in Klipper's read order, repeats included.
std::vector<KeyDefinition> key_definitions(const std::map<std::string, std::string>& files,
                                           const std::vector<ConfigSegment>& read_order,
                                           const std::string& section, const std::string& key) {
    std::vector<KeyDefinition> found;
    for (const auto& segment : read_order) {
        const std::string text =
            files.at(segment.file).substr(segment.begin, segment.end - segment.begin);
        const ConfigStructure structure = KlipperConfigEditor::parse_structure(text);
        const auto it = structure.sections.find(section);
        if (it == structure.sections.end())
            continue;
        for (const auto& candidate : it->second.keys) {
            if (candidate.name == key) {
                found.push_back({segment.file, KlipperConfigEditor::config_value(candidate.value)});
            }
        }
    }
    return found;
}

} // namespace

KlipperConfigEditor::MergedEditPlan
KlipperConfigEditor::plan_edit(const std::map<std::string, std::string>& contents,
                               const std::string& target_file, const std::string& section,
                               const std::vector<ConfigEdit>& edits) const {
    MergedEditPlan plan;
    const auto target = contents.find(target_file);
    if (target == contents.end()) {
        plan.error = "File " + target_file + " not in cache";
        return plan;
    }
    auto applied = apply_edits(target->second, section, edits);
    if (!applied) {
        plan.error = "Failed to apply edits to [" + section + "]";
        return plan;
    }
    std::map<std::string, std::string> work = contents;
    work[target_file] = *applied;

    // Klipper reads every active file in order and the last definition of a key wins. Every
    // copy a removed key has is commented out, and a written key's last definition is made
    // the new value in whichever file holds it.
    constexpr int kMaxPasses = 64;
    bool settled = false;
    std::set<std::string> gains; // files that gain a value, written after the ones that lose
    for (const auto& edit : edits) {
        if (edit.type == ConfigEdit::Type::ADD_KEY || edit.type == ConfigEdit::Type::SET_VALUE)
            gains.insert(target_file);
    }
    for (int pass = 0; pass < kMaxPasses && !settled; ++pass) {
        std::vector<ConfigSegment> read_order;
        (void)resolve_active_files(work, kRootConfigFile, 5, &read_order);
        settled = true;
        for (const auto& edit : edits) {
            if (edit.type == ConfigEdit::Type::ADD_IF_ABSENT)
                continue;
            const auto defs = key_definitions(work, read_order, section, edit.key);
            if (edit.type == ConfigEdit::Type::REMOVE_KEY) {
                if (defs.empty())
                    continue;
                auto removed = remove_key(work[defs.back().file], section, edit.key);
                if (!removed) {
                    plan.error =
                        "Cannot remove [" + section + "] " + edit.key + " from " + defs.back().file;
                    return plan;
                }
                work[defs.back().file] = *removed;
                settled = false;
                continue;
            }
            if (defs.empty()) {
                plan.error = "[" + section + "] " + edit.key + " is not set after the edit";
                return plan;
            }
            if (KlipperConfigEditor::config_values_equal(defs.back().value, edit.value))
                continue;
            if (defs.back().file == target_file) {
                plan.error = "[" + section + "] " + edit.key + " would not read as " + edit.value;
                return plan;
            }
            auto fixed = set_value(work[defs.back().file], section, edit.key, edit.value);
            if (!fixed) {
                plan.error = "Cannot set [" + section + "] " + edit.key + " in " + defs.back().file;
                return plan;
            }
            work[defs.back().file] = *fixed;
            gains.insert(defs.back().file);
            settled = false;
        }
    }
    if (!settled) {
        plan.error = "[" + section + "] could not be made to read as the edit asks";
        return plan;
    }
    // A file that only loses a key is written first: a cut between two writes then leaves the
    // value where Klipper reads it, never a model with its old linear key still set.
    for (const bool gaining : {false, true}) {
        for (const auto& [path, content] : work) {
            if (content != contents.at(path) && (gains.count(path) != 0) == gaining)
                plan.files.emplace_back(path, content);
        }
    }
    return plan;
}

namespace {

/// The root file's SAVE_CONFIG block, parsed as the config Klipper reads from it.
ConfigStructure autosave_structure(const std::string& root_content) {
    const int start = KlipperConfigEditor::parse_structure(root_content).save_config_line;
    if (start < 0)
        return {};
    std::string block;
    int index = 0;
    for (std::string_view line : helix::text_io::lines(root_content)) {
        if (index++ <= start || line.substr(0, 3) != "#*#")
            continue;
        block += std::string(line.size() > 4 ? line.substr(4) : std::string_view()) + "\n";
    }
    return KlipperConfigEditor::parse_structure(block);
}

} // namespace

std::string config_edit_target_file(const std::map<std::string, SectionLocation>& section_map,
                                    const std::string& root_content, const std::string& section,
                                    const std::vector<ConfigEdit>& edits) {
    auto it = section_map.find(section);
    if (it == section_map.end()) {
        // A printer that has never run this calibration has no such section
        // anywhere. apply_edits() creates it for an all-ADD_KEY list ("make sure
        // this key says X") in the root, the one file that always exists and is
        // always active.
        return all_add_key(edits) ? kRootConfigFile : "";
    }
    const SectionLocation& location = it->second;
    if (location.file_path == kRootConfigFile)
        return location.file_path;
    const ConfigStructure autosave = autosave_structure(root_content);
    for (const auto& edit : edits) {
        if (edit.type != ConfigEdit::Type::ADD_KEY)
            continue;
        const bool in_file =
            std::any_of(location.section.keys.begin(), location.section.keys.end(),
                        [&](const ConfigKey& key) { return key.name == edit.key; });
        if (!in_file && autosave.find_key(section, edit.key)) {
            spdlog::info("[ConfigEditor] [{}] {} lives in SAVE_CONFIG; writing to {}", section,
                         edit.key, kRootConfigFile);
            return kRootConfigFile;
        }
    }
    return location.file_path;
}

// Routing between the plugin and the file API

ConfigEditRoute config_edit_route(PluginFeatureState state) {
    return state == PluginFeatureState::Ready ? ConfigEditRoute::Plugin : ConfigEditRoute::FileApi;
}

PluginConfigEditPlan plan_plugin_config_edits(const std::string& section,
                                              const std::vector<ConfigEdit>& edits,
                                              const nlohmann::json& config) {
    using helix::json_util::find_member;
    PluginConfigEditPlan plan;
    if (edits.empty()) {
        plan.kind = PluginConfigEditPlan::Kind::FileApi;
        return plan;
    }

    const nlohmann::json* sections = find_member(config, "sections");
    const nlohmann::json* entry =
        sections != nullptr ? find_member(*sections, section.c_str()) : nullptr;
    bool regular = false;
    if (const nlohmann::json* defined = entry ? find_member(*entry, "defined_in") : nullptr;
        defined != nullptr && defined->is_array()) {
        for (const auto& d : *defined) {
            regular = regular || !helix::json_util::safe_bool(d, "autosave", false);
        }
    }
    if (!regular && !all_add_key(edits)) {
        plan.error = "Section [" + section + "] not found in config";
        return plan;
    }

    // Each key's value as the list leaves it, so a key edited twice expects
    // its own earlier edit.
    std::map<std::string, std::optional<std::string>> current;
    const nlohmann::json* options = entry ? find_member(*entry, "options") : nullptr;
    for (const auto& edit : edits) {
        if (current.count(edit.key))
            continue;
        const nlohmann::json* option =
            options != nullptr ? find_member(*options, edit.key.c_str()) : nullptr;
        if (option == nullptr || !option->is_object()) {
            current[edit.key] = std::nullopt;
            continue;
        }
        if (helix::json_util::safe_bool(*option, "autosave", false)) {
            // The plugin refuses the SAVE_CONFIG block; the file route writes
            // a regular definition, which Klipper reads instead of the block's.
            plan.kind = PluginConfigEditPlan::Kind::FileApi;
            return plan;
        }
        current[edit.key] = helix::json_util::safe_string(*option, "value");
    }

    for (const auto& edit : edits) {
        auto& value = current[edit.key];
        const nlohmann::json expect = value ? nlohmann::json(*value) : nlohmann::json(nullptr);
        switch (edit.type) {
        case ConfigEdit::Type::SET_VALUE:
            if (!value) {
                plan.error = "Failed to apply edits to [" + section + "]";
                return plan;
            }
            [[fallthrough]];
        case ConfigEdit::Type::ADD_KEY:
            plan.edits.push_back({{"section", section},
                                  {"option", edit.key},
                                  {"action", "set"},
                                  {"value", edit.value},
                                  {"expect", expect}});
            value = edit.value;
            break;
        case ConfigEdit::Type::ADD_IF_ABSENT:
            if (value)
                break;
            plan.edits.push_back({{"section", section},
                                  {"option", edit.key},
                                  {"action", "set"},
                                  {"value", edit.value},
                                  {"expect", expect}});
            value = edit.value;
            break;
        case ConfigEdit::Type::REMOVE_KEY:
            if (!value)
                break;
            plan.edits.push_back({{"section", section},
                                  {"option", edit.key},
                                  {"action", "remove"},
                                  {"expect", expect}});
            value = std::nullopt;
            break;
        }
    }
    plan.kind = PluginConfigEditPlan::Kind::Edits;
    return plan;
}

std::vector<std::pair<std::string, std::string>>
plugin_config_edit_backups(const nlohmann::json& result) {
    std::vector<std::pair<std::string, std::string>> backups;
    const nlohmann::json* list = helix::json_util::find_member(result, "backups");
    if (list == nullptr || !list->is_array())
        return backups;
    for (const auto& entry : *list) {
        std::string backup = helix::json_util::safe_string(entry, "backup");
        std::string file = helix::json_util::safe_string(entry, "file");
        if (!backup.empty() && !file.empty())
            backups.emplace_back(std::move(backup), std::move(file));
    }
    return backups;
}

KlipperConfigEditor::KlipperConfigEditor()
    : feature_state_source_([]() {
          if (!helix::ui::UpdateQueue::is_main_thread()) {
              spdlog::warn("[ConfigEditor] Feature state read off the main thread; using the "
                           "file API");
              return PluginFeatureState::Absent;
          }
          return get_printer_state().plugin_status_state().plugin_feature(
              kConfigEditFeature, kConfigEditFeatureMinVersion);
      }),
      restart_refusal_source_([]() -> const char* {
          if (!helix::ui::UpdateQueue::is_main_thread()) {
              spdlog::warn("[ConfigEditor] Restart check off the main thread; refusing");
              return helix::restart_while_printing_message();
          }
          return helix::api::restart_refusal_reason(&get_printer_state());
      }),
      lifetime_token_(lifetime_.token()) {}

void KlipperConfigEditor::set_restart_refusal_source(RestartRefusalSource source) {
    restart_refusal_source_ = std::move(source);
}

bool KlipperConfigEditor::refuse_while_restart_blocked(const std::string& section,
                                                       const ErrorCallback& on_error,
                                                       RestartKind restart) const {
    const char* reason = restart_refusal_source_ ? restart_refusal_source_() : nullptr;
    if (!reason) {
        return false;
    }
    const char* shown = reason;
    if (restart == RestartKind::None) {
        // Nothing restarts, so only the print matters: the spool latch guards a restart.
        if (reason != helix::restart_while_printing_message()) {
            return false;
        }
        shown = TR_NOOP("Can't change this while a print is running.");
    }
    spdlog::warn("[ConfigEditor] Not editing [{}]: {}", section, reason);
    if (on_error) {
        on_error(lv_tr(shown));
    }
    return true;
}

void KlipperConfigEditor::set_feature_state_source(FeatureStateSource source) {
    feature_state_source_ = std::move(source);
}

ConfigEditRoute KlipperConfigEditor::route() const {
    return config_edit_route(feature_state_source_ ? feature_state_source_()
                                                   : PluginFeatureState::Absent);
}

// Judging a restart

namespace {

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

/// A string compares ignoring case, a number by value, a bool by name.
bool setting_matches(const nlohmann::json& actual, const std::string& raw_want) {
    const std::string want = KlipperConfigEditor::config_value(raw_want);
    if (actual.is_string())
        return lowercase(actual.get<std::string>()) == lowercase(want);
    if (actual.is_boolean())
        return std::string(actual.get<bool>() ? "true" : "false") == lowercase(want);
    if (actual.is_number()) {
        char* end = nullptr;
        const double parsed = std::strtod(want.c_str(), &end);
        if (end == want.c_str())
            return false;
        const double have = actual.get<double>();
        return std::fabs(have - parsed) <= 1e-9 * std::max(1.0, std::fabs(parsed));
    }
    return false;
}

} // namespace

bool settings_hold(const nlohmann::json& settings, const std::vector<ExpectedSetting>& expected,
                   std::string* mismatch) {
    for (const auto& want : expected) {
        const std::string section_key = lowercase(want.section);
        const std::string option_key = lowercase(want.option);
        const nlohmann::json* section =
            helix::json_util::find_member(settings, section_key.c_str());
        const nlohmann::json* value =
            (section != nullptr && section->is_object())
                ? helix::json_util::find_member(*section, option_key.c_str())
                : nullptr;
        if (value != nullptr && setting_matches(*value, want.value))
            continue;
        if (mismatch != nullptr) {
            const std::string have =
                value == nullptr
                    ? "unset"
                    : "'" + (value->is_string() ? value->get<std::string>() : value->dump()) + "'";
            *mismatch =
                fmt::format("[{}] {} is {}, not '{}'", want.section, want.option, have, want.value);
        }
        return false;
    }
    return true;
}

RestartWatch restart_watch_for(int restart_timeout_ms) {
    RestartWatch watch;
    watch.timeout_ms = std::max(restart_timeout_ms, 1);
    // A third of the window: never so long that a short test timeout runs out
    // before a lingering pre-restart state may count.
    watch.settle_ms = std::min(2000, watch.timeout_ms / 3);
    watch.startup_allowance_ms = watch.timeout_ms * kStartupAllowanceFactor;
    return watch;
}

RestartVerdict judge_restart_poll(RestartWatch& watch, std::optional<KlippyState> state,
                                  int elapsed_ms) {
    const bool settled = watch.saw_restart || elapsed_ms >= watch.settle_ms;
    if (!state || *state == KlippyState::STARTUP) {
        watch.saw_restart = true;
        return elapsed_ms < watch.timeout_ms + watch.startup_allowance_ms ? RestartVerdict::Waiting
                                                                          : RestartVerdict::Failed;
    }
    if (*state == KlippyState::READY && settled)
        return RestartVerdict::Ready;
    if (*state == KlippyState::ERROR && settled)
        return RestartVerdict::Failed;
    // A pre-restart READY or ERROR still lingering, or a SHUTDOWN: wait for
    // the restart to show, up to the timeout.
    return elapsed_ms < watch.timeout_ms ? RestartVerdict::Waiting : RestartVerdict::Failed;
}

namespace {

/// How long one poll waits for Moonraker's answer before it counts as none.
constexpr auto kPollAnswerTimeout = std::chrono::seconds(2);

int elapsed_ms_since(std::chrono::steady_clock::time_point start) {
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}

struct PolledKlippy {
    bool answered = true;             ///< false: Moonraker itself gave no answer
    std::optional<KlippyState> state; ///< nullopt: Klippy not connected, or no answer
    std::string state_text;
    std::string message;
};

/// printer.info, waited for on the calling (monitor) thread.
PolledKlippy poll_klippy(IMoonrakerAPI& api) {
    auto answer = std::make_shared<std::promise<KlippyStatus>>();
    auto answered = std::make_shared<std::atomic<bool>>(false);
    auto future = answer->get_future();
    api.get_klippy_status(
        [answer, answered](const KlippyStatus& status) {
            if (!answered->exchange(true))
                answer->set_value(status);
        },
        [answer, answered](const MoonrakerError& err) {
            if (!answered->exchange(true))
                answer->set_value(KlippyStatus{"unreachable", err.message});
        });
    if (future.wait_for(kPollAnswerTimeout) != std::future_status::ready)
        return {false, std::nullopt, "no answer", ""};
    const KlippyStatus status = future.get();
    return {status.state != "unreachable", parse_klippy_state(status.state), status.state,
            status.state_message};
}

/// judge_restart_poll() over one poll. A Moonraker that does not answer says nothing about
/// Klipper: it is not a restart seen, and the wait runs on until the longest allowance.
RestartVerdict judge_polled(RestartWatch& watch, const PolledKlippy& polled, int elapsed_ms) {
    if (!polled.answered) {
        return elapsed_ms < watch.timeout_ms + watch.startup_allowance_ms ? RestartVerdict::Waiting
                                                                          : RestartVerdict::Failed;
    }
    return judge_restart_poll(watch, polled.state, elapsed_ms);
}

/// configfile.settings, waited for on the calling (monitor) thread; nullopt
/// when Moonraker gives none in time.
std::optional<nlohmann::json> query_config_settings(IMoonrakerAPI& api) {
    auto answer = std::make_shared<std::promise<std::optional<nlohmann::json>>>();
    auto answered = std::make_shared<std::atomic<bool>>(false);
    auto future = answer->get_future();
    api.get_client().send_jsonrpc(
        "printer.objects.query",
        nlohmann::json{{"objects", {{"configfile", helix::json_util::string_array({"settings"})}}}},
        [answer, answered](const nlohmann::json& response) {
            if (answered->exchange(true))
                return;
            const nlohmann::json* result = helix::json_util::find_member(response, "result");
            const nlohmann::json* status =
                result ? helix::json_util::find_member(*result, "status") : nullptr;
            const nlohmann::json* configfile =
                status ? helix::json_util::find_member(*status, "configfile") : nullptr;
            const nlohmann::json* settings =
                configfile ? helix::json_util::find_member(*configfile, "settings") : nullptr;
            answer->set_value(settings ? std::optional<nlohmann::json>(*settings) : std::nullopt);
        },
        [answer, answered](const MoonrakerError&) {
            if (!answered->exchange(true))
                answer->set_value(std::nullopt);
        },
        0, /*silent=*/true);
    if (future.wait_for(kPollAnswerTimeout) != std::future_status::ready)
        return std::nullopt;
    return future.get();
}

} // namespace

namespace {

/// What the toast says when a flow names no announcement of its own.
constexpr const char* kKlipperRestartingToast = TR_NOOP("Klipper restarting...");

/// Every restart this editor sends is one the app asked for, so the
/// recovery dialog and the disconnect modal must read it as a restart, not a
/// fault. Owned here rather than by each caller, so no Save path can forget it.
/// @p message is the toast's untranslated text; empty shows the generic one.
void announce_expected_restart(IMoonrakerAPI& api, const std::string& message = {}) {
    helix::publish_ui_request({helix::UiRequestKind::ExpectKlippyRestart, -1, &api, 0, message});
}

} // namespace

namespace {

/// Waits for @p future on a monitor thread, in short steps so a cancel is noticed.
/// nullopt when the editor is going away or no answer came in @p limit.
template <typename T>
std::optional<T> wait_for_answer(std::future<T>& future, const std::atomic<bool>& cancel,
                                 std::chrono::milliseconds limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (cancel.load())
            return std::nullopt;
        if (future.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready)
            return future.get();
    }
    return std::nullopt;
}

} // namespace

bool klippy_needs_firmware_restart(std::optional<KlippyState> state, const std::string& message) {
    if (state == KlippyState::SHUTDOWN)
        return true;
    if (state != KlippyState::ERROR)
        return false;
    // An MCU that never connected ("MCU 'mcu' error during connect") or lost the protocol stays
    // latched through a RESTART.
    const std::string text = lowercase(message);
    return text.find("error during connect") != std::string::npos ||
           text.find("protocol error") != std::string::npos;
}

void KlipperConfigEditor::revert_after_failed_restart(
    IMoonrakerAPI& api, const RestartRecovery& recovery, ErrorCallback on_error,
    const std::string& problem_text, bool firmware_restart, int restart_timeout_ms,
    std::chrono::milliseconds poll_interval, std::shared_ptr<std::atomic<bool>> cancel) {
    // Every message below continues the problem with a sentence of its own.
    const std::string problem = !problem_text.empty() && problem_text.back() == '.'
                                    ? problem_text.substr(0, problem_text.size() - 1)
                                    : problem_text;
    const auto report = [&on_error](const std::string& text) {
        if (on_error)
            on_error(text);
    };

    auto restored = std::make_shared<std::promise<std::string>>();
    auto restored_future = restored->get_future();
    recovery.restore(
        api, [restored]() { restored->set_value({}); },
        [restored](const std::string& err) { restored->set_value(err.empty() ? "unknown" : err); });
    const auto restore_error = wait_for_answer(restored_future, *cancel, std::chrono::seconds(60));
    if (cancel->load())
        return;
    if (!restore_error || !restore_error->empty()) {
        const std::string why = restore_error ? *restore_error : "no answer";
        spdlog::error("[ConfigEditor] Failed to restore backups: {}", why);
        report(fmt::format(fmt::runtime(lv_tr("{}. Your config could not be put back: {}")),
                           problem, why));
        return;
    }

    // The undo is only done once Klipper is READY on the original config.
    std::string last_state = "no answer";
    for (int attempt = 0; attempt < 2; ++attempt) {
        // The file goes back either way; the restart only when nothing holds the machine. A job
        // may have started during the restart, the restore or the first undo, so the question
        // is asked again right before each send, on the main thread.
        auto asked = std::make_shared<std::promise<std::string>>();
        auto asked_future = asked->get_future();
        lifetime_token_.defer("KlipperConfigEditor::revert_check", [this, asked]() {
            const char* reason = restart_refusal_source_ ? restart_refusal_source_() : nullptr;
            asked->set_value(reason ? std::string(lv_tr(reason)) : std::string());
        });
        const auto refusal = wait_for_answer(asked_future, *cancel, std::chrono::seconds(10));
        if (cancel->load())
            return;
        if (!refusal || !refusal->empty()) {
            const std::string why = refusal ? *refusal : "the printer's state could not be read";
            spdlog::warn("[ConfigEditor] Backups restored; recovery restart not sent: {}", why);
            report(
                fmt::format(fmt::runtime(lv_tr(
                                "{}. Your config was put back, but Klipper was not restarted: {}")),
                            problem, why));
            return;
        }
        const char* command = firmware_restart ? "FIRMWARE_RESTART" : "RESTART";
        spdlog::info("[ConfigEditor] Backups restored, sending recovery {}", command);
        announce_expected_restart(api, firmware_restart ? "" : kKlipperRestartingToast);
        auto sent = std::make_shared<std::promise<std::string>>();
        auto sent_future = sent->get_future();
        auto on_sent = [sent]() { sent->set_value({}); };
        auto on_send_error = [sent](const MoonrakerError& err) {
            sent->set_value(err.message.empty() ? "unknown" : err.message);
        };
        if (firmware_restart) {
            api.restart_firmware(on_sent, on_send_error);
        } else {
            api.restart_klipper(on_sent, on_send_error);
        }
        const auto send_error = wait_for_answer(sent_future, *cancel, std::chrono::seconds(30));
        if (cancel->load())
            return;
        // A lost reply may still have restarted Klipper, so the watch runs either way; READY
        // with no restart seen then means the send never took.
        const bool unconfirmed = !send_error || !send_error->empty();
        if (unconfirmed) {
            spdlog::warn("[ConfigEditor] Recovery {} not confirmed ({}); watching anyway", command,
                         send_error ? *send_error : "no answer");
        }

        const auto start = std::chrono::steady_clock::now();
        RestartWatch watch = restart_watch_for(restart_timeout_ms);
        bool needs_firmware = false;
        while (true) {
            if (cancel->load())
                return;
            const PolledKlippy polled = poll_klippy(api);
            if (cancel->load())
                return;
            const int elapsed = elapsed_ms_since(start);
            last_state = polled.state_text;
            needs_firmware = klippy_needs_firmware_restart(polled.state, polled.message);
            const RestartVerdict verdict = judge_polled(watch, polled, elapsed);
            if (verdict == RestartVerdict::Ready && unconfirmed && !watch.saw_restart) {
                spdlog::error("[ConfigEditor] Recovery {} never took", command);
                report(fmt::format(
                    fmt::runtime(lv_tr("{}. Your config was put back, but the restart did not go "
                                       "through. Restart Klipper from the printer.")),
                    problem));
                return;
            }
            if (verdict == RestartVerdict::Ready) {
                spdlog::info("[ConfigEditor] Klippy ready {}ms after the recovery {}", elapsed,
                             command);
                report(fmt::format(fmt::runtime(lv_tr("{}. Your config was put back.")), problem));
                return;
            }
            if (verdict == RestartVerdict::Failed)
                break;
            std::this_thread::sleep_for(poll_interval);
        }
        // An MCU fault a plain RESTART does not clear: one FIRMWARE_RESTART more.
        if (!needs_firmware || firmware_restart)
            break;
        firmware_restart = true;
    }
    spdlog::error("[ConfigEditor] Klipper did not come back after the recovery restart ({})",
                  last_state);
    report(fmt::format(fmt::runtime(lv_tr("{}. Your config was put back, but Klipper did not come "
                                          "back ready. Restart it from the printer.")),
                       problem));
}

// Safe edits: write, RESTART, revert if Klipper does not come back
namespace {
/// True, after reporting it, when firmware that supervises HelixScreen owns the Klipper
/// config (#2154). Every edit entry asks before choosing a route, so neither the file
/// route nor the HelixPrint plugin's config_edit writes it.
bool refuse_while_supervised(const std::string& section,
                             const KlipperConfigEditor::ErrorCallback& on_error) {
    if (!helix::firmware_supervised()) {
        return false;
    }
    spdlog::warn("[ConfigEditor] Not editing [{}]: {}", section,
                 helix::kFirmwareSupervisedConfigRefusal);
    if (on_error) {
        on_error(helix::kFirmwareSupervisedConfigRefusal);
    }
    return true;
}
} // namespace

void KlipperConfigEditor::safe_multi_edit(IMoonrakerAPI& api, const std::string& section,
                                          const std::vector<ConfigEdit>& edits,
                                          SuccessCallback on_success, ErrorCallback on_error,
                                          int restart_timeout_ms,
                                          std::vector<ExpectedSetting> expected,
                                          RestartKind restart) {
    spdlog::info("[ConfigEditor] Starting safe multi-edit on [{}] ({} edits)", section,
                 edits.size());
    if (refuse_while_supervised(section, on_error) ||
        refuse_while_restart_blocked(section, on_error, restart)) {
        return;
    }
    if (route() == ConfigEditRoute::Plugin) {
        plugin_multi_edit(api, section, edits, std::move(on_success), std::move(on_error),
                          restart_timeout_ms, std::move(expected), restart);
        return;
    }
    file_api_multi_edit(api, section, edits, std::move(on_success), std::move(on_error),
                        restart_timeout_ms, std::move(expected), restart);
}

namespace {

/// The one file the plugin would write every option of @p edits into: the file that defines
/// the existing ones, or the section's regular definition for the rest. Empty when they differ.
std::string plugin_target_file(const nlohmann::json& config, const std::string& section,
                               const std::vector<ConfigEdit>& edits) {
    using helix::json_util::find_member;
    const nlohmann::json* sections = find_member(config, "sections");
    const nlohmann::json* entry =
        sections != nullptr ? find_member(*sections, section.c_str()) : nullptr;
    const nlohmann::json* options = entry ? find_member(*entry, "options") : nullptr;
    std::string regular_file;
    if (const nlohmann::json* defined = entry ? find_member(*entry, "defined_in") : nullptr;
        defined != nullptr && defined->is_array()) {
        for (const auto& d : *defined) {
            if (!helix::json_util::safe_bool(d, "autosave", false))
                regular_file = helix::json_util::safe_string(d, "file");
        }
    }
    std::string target;
    for (const auto& edit : edits) {
        const nlohmann::json* option =
            options != nullptr ? find_member(*options, edit.key.c_str()) : nullptr;
        const std::string where = option != nullptr && option->is_object()
                                      ? helix::json_util::safe_string(*option, "file")
                                      : regular_file;
        if (where.empty() || (!target.empty() && where != target))
            return {};
        target = where;
    }
    return target;
}

/// Whether the HelixPrint plugin can write @p merged as it is: the plan is the plain edit
/// of one file, and the plugin would write every option into that same file.
bool plugin_can_write(const nlohmann::json& config, const std::string& section,
                      const std::vector<ConfigEdit>& edits, const std::string& target,
                      const std::map<std::string, std::string>& contents,
                      const KlipperConfigEditor::MergedEditPlan& merged,
                      const KlipperConfigEditor& editor) {
    const std::string& original = contents.at(target);
    const auto plain = editor.apply_edits(original, section, edits);
    if (!plain || merged.files.size() > 1)
        return false;
    if (merged.files.empty()
            ? *plain != original
            : (merged.files[0].first != target || merged.files[0].second != *plain))
        return false;
    return plugin_target_file(config, section, edits) == target;
}

} // namespace

void KlipperConfigEditor::plugin_multi_edit(IMoonrakerAPI& api, const std::string& section,
                                            const std::vector<ConfigEdit>& edits,
                                            SuccessCallback on_success, ErrorCallback on_error,
                                            int restart_timeout_ms,
                                            std::vector<ExpectedSetting> expected,
                                            RestartKind restart) {
    if (refuse_while_supervised(section, on_error) ||
        refuse_while_restart_blocked(section, on_error, restart)) {
        return;
    }
    spdlog::info("[ConfigEditor] Editing [{}] through the HelixPrint plugin", section);
    api.get_client().send_jsonrpc(
        "server.helix.config", nlohmann::json{{"section", section}},
        on_main_while_alive(
            lifetime_token_, "KlipperConfigEditor::plugin_config_read",
            [this, &api, section, edits, on_success, on_error, restart_timeout_ms, expected,
             restart](const nlohmann::json& response) {
                const nlohmann::json* result = helix::json_util::find_member(response, "result");
                auto plan = plan_plugin_config_edits(section, edits,
                                                     result ? *result : nlohmann::json::object());
                if (plan.kind == PluginConfigEditPlan::Kind::FileApi) {
                    spdlog::info("[ConfigEditor] [{}] edit served by the file API", section);
                    file_api_multi_edit(api, section, edits, on_success, on_error,
                                        restart_timeout_ms, expected, restart);
                    return;
                }
                if (plan.kind == PluginConfigEditPlan::Kind::Error) {
                    spdlog::error("[ConfigEditor] {}", plan.error);
                    if (on_error)
                        on_error(not_saved_text(plan.error));
                    return;
                }
                // The plugin writes each option where it is defined and knows nothing of other
                // copies, so the merged config is checked first, and the plugin sends only what
                // it can write whole.
                const nlohmann::json config = result ? *result : nlohmann::json::object();
                load_config_files(
                    api,
                    [this, &api, section, edits, on_success, on_error, restart_timeout_ms, expected,
                     restart, plan, config](std::map<std::string, SectionLocation> section_map) {
                        std::map<std::string, std::string> cached;
                        {
                            std::lock_guard<std::mutex> lock(cache_mutex_);
                            cached = file_cache_;
                        }
                        // Where the plugin would write: the file that defines the options.
                        const std::string plugin_file = plugin_target_file(config, section, edits);
                        if (!plugin_file.empty() && cached.count(plugin_file)) {
                            const MergedEditPlan merged =
                                plan_edit(cached, plugin_file, section, edits);
                            if (merged.error.empty() &&
                                plugin_can_write(config, section, edits, plugin_file, cached,
                                                 merged, *this)) {
                                send_plugin_edits(api, plan.edits, on_success, on_error,
                                                  restart_timeout_ms, expected, restart);
                                return;
                            }
                        }
                        const std::string target = config_edit_target_file(
                            section_map, get_cached_file(kRootConfigFile).value_or(""), section,
                            edits);
                        if (target.empty()) {
                            if (on_error)
                                on_error(not_saved_text("Section [" + section +
                                                        "] not found in config"));
                            return;
                        }
                        const MergedEditPlan merged = plan_edit(cached, target, section, edits);
                        if (!merged.error.empty()) {
                            spdlog::error("[ConfigEditor] Edit of [{}] refused: {}", section,
                                          merged.error);
                            if (on_error)
                                on_error(not_saved_text(merged.error));
                            return;
                        }
                        spdlog::info(
                            "[ConfigEditor] [{}] spans several copies; the file API writes "
                            "it",
                            section);
                        write_and_restart(api, merged.files, on_success, on_error,
                                          restart_timeout_ms, expected, restart);
                    },
                    on_error);
            }),
        on_main_while_alive(
            lifetime_token_, "KlipperConfigEditor::plugin_config_read_failed",
            [this, &api, section, edits, on_success, on_error, restart_timeout_ms, expected,
             restart](const MoonrakerError& err) {
                // Nothing is written yet, so the file API can still serve the edit.
                spdlog::warn("[ConfigEditor] Plugin config read failed ({}); using the file API",
                             err.message);
                file_api_multi_edit(api, section, edits, on_success, on_error, restart_timeout_ms,
                                    expected, restart);
            }));
}

void KlipperConfigEditor::send_plugin_edits(IMoonrakerAPI& api, nlohmann::json edits,
                                            SuccessCallback on_success, ErrorCallback on_error,
                                            int restart_timeout_ms,
                                            std::vector<ExpectedSetting> expected,
                                            RestartKind restart) {
    api.get_client().send_jsonrpc(
        "server.helix.config_edit", nlohmann::json{{"edits", edits}, {"dry_run", false}},
        on_main_while_alive(lifetime_token_, "KlipperConfigEditor::plugin_edit_written",
                            [this, &api, on_success, on_error, restart_timeout_ms, expected,
                             restart](const nlohmann::json& edit_response) {
                                const nlohmann::json* edit_result =
                                    helix::json_util::find_member(edit_response, "result");
                                auto backups = plugin_config_edit_backups(
                                    edit_result ? *edit_result : nlohmann::json::object());
                                spdlog::info("[ConfigEditor] Plugin wrote {} file(s), restart: {}",
                                             backups.size(), restart_command_name(restart));
                                RestartRecovery recovery;
                                recovery.restore = [backups](IMoonrakerAPI& a, SuccessCallback done,
                                                             ErrorCallback fail) {
                                    restore_plugin_backups(a, backups, std::move(done),
                                                           std::move(fail));
                                };
                                // The plugin keeps its timestamped backups and prunes them itself.
                                recovery.cleanup = [](IMoonrakerAPI&, SuccessCallback done) {
                                    if (done)
                                        done();
                                };
                                restart_and_monitor(api, std::move(recovery), on_success, on_error,
                                                    restart_timeout_ms, expected, restart);
                            }),
        [on_error](const MoonrakerError& err) {
            spdlog::error("[ConfigEditor] Plugin config edit failed: {}", err.message);
            if (on_error) {
                // A reply that never came says nothing about the disk: the edit may be saved.
                on_error(err.is_transport_loss()
                             ? std::string(lv_tr(
                                   "The printer did not confirm the change, so it may or may not "
                                   "be saved. Check the setting before saving again."))
                             : not_saved_text("Config edit refused: " + err.message));
            }
        });
}

void KlipperConfigEditor::file_api_multi_edit(IMoonrakerAPI& api, const std::string& section,
                                              const std::vector<ConfigEdit>& edits,
                                              SuccessCallback on_success, ErrorCallback on_error,
                                              int restart_timeout_ms,
                                              std::vector<ExpectedSetting> expected,
                                              RestartKind restart) {
    // Step 1: Load config files to populate cache and section map
    load_config_files(
        api,
        [this, &api, section, edits, on_success, on_error, restart_timeout_ms, expected,
         restart](std::map<std::string, SectionLocation> section_map) {
            // Step 2: Find which file the edits belong in
            const std::string file_path = config_edit_target_file(
                section_map, get_cached_file(kRootConfigFile).value_or(""), section, edits);
            if (file_path.empty()) {
                // SET_VALUE / REMOVE_KEY name something that is supposed to
                // already be there, so a missing section stays an error rather
                // than inventing one to satisfy a typo'd section name.
                spdlog::error("[ConfigEditor] Section [{}] not found in config", section);
                if (on_error)
                    on_error(not_saved_text("Section [" + section + "] not found in config"));
                return;
            }
            spdlog::debug("[ConfigEditor] Editing [{}] in {}", section, file_path);

            // Steps 3-4: Apply the edits, then make the merged config read as asked. Every
            // other copy of a key is edited or removed here, or the edit is refused.
            std::map<std::string, std::string> cached;
            {
                std::lock_guard<std::mutex> lock(cache_mutex_);
                cached = file_cache_;
            }
            const MergedEditPlan plan = plan_edit(cached, file_path, section, edits);
            if (!plan.error.empty()) {
                spdlog::error("[ConfigEditor] Edit of [{}] refused: {}", section, plan.error);
                if (on_error)
                    on_error(not_saved_text(plan.error));
                return;
            }
            // Steps 5-6: Back up each file, upload each, then restart
            write_and_restart(api, plan.files, on_success, on_error, restart_timeout_ms, expected,
                              restart);
        },
        on_error);
}

void KlipperConfigEditor::safe_write_files(IMoonrakerAPI& api, std::vector<FileRewrite> files,
                                           SuccessCallback on_success, ErrorCallback on_error,
                                           int restart_timeout_ms,
                                           std::vector<ExpectedSetting> expected) {
    spdlog::info("[ConfigEditor] Starting safe rewrite of {} file(s)", files.size());
    const std::string label = files.empty() ? std::string() : files.front().path;
    if (refuse_while_supervised(label, on_error) || refuse_while_restart_blocked(label, on_error)) {
        return;
    }
    load_config_files(
        api,
        [this, &api, files, on_success, on_error, restart_timeout_ms,
         expected](std::map<std::string, SectionLocation>) {
            std::vector<std::pair<std::string, std::string>> writes;
            for (const auto& file : files) {
                if (get_cached_file(file.path) != file.before) {
                    if (on_error)
                        on_error(not_saved_text(file.path + " changed since it was read"));
                    return;
                }
                writes.emplace_back(file.path, file.after);
            }
            write_and_restart(api, std::move(writes), on_success, on_error, restart_timeout_ms,
                              expected, RestartKind::Klipper);
        },
        on_error);
}

void KlipperConfigEditor::write_and_restart(IMoonrakerAPI& api,
                                            std::vector<std::pair<std::string, std::string>> files,
                                            SuccessCallback on_success, ErrorCallback on_error,
                                            int restart_timeout_ms,
                                            std::vector<ExpectedSetting> expected,
                                            RestartKind restart) {
    std::vector<std::string> written;
    for (const auto& file : files)
        written.push_back(file.first);
    write_files(
        api, std::move(files),
        on_main_while_alive(
            lifetime_token_, "KlipperConfigEditor::files_written",
            [this, &api, written, on_success, on_error, restart_timeout_ms, expected, restart]() {
                spdlog::info("[ConfigEditor] Multi-edit written ({} file(s)), restart: {}",
                             written.size(), restart_command_name(restart));
                restart_and_monitor(api, file_api_recovery(written), on_success, on_error,
                                    restart_timeout_ms, expected, restart);
            }),
        on_error);
}

void KlipperConfigEditor::write_files(IMoonrakerAPI& api,
                                      std::vector<std::pair<std::string, std::string>> files,
                                      SuccessCallback on_written, ErrorCallback on_error) {
    if (files.empty()) {
        // The merged config already reads as asked: nothing to write.
        if (on_written)
            on_written();
        return;
    }
    struct Job;
    using Step = std::function<void(const std::shared_ptr<Job>&, size_t)>;
    // The steps hold nothing of the job: each async callback carries the job itself, so the
    // job and its steps die together once the last callback is done.
    struct Job {
        std::vector<std::pair<std::string, std::string>> files;
        SuccessCallback on_written;
        ErrorCallback on_error;
        Step backup_step;
        Step upload_step;
    };
    auto job = std::make_shared<Job>();
    job->files = std::move(files);
    job->on_written = std::move(on_written);
    job->on_error = std::move(on_error);

    const auto names = [](const Job& j, size_t count) {
        std::vector<std::string> out;
        for (size_t i = 0; i < count && i < j.files.size(); ++i)
            out.push_back(j.files[i].first);
        return out;
    };
    // A failure puts back what was already written and forgets the backups of this edit,
    // and nothing else: a backup an earlier failed edit left is not this edit's to restore.
    const auto abandon = [&api, names](const std::shared_ptr<Job>& j, size_t backed_up,
                                       size_t uploaded, const std::string& detail) {
        // A file that could not be put back keeps its backup, which is then the only good
        // copy; every other backup of this edit is dropped.
        restore_config_backups_each(
            api, names(*j, uploaded),
            [&api, j, names, backed_up, uploaded, detail](const std::vector<std::string>& failed) {
                std::vector<std::string> drop_these;
                for (const auto& file : names(*j, backed_up)) {
                    if (std::find(failed.begin(), failed.end(), file) == failed.end())
                        drop_these.push_back(file);
                }
                // The sentence is chosen once the restore result is known.
                const std::string message = !failed.empty()
                                                ? not_saved_restore_failure_text(detail, failed)
                                            : uploaded > 0 ? not_saved_put_back_text(detail)
                                                           : not_saved_text(detail);
                delete_config_backups(api, drop_these, [j, message]() {
                    if (j->on_error)
                        j->on_error(message);
                });
            });
    };

    job->upload_step = [this, token = lifetime_token_, &api, abandon](const std::shared_ptr<Job>& j,
                                                                      size_t index) {
        if (index == j->files.size()) {
            if (j->on_written)
                j->on_written();
            return;
        }
        api.transfers().upload_file(
            "config", j->files[index].first, j->files[index].second,
            on_main_while_alive(token, "KlipperConfigEditor::file_uploaded",
                                [this, j, index]() {
                                    {
                                        std::lock_guard<std::mutex> lock(cache_mutex_);
                                        file_cache_[j->files[index].first] = j->files[index].second;
                                    }
                                    j->upload_step(j, index + 1);
                                }),
            [j, abandon, index](const MoonrakerError& err) {
                spdlog::error("[ConfigEditor] Failed to upload modified {}: {}",
                              j->files[index].first, err.message);
                abandon(j, j->files.size(), index + 1,
                        "Failed to upload " + j->files[index].first + ": " + err.message);
            });
    };
    job->backup_step = [this, &api, abandon](const std::shared_ptr<Job>& j, size_t index) {
        if (index == j->files.size()) {
            j->upload_step(j, 0);
            return;
        }
        backup_file(
            api, j->files[index].first, [j, index]() { j->backup_step(j, index + 1); },
            [j, abandon, index](const std::string& err) { abandon(j, index + 1, 0, err); });
    };
    job->backup_step(job, 0);
}

KlipperConfigEditor::RestartRecovery
KlipperConfigEditor::file_api_recovery(std::vector<std::string> files) {
    RestartRecovery recovery;
    recovery.restore = [files](IMoonrakerAPI& api, SuccessCallback done, ErrorCallback fail) {
        restore_config_backups(
            api, files, [&api, files, done]() { delete_config_backups(api, files, done); },
            // A backup that could not be put back is the only copy left: it stays.
            [fail](const std::string& err) {
                if (fail)
                    fail(err);
            });
    };
    recovery.cleanup = [files](IMoonrakerAPI& api, SuccessCallback done) {
        delete_config_backups(api, files, std::move(done));
    };
    return recovery;
}

void KlipperConfigEditor::restore_plugin_backups(
    IMoonrakerAPI& api, const std::vector<std::pair<std::string, std::string>>& backups,
    SuccessCallback on_complete, ErrorCallback on_error) {
    if (backups.empty()) {
        if (on_complete)
            on_complete();
        return;
    }
    auto pending = std::make_shared<std::atomic<int>>(static_cast<int>(backups.size()));
    auto had_error = std::make_shared<std::atomic<bool>>(false);
    auto finish = [pending, had_error, on_complete, on_error]() {
        if (pending->fetch_sub(1) - 1 != 0)
            return;
        if (had_error->load()) {
            if (on_error)
                on_error(lv_tr("Some backup files could not be restored."));
        } else if (on_complete) {
            on_complete();
        }
    };
    for (const auto& entry : backups) {
        const std::string& backup = entry.first;
        spdlog::info("[ConfigEditor] Restoring {} -> {}", backup, entry.second);
        api.files().copy_file(
            "config/" + backup, "config/" + entry.second, [finish]() { finish(); },
            [finish, had_error, backup](const MoonrakerError& err) {
                spdlog::error("[ConfigEditor] Failed to restore {}: {}", backup, err.message);
                had_error->store(true);
                finish();
            });
    }
}

void KlipperConfigEditor::restart_and_monitor(IMoonrakerAPI& api, RestartRecovery recovery,
                                              SuccessCallback on_success, ErrorCallback on_error,
                                              int restart_timeout_ms,
                                              std::vector<ExpectedSetting> expected,
                                              RestartKind restart) {
    if (restart == RestartKind::None) {
        // The edit is the whole job. Its backup goes now: no restart follows to judge the
        // edit, and a backup left behind is what a later failed edit would restore over
        // newer content.
        if (recovery.cleanup) {
            recovery.cleanup(api, std::move(on_success));
        } else if (on_success) {
            on_success();
        }
        return;
    }
    // The write callbacks run on a worker thread; PrinterState and lv_tr belong to
    // the main thread. The last check before the restart is made there, so a print
    // that started since the entry check puts the edit back instead of being killed.
    // The editor's owner is long-lived. One that dies before this queued lambda runs
    // leaves the written file with neither a restart nor a restore.
    lifetime_token_.defer(
        "KlipperConfigEditor::restart",
        [this, &api, recovery = std::move(recovery), on_success = std::move(on_success),
         on_error = std::move(on_error), restart_timeout_ms, expected = std::move(expected),
         restart]() mutable {
            const char* reason = restart_refusal_source_ ? restart_refusal_source_() : nullptr;
            if (reason == nullptr) {
                send_restart_and_monitor(api, std::move(recovery), std::move(on_success),
                                         std::move(on_error), restart_timeout_ms,
                                         std::move(expected), restart);
                return;
            }
            spdlog::warn("[ConfigEditor] Restart refused ({}); restoring backups", reason);
            const std::string refusal = lv_tr(reason);
            auto report = [on_error, refusal](const std::string& detail) {
                if (on_error)
                    on_error(detail.empty() ? refusal : refusal + " " + detail);
            };
            if (recovery.restore) {
                recovery.restore(
                    api, [report]() { report({}); },
                    [report](const std::string& restore_err) {
                        report(fmt::format(
                            fmt::runtime(lv_tr("Your config could not be put back: {}")),
                            restore_err));
                    });
            } else {
                report({});
            }
        });
}

void KlipperConfigEditor::send_restart_and_monitor(IMoonrakerAPI& api, RestartRecovery recovery,
                                                   SuccessCallback on_success,
                                                   ErrorCallback on_error, int restart_timeout_ms,
                                                   std::vector<ExpectedSetting> expected,
                                                   RestartKind restart) {
    announce_expected_restart(api, restart_announcement_.empty() ? kKlipperRestartingToast
                                                                 : restart_announcement_);
    const char* command = restart_command_name(restart);
    // The write is on disk whatever happens to the send, so the watch starts either way:
    // a lost reply may still have restarted Klipper, and a refused one has not.
    auto watch_restart = [this, &api, recovery, on_success, on_error, restart_timeout_ms, expected,
                          command, poll_interval = restart_poll_interval_](bool unconfirmed) {
        // HttpExecutor::fast(), never a raw std::thread: a spawn failure is
        // std::terminate on AD5M (#724, #837). The future goes to
        // track_restart_monitor() so ~KlipperConfigEditor() can wait this
        // loop out: it holds `this` and `api` by reference and outlives neither.
        track_restart_monitor(helix::http::HttpExecutor::fast().submit(
            [this, &api, recovery, on_success, on_error, restart_timeout_ms, expected, command,
             poll_interval, unconfirmed, cancel = monitor_cancel_]() {
                const auto start = std::chrono::steady_clock::now();
                RestartWatch watch = restart_watch_for(restart_timeout_ms);
                std::string problem;
                std::string last_state = "no answer";
                bool needs_firmware = false;

                while (true) {
                    if (cancel->load()) {
                        spdlog::info("[ConfigEditor] Editor going away — abandoning "
                                     "restart monitor");
                        return; // Touch nothing: not api, not this, not the callbacks.
                    }
                    const PolledKlippy polled = poll_klippy(api);
                    if (cancel->load())
                        return;
                    const int elapsed = elapsed_ms_since(start);
                    last_state = polled.state_text;
                    needs_firmware = needs_firmware ||
                                     klippy_needs_firmware_restart(polled.state, polled.message);
                    RestartVerdict verdict = judge_polled(watch, polled, elapsed);
                    if (polled.state == KlippyState::ERROR && !polled.message.empty())
                        problem = fmt::format(fmt::runtime(lv_tr("Klipper reported an error: {}")),
                                              polled.message);

                    if (verdict == RestartVerdict::Ready) {
                        const bool never_restarted = unconfirmed && !watch.saw_restart;
                        if (expected.empty() && !never_restarted) {
                            spdlog::info("[ConfigEditor] Klippy ready {}ms after {}", elapsed,
                                         command);
                            break;
                        }
                        const auto settings =
                            expected.empty() ? std::nullopt : query_config_settings(api);
                        std::string mismatch;
                        if (settings && settings_hold(*settings, expected, &mismatch)) {
                            spdlog::info("[ConfigEditor] Klippy ready {}ms after {} with the "
                                         "new settings",
                                         elapsed, command);
                            break;
                        }
                        if (never_restarted) {
                            // The send failed and Klipper never went down: the edit is on disk
                            // and loads at the next restart.
                            spdlog::warn("[ConfigEditor] {} was not confirmed and Klipper did "
                                         "not restart; the edit waits for the next restart",
                                         command);
                            recovery.cleanup(api, [on_error]() {
                                if (on_error)
                                    on_error(kSavedWithoutRestartError);
                            });
                            return;
                        }
                        spdlog::warn("[ConfigEditor] Klipper restarted but {} ({}ms)",
                                     settings ? mismatch : "its settings could not be read",
                                     elapsed);
                        problem =
                            settings
                                ? std::string(lv_tr("The change was not applied: the printer still "
                                                    "uses the old value"))
                                : std::string(lv_tr("The change could not be checked: the "
                                                    "printer's settings could not be read"));
                        // Klipper is READY and reads the wrong value: waiting changes nothing.
                        // Only an unreadable answer is worth another look.
                        verdict = (settings || elapsed >= watch.timeout_ms)
                                      ? RestartVerdict::Failed
                                      : RestartVerdict::Waiting;
                    }

                    if (verdict == RestartVerdict::Failed) {
                        if (problem.empty())
                            problem = fmt::format(
                                fmt::runtime(lv_tr("Klipper was not ready {}s after the restart")),
                                elapsed / 1000);
                        spdlog::error(
                            "[ConfigEditor] Config edit failed after {} ({}ms, state '{}'): {}; "
                            "reverting",
                            command, elapsed, last_state, problem);
                        revert_after_failed_restart(api, recovery, on_error, problem,
                                                    needs_firmware, restart_timeout_ms,
                                                    poll_interval, cancel);
                        return;
                    }
                    std::this_thread::sleep_for(poll_interval);
                }

                recovery.cleanup(api, [on_success]() {
                    spdlog::info("[ConfigEditor] Safe edit complete");
                    if (on_success)
                        on_success();
                });
            }));
    };
    auto on_send_error = [watch_restart, command](const MoonrakerError& err) {
        spdlog::error("[ConfigEditor] {} failed: {}", command, err.message);
        watch_restart(true);
    };
    api.restart_klipper([watch_restart]() { watch_restart(false); }, std::move(on_send_error));
}

void KlipperConfigEditor::safe_edit_value(IMoonrakerAPI& api, const std::string& section,
                                          const std::string& key, const std::string& new_value,
                                          SuccessCallback on_success, ErrorCallback on_error,
                                          int restart_timeout_ms) {
    spdlog::info("[ConfigEditor] Starting safe edit: [{}] {} = {}", section, key, new_value);
    if (refuse_while_supervised(section, on_error) ||
        refuse_while_restart_blocked(section, on_error)) {
        return;
    }
    if (route() == ConfigEditRoute::Plugin) {
        plugin_multi_edit(api, section, {{ConfigEdit::Type::SET_VALUE, key, new_value}},
                          std::move(on_success), std::move(on_error), restart_timeout_ms, {},
                          RestartKind::Klipper);
        return;
    }

    std::string file_path;
    {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        const auto it = section_map_.find(section);
        if (it != section_map_.end())
            file_path = it->second.file_path;
    }

    // Step 1: Apply the edit (backup + write)
    edit_value(api, section, key, new_value,
               on_main_while_alive(
                   lifetime_token_, "KlipperConfigEditor::value_written",
                   [this, &api, file_path, on_success, on_error, restart_timeout_ms]() {
                       // Step 2: Edit succeeded, send RESTART and watch it
                       spdlog::info("[ConfigEditor] Edit written, sending RESTART");
                       restart_and_monitor(api, file_api_recovery({file_path}), on_success,
                                           on_error, restart_timeout_ms, {}, RestartKind::Klipper);
                   }),
               on_error);
}

} // namespace helix::system
