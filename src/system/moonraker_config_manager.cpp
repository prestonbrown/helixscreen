// SPDX-License-Identifier: GPL-3.0-or-later
#include "moonraker_config_manager.h"

#include "klipper_config_includes.h"
#include "text_io.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace helix {

namespace tio = ::helix::text_io;

namespace {

enum class LineKind { Skip, Header, Option, Continuation };

/// One config line. `key` and the value span are set for an Option only; a line
/// with no delimiter has value_begin == npos.
struct ConfigLine {
    LineKind kind = LineKind::Skip;
    std::string_view key;
    size_t value_begin = std::string_view::npos;
    size_t value_end = std::string_view::npos;
};

/// Reads lines the way Moonraker's ConfigParser does: `key: value` or `key = value`,
/// split at whichever delimiter comes first; a line indented past its option's line
/// continues the value; `#`/`;` open a comment at the start of a line or after
/// whitespace. Feed it every line of a file, in order.
class ConfigLineScanner {
  public:
    ConfigLine read(std::string_view line) {
        ConfigLine out;
        const std::string_view t = tio::trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';')
            return out;

        size_t indent = 0;
        for (const char c : line) {
            if (c == ' ')
                ++indent;
            else if (c == '\t')
                indent += 4 - indent % 4;
            else
                break;
        }

        // Where the value text stops: the whitespace ahead of an inline comment,
        // or the end of the line.
        size_t end = line.size();
        for (size_t i = line.find_first_of("#;"); i != std::string_view::npos;
             i = line.find_first_of("#;", i + 1)) {
            if (i > 0 && (line[i - 1] == ' ' || line[i - 1] == '\t')) {
                end = i;
                break;
            }
        }
        while (end > 0 && std::isspace(static_cast<unsigned char>(line[end - 1])))
            --end;

        if (option_indent_ != std::string_view::npos && indent > option_indent_) {
            out.kind = LineKind::Continuation;
            out.value_begin = line.find_first_not_of(" \t");
            out.value_end = end;
        } else if (t[0] == '[') {
            out.kind = LineKind::Header;
            option_indent_ = std::string_view::npos;
        } else {
            out.kind = LineKind::Option;
            option_indent_ = indent;
            const size_t delim = line.find_first_of(":=");
            if (delim == std::string_view::npos || delim >= end) {
                out.key = t;
                return out;
            }
            out.key = tio::trim(line.substr(0, delim));
            size_t begin = delim + 1;
            while (begin < end && (line[begin] == ' ' || line[begin] == '\t'))
                ++begin;
            out.value_begin = begin;
            out.value_end = end;
        }
        return out;
    }

  private:
    size_t option_indent_ = std::string_view::npos;
};

/// `line` with its value span replaced, keeping the key, delimiter and comment.
std::string with_value(std::string_view line, const ConfigLine& parsed, const std::string& value) {
    std::string out(line.substr(0, parsed.value_begin));
    if (!out.empty() && (out.back() == ':' || out.back() == '='))
        out += ' ';
    out += value;
    out += line.substr(parsed.value_end);
    return out;
}

} // namespace

bool MoonrakerConfigManager::has_section(const std::string& content,
                                         const std::string& section_name) {
    const std::string target = "[" + section_name + "]";
    for (std::string_view sv : tio::lines(content)) {
        std::string line(sv);
        std::string t(helix::text_io::trim(line));
        if (t.empty() || t[0] == '#')
            continue;
        if (t == target)
            return true;
    }
    return false;
}

std::vector<std::string> MoonrakerConfigManager::list_sections(const std::string& content) {
    std::vector<std::string> sections;
    for (std::string_view sv : tio::lines(content)) {
        std::string line(sv);
        std::string t(helix::text_io::trim(line));
        if (t.size() < 2 || t[0] != '[' || t.back() != ']')
            continue;
        std::string name(helix::text_io::trim(t.substr(1, t.size() - 2)));
        if (!name.empty())
            sections.push_back(name);
    }
    return sections;
}

int MoonrakerConfigManager::select_primary_config_index(
    const std::vector<LoadedConfigFile>& files) {
    // Moonraker's root config is the file defining [server].
    for (size_t i = 0; i < files.size(); ++i) {
        if (files[i].filename.empty())
            continue;
        for (const auto& s : files[i].sections) {
            if (s == "server")
                return static_cast<int>(i);
        }
    }
    // No entry claimed [server] — fall back to the first usable entry, which is the
    // order Moonraker reports its config chain in.
    for (size_t i = 0; i < files.size(); ++i) {
        if (!files[i].filename.empty())
            return static_cast<int>(i);
    }
    return -1;
}

int MoonrakerConfigManager::select_root_config_index(const std::vector<LoadedConfigFile>& files) {
    // Moonraker records the file it was pointed at before descending into that
    // file's includes, so the chain always arrives root-first. Section contents
    // are deliberately not consulted: on COSMOS the root defines nothing at all,
    // and picking by [server] is precisely what selects the vendor file.
    for (size_t i = 0; i < files.size(); ++i) {
        if (!files[i].filename.empty())
            return static_cast<int>(i);
    }
    return -1;
}

std::vector<size_t>
MoonrakerConfigManager::find_files_defining_section(const std::vector<LoadedConfigFile>& files,
                                                    const std::string& section_name) {
    std::vector<size_t> hits;
    for (size_t i = 0; i < files.size(); ++i) {
        // A hit we cannot name is a hit we cannot address. Both index selectors above
        // skip these; returning one here would hand the caller a write target with no
        // path, and the in-place branch has no other source for one.
        if (files[i].filename.empty())
            continue;
        for (const auto& s : files[i].sections) {
            if (s == section_name) {
                hits.push_back(i);
                break;
            }
        }
    }
    return hits;
}

SectionMatchResult
MoonrakerConfigManager::classify_section_match(const std::string& content,
                                               const std::vector<std::string>& required) {
    SectionMatchResult r;
    r.total = required.size();
    for (const auto& name : required) {
        if (has_section(content, name))
            ++r.matched;
        else
            r.missing.push_back(name);
    }
    // An empty required list matches vacuously rather than dividing by zero.
    if (r.matched == r.total)
        r.verdict = SectionMatch::Match;
    else if (r.missing.size() <= drift_tolerance(r.total))
        r.verdict = SectionMatch::Drifted;
    else
        r.verdict = SectionMatch::Mismatch;
    return r;
}

MoonrakerConfigManager::CandidateGrade
MoonrakerConfigManager::grade_config_candidate(const std::string& content,
                                               const std::vector<std::string>& required_sections,
                                               bool in_place, bool speculative) {
    CandidateGrade g;
    g.match = classify_section_match(content, required_sections);

    bool mismatch = g.match.verdict == SectionMatch::Mismatch;
    g.drifted = g.match.verdict == SectionMatch::Drifted;

    // A guessed path may not lean on drift tolerance. Separately, the in-place
    // branch exists only because some file defines the section we are about to
    // rewrite, so a candidate without it is not that file whatever else matches.
    if (!mismatch && speculative && g.drifted)
        g.rejected_by = "its path was inferred, not derived, so it has to match "
                        "Moonraker's section list exactly";
    else if (!mismatch && in_place && !has_section(content, "spoolman"))
        g.rejected_by = "it does not define the [spoolman] section that selected it";

    if (!g.rejected_by.empty()) {
        mismatch = true;
        g.drifted = false;
    }
    g.accepted = !mismatch;
    return g;
}

ConfigPathInfo
MoonrakerConfigManager::config_path_from_relative(const std::string& filename,
                                                  const std::string& config_root_abs) {
    ConfigPathInfo info;
    std::string rel(helix::text_io::trim(filename));

    if (rel.empty()) {
        info.error = "Moonraker did not report the name of its configuration file.";
        return info;
    }
    if (rel[0] == '/') {
        // Moonraker falls back to the full absolute path for any file outside the root
        // config's own directory. Such a file is still reachable when it happens to sit
        // under the file manager's config root, so strip that root and carry on through
        // the relative logic below — which keeps the `..` and subdir handling.
        std::string root(helix::text_io::trim(config_root_abs));
        while (root.size() > 1 && root.back() == '/')
            root.pop_back();
        // The prefix must end on a path component boundary, or ".../config" would
        // swallow ".../config_backup/x.conf".
        const std::string prefix = (root == "/") ? root : root + "/";

        if (root.empty() || rel.compare(0, prefix.size(), prefix) != 0) {
            info.error = "Moonraker loads its config from the absolute path " + rel +
                         ", which is outside the writable config directory. HelixScreen cannot "
                         "edit it remotely — add the [spoolman] section by hand.";
            return info;
        }

        const std::string absolute = rel;
        rel = rel.substr(prefix.size());
        if (rel.empty()) {
            // The root directory itself, not a file inside it.
            info.error = "Moonraker reported a config path with no file name (" + absolute + ").";
            return info;
        }
    }
    // ".." would escape the config root; the file API rejects it and so do we.
    if (rel.find("..") != std::string::npos) {
        info.error = "Moonraker reported a config path outside the writable config "
                     "directory (" +
                     rel + "). Add the [spoolman] section by hand.";
        return info;
    }

    size_t last_slash = rel.rfind('/');
    if (last_slash == std::string::npos) {
        info.config_filename = rel;
    } else {
        info.upload_subdir = rel.substr(0, last_slash);
        info.config_filename = rel.substr(last_slash + 1);
    }

    if (info.config_filename.empty()) {
        info.error = "Moonraker reported a config path with no file name (" + rel + ").";
        info.upload_subdir.clear();
        return info;
    }

    info.uploadable = true;
    return info;
}

std::vector<std::string>
MoonrakerConfigManager::candidate_config_paths(const std::string& reported_filename,
                                               const std::string& config_root_abs) {
    std::vector<std::string> out;

    const std::string reported(helix::text_io::trim(reported_filename));
    if (reported.empty())
        return out;
    // A traversal is discarded whole rather than sanitised: there is no reading of
    // ".." that we want to turn into a path we then write to.
    if (reported.find("..") != std::string::npos)
        return out;

    auto add = [&out](const std::string& candidate) {
        if (candidate.empty() || candidate.front() == '/')
            return;
        if (std::find(out.begin(), out.end(), candidate) == out.end())
            out.push_back(candidate);
    };

    // Case 1: already the relative form the file API wants.
    if (reported.front() != '/') {
        add(reported);
        return out;
    }

    // Case 2: absolute, and inside the file manager's config root.
    std::string root(helix::text_io::trim(config_root_abs));
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();

    std::string abs = reported;
    while (abs.size() > 1 && abs.back() == '/')
        abs.pop_back();
    if (!root.empty() && abs == root)
        return out; // the config root directory itself, not a file inside it

    if (!root.empty()) {
        // The prefix must end on a component boundary, or ".../config" would
        // swallow ".../config_backup/x.conf".
        const std::string prefix = (root == "/") ? root : root + "/";
        if (reported.compare(0, prefix.size(), prefix) == 0) {
            add(reported.substr(prefix.size()));
            return out;
        }
    }

    // Case 3: absolute and outside the root. Moonraker may still be naming a file
    // the file manager serves under a different tree (AD5M). The tail after the
    // last "config/" component is the strongest guess, the basename the weakest.
    const std::string marker = "/config/";
    const size_t last = reported.rfind(marker);
    if (last != std::string::npos)
        add(reported.substr(last + marker.size()));

    const size_t slash = reported.rfind('/');
    if (slash != std::string::npos)
        add(reported.substr(slash + 1));

    return out;
}

bool MoonrakerConfigManager::candidates_are_speculative(const std::string& reported_filename,
                                                        const std::string& config_root_abs) {
    const std::string reported(helix::text_io::trim(reported_filename));

    // Nothing to grade: candidate_config_paths() returns an empty list for these, so
    // there is no candidate whose trustworthiness the caller could be asking about.
    if (reported.empty() || reported.find("..") != std::string::npos)
        return false;

    // Case 1: already relative — the file API takes it verbatim. Not a guess.
    if (reported.front() != '/')
        return false;

    std::string root(helix::text_io::trim(config_root_abs));
    while (root.size() > 1 && root.back() == '/')
        root.pop_back();
    if (root.empty())
        return true; // no root to strip against, so the tail is all we have

    std::string abs = reported;
    while (abs.size() > 1 && abs.back() == '/')
        abs.pop_back();
    if (abs == root)
        return false; // the root directory itself yields no candidates at all

    // Case 2: the root demonstrably contains it — the strip is derived, not guessed.
    const std::string prefix = (root == "/") ? root : root + "/";
    return reported.compare(0, prefix.size(), prefix) != 0;
}

std::string
MoonrakerConfigManager::add_section(const std::string& content, const std::string& section_name,
                                    const std::vector<std::pair<std::string, std::string>>& entries,
                                    const std::string& comment) {
    if (has_section(content, section_name))
        return content;

    std::string result = content;
    // Ensure content ends with a newline before appending
    if (!result.empty() && result.back() != '\n')
        result += '\n';

    result += '\n';
    if (!comment.empty())
        result += "# " + comment + "\n";
    result += "[" + section_name + "]\n";
    for (const auto& [key, value] : entries) {
        result += key + ": " + value + "\n";
    }
    return result;
}

std::string MoonrakerConfigManager::upsert_section(
    const std::string& content, const std::string& section_name,
    const std::vector<std::pair<std::string, std::string>>& entries, const std::string& comment) {
    // Section absent: fall back to plain append (also handles empty content).
    if (!has_section(content, section_name))
        return add_section(content, section_name, entries, comment);

    const std::string target = "[" + section_name + "]";
    std::vector<std::string> out;
    std::vector<bool> applied(entries.size(), false);

    bool in_section = false;
    bool section_done = false;
    // Index in `out` immediately after the section's last key line. New keys are
    // inserted here so they land with the section's other keys rather than after
    // any trailing blank lines or comments.
    size_t insert_at = 0;

    auto insert_missing = [&]() {
        std::vector<std::string> additions;
        for (size_t i = 0; i < entries.size(); ++i) {
            if (!applied[i])
                additions.push_back(entries[i].first + ": " + entries[i].second);
        }
        if (!additions.empty()) {
            out.insert(out.begin() + static_cast<std::ptrdiff_t>(insert_at), additions.begin(),
                       additions.end());
        }
    };

    ConfigLineScanner scanner;
    // Set while the lines that continue a replaced value are being dropped.
    bool replacing = false;

    for (std::string_view sv : tio::lines(content)) {
        std::string line(sv);
        std::string t(helix::text_io::trim(line));
        const ConfigLine parsed = scanner.read(line);

        if (!in_section && !section_done && parsed.kind == LineKind::Header && t == target) {
            in_section = true;
            out.push_back(line);
            insert_at = out.size();
            continue;
        }

        if (in_section) {
            // A new section header ends the target section.
            if (parsed.kind == LineKind::Header) {
                in_section = false;
                section_done = true;
                insert_missing();
                out.push_back(line);
                continue;
            }

            // Blank lines and comments are preserved but do not move the insert point.
            if (parsed.kind == LineKind::Skip) {
                out.push_back(line);
                continue;
            }

            if (parsed.kind == LineKind::Option) {
                replacing = false;
                for (size_t i = 0; i < entries.size(); ++i) {
                    if (applied[i] || parsed.value_begin == std::string_view::npos ||
                        entries[i].first != parsed.key)
                        continue;
                    out.push_back(with_value(line, parsed, entries[i].second));
                    applied[i] = true;
                    replacing = true;
                    break;
                }
                if (replacing) {
                    insert_at = out.size();
                    continue;
                }
            } else if (replacing) {
                continue;
            }

            // Unrelated key (or a non key/value line) inside the section: keep as-is.
            out.push_back(line);
            insert_at = out.size();
            continue;
        }

        out.push_back(line);
    }

    // Section ran to end of file — append any keys we never saw.
    if (in_section)
        insert_missing();

    std::string result;
    for (const auto& l : out)
        result += l + "\n";
    return result;
}

ConfigPathInfo
MoonrakerConfigManager::resolve_config_upload_location(const std::string& config_file_abs,
                                                       const std::string& data_path) {
    ConfigPathInfo info;

    std::string config_file(helix::text_io::trim(config_file_abs));
    std::string data(helix::text_io::trim(data_path));

    if (config_file.empty()) {
        info.error = "Moonraker did not report the path of its configuration file.";
        return info;
    }
    if (data.empty()) {
        info.error = "Moonraker did not report its data path.";
        return info;
    }

    // Strip trailing slashes so "/x/" and "/x" compare equal.
    while (data.size() > 1 && data.back() == '/')
        data.pop_back();

    // Split the config file into directory + base name.
    size_t last_slash = config_file.rfind('/');
    std::string config_dir =
        (last_slash == std::string::npos) ? "" : config_file.substr(0, last_slash);
    info.config_filename =
        (last_slash == std::string::npos) ? config_file : config_file.substr(last_slash + 1);

    // The file API's "config" root maps to <data_path>/config.
    const std::string config_root = data + "/config";

    if (config_dir == config_root) {
        info.uploadable = true;
        return info;
    }

    const std::string config_root_prefix = config_root + "/";
    if (config_dir.rfind(config_root_prefix, 0) == 0) {
        info.uploadable = true;
        info.upload_subdir = config_dir.substr(config_root_prefix.size());
        return info;
    }

    info.error = "Moonraker loads its config from " + config_file +
                 ", which is outside the writable config directory (" + config_root +
                 "). HelixScreen cannot edit it remotely — add the [spoolman] section by hand.";
    return info;
}

namespace {

/// `content` split at '\n', each line without its newline; `trailing_newline` says
/// whether the last line had one, so a join restores the bytes.
std::vector<std::string> split_lines(const std::string& content, bool& trailing_newline) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < content.size()) {
        const size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) {
            out.push_back(content.substr(pos));
            trailing_newline = false;
            return out;
        }
        out.push_back(content.substr(pos, nl - pos));
        pos = nl + 1;
    }
    trailing_newline = true;
    return out;
}

std::string join_lines(const std::vector<std::string>& lines, bool trailing_newline) {
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size() || trailing_newline)
            out += '\n';
    }
    return out;
}

/// A column-0 `[name]` header, trailing spaces, tabs and CR allowed.
bool is_header_for(const std::string& line, const std::string& section_name) {
    const std::string target = "[" + section_name + "]";
    if (line.compare(0, target.size(), target) != 0)
        return false;
    return line.find_first_not_of(" \t\r", target.size()) == std::string::npos;
}

/// The line that closes a switched-off section.
std::string switched_off_end(const std::string& section_name) {
    return std::string(MoonrakerConfigManager::kSwitchedOffPrefix) + "# end [" + section_name + "]";
}

/// An option line, as opposed to a blank or comment line.
bool is_option_line(const std::string& line) {
    const size_t first = line.find_first_not_of(" \t\r");
    return first != std::string::npos && line[first] != '#' && line[first] != ';';
}

} // namespace

std::string MoonrakerConfigManager::switch_section_off(const std::string& content,
                                                       const std::string& section_name) {
    bool trailing = true;
    std::vector<std::string> lines = split_lines(content, trailing);
    bool changed = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!is_header_for(lines[i], section_name))
            continue;
        size_t end = i + 1;
        while (end < lines.size() && (lines[end].empty() || lines[end][0] != '['))
            ++end;
        size_t last = i;
        for (size_t j = i; j < end; ++j)
            if (is_option_line(lines[j]))
                last = j;
        for (size_t j = i; j <= last; ++j)
            lines[j] = kSwitchedOffPrefix + lines[j];
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(last) + 1,
                     switched_off_end(section_name));
        changed = true;
        i = end; // the inserted end line shifted the section's end by one
    }
    return changed ? join_lines(lines, trailing) : content;
}

std::string MoonrakerConfigManager::switch_section_on(const std::string& content,
                                                      const std::string& section_name) {
    bool trailing = true;
    std::vector<std::string> lines = split_lines(content, trailing);
    const std::string prefix = kSwitchedOffPrefix;
    const std::string end_line = switched_off_end(section_name);
    std::vector<std::string> out;
    out.reserve(lines.size());
    bool changed = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        const bool off_header =
            line.rfind(prefix, 0) == 0 && is_header_for(line.substr(prefix.size()), section_name);
        if (!off_header) {
            out.push_back(line);
            continue;
        }
        // Ours only when every line to the end line carries the exact prefix and
        // none opens another section; anything else is left as written.
        size_t j = i + 1;
        while (j < lines.size() && lines[j] != end_line && lines[j].rfind(prefix, 0) == 0 &&
               lines[j].compare(prefix.size(), 1, "[") != 0)
            ++j;
        if (j >= lines.size() || lines[j] != end_line) {
            out.push_back(line);
            continue;
        }
        for (size_t k = i; k < j; ++k)
            out.push_back(lines[k].substr(prefix.size()));
        changed = true;
        i = j; // the end line goes
    }
    return changed ? join_lines(out, trailing) : content;
}

bool MoonrakerConfigManager::has_switched_off_section(const std::string& content,
                                                      const std::string& section_name) {
    return switch_section_on(content, section_name) != content;
}

std::string MoonrakerConfigManager::remove_section(const std::string& content,
                                                   const std::string& section_name) {
    if (!has_section(content, section_name))
        return content;

    const std::string target = "[" + section_name + "]";

    // Lines before target section (excluding its preceding comment block)
    std::vector<std::string> result_lines;
    // Pending lines that may be a comment block just before the target section
    std::vector<std::string> pending_comment;
    bool in_target = false;

    for (std::string_view sv : tio::lines(content)) {
        std::string line(sv);
        std::string t(helix::text_io::trim(line));

        if (in_target) {
            // Skip lines until the next section header
            if (!t.empty() && t[0] == '[') {
                in_target = false;
                // Start collecting this new section
                pending_comment.clear();
                result_lines.push_back(line);
            }
            // else: skip this line (it belongs to the removed section)
            continue;
        }

        // Detect target section header
        if (t == target) {
            in_target = true;
            // Discard any pending comment block that preceded this section
            pending_comment.clear();
            continue;
        }

        // Track comment lines as potentially belonging to the next section
        if (t.empty() || t[0] == '#') {
            pending_comment.push_back(line);
        } else {
            // Non-comment, non-target line: flush pending comments into result
            for (const auto& cl : pending_comment)
                result_lines.push_back(cl);
            pending_comment.clear();
            result_lines.push_back(line);
        }
    }

    // If we never entered the target, just flush pending (shouldn't happen due to has_section
    // check)
    if (!in_target) {
        for (const auto& cl : pending_comment)
            result_lines.push_back(cl);
    }
    // If we ended inside the target, discard pending_comment (already cleared when entering target)

    // Build result string, stripping trailing blank lines
    while (!result_lines.empty() && helix::text_io::trim(result_lines.back()).empty()) {
        result_lines.pop_back();
    }

    std::string result;
    for (const auto& l : result_lines) {
        result += l + "\n";
    }
    return result;
}

bool MoonrakerConfigManager::has_include_line(const std::string& moonraker_content,
                                              const std::string& include_target) {
    return has_section(moonraker_content, "include " + include_target);
}

std::string MoonrakerConfigManager::add_include_line(const std::string& moonraker_content,
                                                     const std::string& include_target) {
    if (has_include_line(moonraker_content, include_target))
        return moonraker_content;

    const std::string include_block = "[include " + include_target + "]\n\n";

    // Find the first non-comment section header and insert before it
    size_t pos = 0;
    for (std::string_view sv : tio::lines(moonraker_content)) {
        std::string line(sv);
        std::string t(helix::text_io::trim(line));
        if (!t.empty() && t[0] == '[') {
            // Insert before this section header
            std::string result = moonraker_content.substr(0, pos);
            result += include_block;
            result += moonraker_content.substr(pos);
            return result;
        }
        pos += line.size() + 1; // +1 for '\n'
    }

    // No section found — append
    std::string result = moonraker_content;
    if (!result.empty() && result.back() != '\n')
        result += '\n';
    result += include_block;
    return result;
}

std::string MoonrakerConfigManager::get_section_value(const std::string& content,
                                                      const std::string& section_name,
                                                      const std::string& key) {
    const std::string target_section = "[" + section_name + "]";
    bool in_section = false;
    bool found = false;
    std::string value;
    ConfigLineScanner scanner;

    for (std::string_view line : tio::lines(content)) {
        const ConfigLine parsed = scanner.read(line);
        if (parsed.kind == LineKind::Skip)
            continue;
        if (found && parsed.kind != LineKind::Continuation)
            break;

        if (parsed.kind == LineKind::Header) {
            in_section = (tio::trim(line) == target_section);
            continue;
        }

        if (parsed.kind == LineKind::Option) {
            found = in_section && parsed.value_begin != std::string_view::npos && parsed.key == key;
            if (!found)
                continue;
        } else if (!found) {
            continue;
        } else {
            value += '\n';
        }
        value += line.substr(parsed.value_begin, parsed.value_end - parsed.value_begin);
    }
    return std::string(tio::trim(value));
}

std::string MoonrakerConfigManager::set_existing_value(const std::string& content,
                                                       const std::string& section_name,
                                                       const std::string& key,
                                                       const std::string& value) {
    const std::string header = "[" + section_name + "]";
    int headers = 0;
    bool in_section = false;
    // Byte span of the first matching value, so a rewrite keeps the delimiter, the
    // inline comment and the line ending.
    size_t value_begin = std::string::npos;
    size_t value_end = 0;
    // The matched value runs on to further lines, so one span does not hold it.
    bool continued = false;
    bool at_match = false;
    ConfigLineScanner scanner;

    size_t pos = 0;
    while (pos < content.size()) {
        size_t eol = content.find('\n', pos);
        if (eol == std::string::npos)
            eol = content.size();
        const std::string_view line(content.data() + pos, eol - pos);
        const ConfigLine parsed = scanner.read(line);

        if (parsed.kind == LineKind::Continuation) {
            continued = continued || at_match;
        } else if (parsed.kind == LineKind::Header) {
            at_match = false;
            in_section = (tio::trim(line) == header);
            if (in_section)
                ++headers;
        } else if (parsed.kind == LineKind::Option) {
            at_match = in_section && value_begin == std::string::npos &&
                       parsed.value_begin != std::string_view::npos && parsed.key == key;
            if (at_match) {
                value_begin = pos + parsed.value_begin;
                value_end = pos + parsed.value_end;
            }
        }
        pos = eol + 1;
    }

    // Duplicate stanzas are the operator's to untangle: editing one of them guesses.
    if (headers != 1 || continued || value_begin == std::string::npos || value_begin == value_end)
        return content;
    if (content.compare(value_begin, value_end - value_begin, value) == 0)
        return content;
    std::string out = content;
    out.replace(value_begin, value_end - value_begin, value);
    return out;
}

std::string
MoonrakerConfigManager::find_section_file(const std::map<std::string, std::string>& files,
                                          const std::string& root_file,
                                          const std::string& section_name) {
    // Moonraker reads an included file where its [include] line stands, so a
    // file's sections either side of that line are read before and after it.
    std::vector<helix::system::ConfigSegment> order;
    (void)helix::system::resolve_active_files(files, root_file, 5, &order);
    std::string last;
    for (const auto& seg : order) {
        const auto it = files.find(seg.file);
        if (it != files.end() &&
            has_section(it->second.substr(seg.begin, seg.end - seg.begin), section_name))
            last = seg.file;
    }
    return last;
}

} // namespace helix
