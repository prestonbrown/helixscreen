// SPDX-License-Identifier: GPL-3.0-or-later

#include "hv/requests.h"
#include "json_utils.h"
#include "logging_init.h"
#include "system/debug_bundle_collector.h"
#include "system/log_collector.h"
#include "system/moonraker_local_probe.h"
#include "system/text_sanitizer.h"
#include "timezone_env.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <deque>
#include <fstream>
#include <optional>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>

using json = nlohmann::json;
namespace helix {

// Log tail — cascades file → syslog → journal (see helix::logs for ordering)

size_t DebugBundleCollector::resolve_log_tail_lines(int requested, size_t ring_capacity) {
    // logging_init's own floor (kMinRingLines). Used when there is no ring to
    // measure, so the file/syslog cascade still gets a bound rather than an
    // open-ended read.
    constexpr size_t kFallbackLogTailLines = 2000;

    if (requested > 0) {
        return static_cast<size_t>(requested);
    }
    return ring_capacity > 0 ? ring_capacity : kFallbackLogTailLines;
}

std::string DebugBundleCollector::collect_log_tail(int num_lines) {
    const size_t lines = resolve_log_tail_lines(num_lines, helix::logging::ring_buffer_capacity());

    // Sanitized here rather than at the call site so every consumer of the log
    // tail is covered. The ring captures at debug regardless of the user's
    // configured verbosity, so this text leaves the machine on every bundle.
    return sanitize_text_block(helix::logs::tail_best(static_cast<int>(lines)));
}

// Log meta — tells a bundle reader whether debug was being captured and where
// the log_tail actually came from. Cheap, no I/O, no network.

json DebugBundleCollector::collect_log_meta() {
    json meta;
    // The destination the persistent (file/syslog/journal/console) sinks write
    // to, and the level they run at. If level is "warn", the on-disk logs only
    // have WARN+; the ring buffer (below) is the only place debug survives.
    meta["target"] = helix::logging::effective_destination();
    meta["level"] = spdlog::level::to_string_view(helix::logging::effective_log_level()).data();
    meta["ring_lines"] = helix::logging::ring_buffer_capacity();

    // Where collect_log_tail() got its content. The ring buffer is preferred
    // when this process is alive; an empty ring (crash-reporter next boot)
    // falls through to the file/syslog/journal cascade.
    meta["log_tail_source"] =
        helix::logging::tail_ring_buffer(1).empty() ? "file_cascade" : "ring_buffer";
    return meta;
}

// Launcher log

std::string DebugBundleCollector::collect_launcher_log(const std::vector<std::string>& paths,
                                                       int max_lines) {
    helix::logs::TailSource source;
    std::string body = helix::logs::tail_file(paths, max_lines, &source);
    if (body.empty())
        return {};
    if (body.size() > kLauncherLogMaxBytes) {
        body.erase(0, body.size() - kLauncherLogMaxBytes);
        const size_t nl = body.find('\n');
        body = nl == std::string::npos ? std::string{} : body.substr(nl + 1);
    }
    return local_log_source_line(source.path, source.modified, std::time(nullptr)) + "\n" +
           sanitize_text_block(body);
}

// Klipper / Moonraker log tails (via HTTP Range for memory safety)

static bool is_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/// End of a Python bytes literal (b'...' or b"...") opening at `i`, or npos.
static size_t bytes_literal_end(const std::string& line, size_t i) {
    if (line[i] != 'b' || i + 1 >= line.size() || (line[i + 1] != '\'' && line[i + 1] != '"'))
        return std::string::npos;
    if (i > 0 && (std::isalnum(static_cast<unsigned char>(line[i - 1])) || line[i - 1] == '_'))
        return std::string::npos; // the tail of a word, not a literal
    const char quote = line[i + 1];
    for (size_t j = i + 2; j < line.size(); ++j) {
        if (line[j] == '\\')
            ++j;
        else if (line[j] == quote)
            return j + 1;
    }
    return std::string::npos;
}

/// A line's shape: every number folded to N, so repeats of one message collapse
/// and lines that differ only by numbers share a shape. "Stats 14645.9: ...
/// sysload=0.60" and "Stats 14646.9: ... sysload=0.58" both become "Stats N.N:
/// ... sysload=N.N".
/// A number runs on through hex digits (0x1a, 3f), and a Python bytes literal
/// folds whole, because serial-bus logging (a Creality CFS polls over RS-485)
/// prints a fresh payload on every line of otherwise identical chatter.
static std::string line_shape(const std::string& line) {
    std::string shape;
    shape.reserve(line.size());
    size_t i = 0;
    while (i < line.size()) {
        const size_t literal_end = bytes_literal_end(line, i);
        if (literal_end != std::string::npos) {
            shape += "b'N'";
            i = literal_end;
            continue;
        }
        const char c = line[i];
        if (c >= '0' && c <= '9') {
            shape += 'N';
            ++i;
            if (c == '0' && i < line.size() && (line[i] == 'x' || line[i] == 'X'))
                ++i;
            while (i < line.size() && is_hex_digit(line[i]))
                ++i;
            continue;
        }
        shape += c;
        ++i;
    }
    return shape;
}

/// Klipper's config dump markers (klippy/configfile.py, PrinterConfig::log_config).
/// The whole of printer.cfg is written between them on every start and on every
/// log rollover.
static constexpr const char* kKlipperConfigHeader = "===== Config file =====";
static constexpr const char* kKlipperConfigFooter = "=======================";

/// Klipper's per-second runtime stats line. Used as the discriminator for an
/// orphan footer: the config dump contains no line starting with "Stats " (the
/// dump indents every continuation with a tab, and config keys are lowercase),
/// while a live log window is saturated with them. Measured on Vger1700's
/// printer.log: 0 before the footer, 3284 after.
static constexpr const char* kKlipperStatsPrefix = "Stats ";

/// Positional backstop for a lone footer, used alongside the "no Stats yet"
/// rule above. Deliberately generous: a real AD5X+ZMOD dump is 6668 lines, so a
/// tight bound silently skips the elision whenever the fetch cuts near the top
/// of a dump. The Stats rule is what actually prevents over-reach; this only
/// caps the damage in a window that somehow contains no runtime output at all.
static constexpr size_t kOrphanFooterMaxIndex = 25000;

/// Drop Klipper's config dump(s) from a raw log window, in place.
///
/// Every line of printer.cfg is a distinct shape, so shape-collapse keeps all of
/// them and the dump crowds out the events the bundle was uploaded to explain.
/// It is not incidental: pressing "Restart Klipper" on HelixScreen's own Klipper
/// recovery dialog re-dumps the config, so the bundles most likely to carry a
/// shutdown are the ones most likely to have buried it.
///
/// Two shapes, both real:
///   - Paired: header and footer both in the window. Drop the span.
///   - Head-truncated: the fetch starts mid-dump, so only the footer survives.
///     This is what actually ships — all three AD5X bundles measured
///     (4QA7SZAM 84%, LYGVE39Y 63%, XSNN7PX5 58% of the payload) look like this,
///     and a paired-only rule would have recovered nothing from any of them.
///
/// A header with no footer is left alone: the dump runs past the end of the
/// window, and dropping to end-of-input would discard the newest lines, which is
/// where the shutdown lives.
static void strip_klipper_config_dumps(std::vector<std::string>& lines) {
    std::vector<std::string> out;
    out.reserve(lines.size());

    size_t header_at = std::string::npos; // index of an open, unterminated header
    size_t dumps_closed = 0;
    bool runtime_output_seen = false; // a "Stats " line means we are past any dump
    auto note_elision = [&out](size_t count) {
        if (count == 0)
            return;
        out.push_back("[helix] elided " + std::to_string(count) + " lines of Klipper config dump");
    };

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];

        if (header_at != std::string::npos) {
            if (line == kKlipperConfigFooter) {
                note_elision(i - header_at + 1);
                header_at = std::string::npos;
                ++dumps_closed;
            }
            continue; // inside the dump: header, body, and footer all go
        }

        if (line == kKlipperConfigHeader) {
            header_at = i;
            continue;
        }

        // Orphan footer: the byte-range fetch cut the header off mid-dump, so
        // everything before it is config body and goes with it. Three conditions
        // keep that from reaching across real content:
        //   - no dump has closed yet, so this stays a head-of-window rule;
        //   - no runtime "Stats " line has been seen, which is what actually
        //     distinguishes a cut-off dump from a stray rule line in a live log;
        //   - a generous positional backstop for a window with no runtime output.
        if (line == kKlipperConfigFooter && dumps_closed == 0 && !runtime_output_seen &&
            i <= kOrphanFooterMaxIndex) {
            out.clear();
            note_elision(i + 1);
            ++dumps_closed;
            continue;
        }

        if (!runtime_output_seen && line.rfind(kKlipperStatsPrefix, 0) == 0) {
            runtime_output_seen = true;
        }
        out.push_back(line);
    }

    // Header with no footer: the dump runs past the end of the window. Ship its
    // body rather than drop the newest lines, which is where the shutdown lives.
    if (header_at != std::string::npos) {
        out.insert(out.end(), lines.begin() + static_cast<std::ptrdiff_t>(header_at), lines.end());
    }

    lines = std::move(out);
}

std::string DebugBundleCollector::condense_klipper_log(const std::string& raw, int max_repeats,
                                                       int tail_lines) {
    std::vector<std::string> lines;
    {
        std::istringstream stream(raw);
        std::string line;
        while (std::getline(stream, line)) {
            lines.push_back(std::move(line));
        }
    }
    if (lines.empty()) {
        return {};
    }

    // Before shape-collapse: the dump is pure unique shapes, so it survives the
    // collapse intact and would spend the whole line budget on printer.cfg.
    strip_klipper_config_dumps(lines);
    if (lines.empty()) {
        return {};
    }

    const size_t keep_repeats = max_repeats < 0 ? 0 : static_cast<size_t>(max_repeats);
    const size_t keep_tail =
        std::min(lines.size(), tail_lines < 0 ? size_t{0} : static_cast<size_t>(tail_lines));
    const size_t cut = lines.size() - keep_tail; // [cut, end) ships verbatim

    // Pass 1: how often does each shape occur outside the verbatim tail?
    std::unordered_map<std::string, size_t> shape_total;
    for (size_t i = 0; i < cut; ++i) {
        shape_total[line_shape(lines[i])]++;
    }

    // Pass 2: for a shape that recurs more than keep_repeats times, keep only its
    // LAST keep_repeats occurrences — in place, so ordering is never disturbed.
    // Recent repeats beat old ones: the values near the failure are the ones
    // worth reading.
    std::unordered_map<std::string, size_t> shape_seen;
    std::string out;
    auto emit = [&out](const std::string& s) {
        if (!out.empty())
            out += '\n';
        out += s;
    };

    for (size_t i = 0; i < lines.size(); ++i) {
        if (i >= cut) { // verbatim tail: the shutdown dump lives here
            emit(lines[i]);
            continue;
        }
        const std::string shape = line_shape(lines[i]);
        const size_t total = shape_total[shape];
        if (total <= keep_repeats) {
            emit(lines[i]); // rare enough to be interesting on its own
            continue;
        }
        if (++shape_seen[shape] > total - keep_repeats) {
            emit(lines[i]);
        }
    }

    return out;
}

namespace {

/// @p t as "YYYY-MM-DDTHH:MM:SSZ".
std::string iso_utc(std::time_t t) {
    std::tm utc{};
    gmtime_r(&t, &utc);
    char when[32];
    std::strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return when;
}

/// The shared back half of every log tail: condense, keep the last
/// @p num_lines lines, scrub. Condensing runs BEFORE the line cap so the line
/// budget is spent on events rather than on Klipper's per-second Stats spam.
std::string shape_log_tail(std::string body, int num_lines, int condense_max_repeats,
                           const std::string& what) {
    if (condense_max_repeats > 0) {
        size_t raw_bytes = body.size();
        body = DebugBundleCollector::condense_klipper_log(body, condense_max_repeats);
        spdlog::debug("[DebugBundle] Condensed {} to {} bytes from {}", raw_bytes, body.size(),
                      what);
    }

    std::istringstream stream(body);
    std::deque<std::string> lines;
    std::string line;
    while (std::getline(stream, line)) {
        lines.push_back(std::move(line));
        if (static_cast<int>(lines.size()) > num_lines) {
            lines.pop_front();
        }
    }

    std::string joined;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0)
            joined += '\n';
        joined += lines[i];
    }
    return helix::sanitize_text_block(joined);
}

/// The last @p max_bytes of @p path, starting at a line boundary; "" when the
/// file cannot be read.
std::string read_file_tail_bytes(const std::string& path, size_t max_bytes) {
    std::ifstream f(path, std::ios::binary);
    if (!f.good())
        return {};
    f.seekg(0, std::ios::end);
    const std::streamoff size = f.tellg();
    if (size <= 0)
        return {};
    const std::streamoff start = size > static_cast<std::streamoff>(max_bytes)
                                     ? size - static_cast<std::streamoff>(max_bytes)
                                     : 0;
    f.seekg(start);
    std::string body(static_cast<size_t>(size - start), '\0');
    f.read(body.data(), static_cast<std::streamsize>(body.size()));
    body.resize(static_cast<size_t>(f.gcount()));
    if (start > 0) {
        const size_t nl = body.find('\n');
        body = nl == std::string::npos ? std::string{} : body.substr(nl + 1);
    }
    return body;
}

} // namespace

std::string DebugBundleCollector::fetch_log_tail(const std::string& base_url,
                                                 const std::string& endpoint, int num_lines,
                                                 int tail_bytes, int condense_max_repeats,
                                                 int* raw_bytes_out) {
    if (raw_bytes_out)
        *raw_bytes_out = 0;
    try {
        auto req = std::make_shared<HttpRequest>();
        req->method = HTTP_GET;
        req->url = base_url + endpoint;
        req->timeout = 15;

        // Request only the last chunk using HTTP Range
        // "bytes=-N" means "last N bytes of the file"
        req->headers["Range"] = "bytes=-" + std::to_string(tail_bytes);

        auto resp = requests::request(req);
        if (!resp) {
            spdlog::debug("[DebugBundle] No response fetching {}", endpoint);
            return {};
        }

        int status = static_cast<int>(resp->status_code);

        // 206 = partial content (range honored), 200 = full file (range not supported)
        if (status == 200) {
            if (resp->body.size() > 5 * 1024 * 1024) {
                spdlog::warn("[DebugBundle] {} is too large ({} bytes), skipping", endpoint,
                             resp->body.size());
                return {};
            }
        } else if (status == 416) {
            // Range not satisfiable (file smaller than requested range) — retry without Range
            spdlog::debug("[DebugBundle] 416 for {}, retrying without Range header", endpoint);
            auto retry_req = std::make_shared<HttpRequest>();
            retry_req->method = HTTP_GET;
            retry_req->url = base_url + endpoint;
            retry_req->timeout = 15;
            resp = requests::request(retry_req);
            if (!resp)
                return {};
            status = static_cast<int>(resp->status_code);
            if (status < 200 || status >= 300)
                return {};
            // Small file — no size concern, fall through to line parsing
        } else if (status != 206) {
            spdlog::debug("[DebugBundle] HTTP {} fetching {}", status, endpoint);
            return {};
        }

        std::string body = std::move(resp->body);

        // Report the fetched size before any condensing: this is what the caller
        // compares against tail_bytes to decide whether the window was actually
        // spent. Measured here rather than on the return value, which condensing
        // shrinks ~10x and which would make "the log filled its budget" never true.
        if (raw_bytes_out)
            *raw_bytes_out = static_cast<int>(body.size());

        // If we got a partial response (206), the first line is likely truncated -- drop it
        if (status == 206) {
            size_t nl = body.find('\n');
            body = (nl == std::string::npos) ? std::string{} : body.substr(nl + 1);
        }

        spdlog::debug("[DebugBundle] Fetched {} bytes from {} (HTTP {})", body.size(), endpoint,
                      status);
        return shape_log_tail(std::move(body), num_lines, condense_max_repeats, endpoint);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Exception fetching {}: {}", endpoint, e.what());
        return {};
    }
}

// Both log collectors fetch through Moonraker, which is unavailable in exactly
// the case where these logs matter most: AD5X bundles TAU4PW4H / 865DXBQ7 carry
// no klipper_log and no moonraker_log because the HTTP endpoint serving them was
// refused, while both files sat on the local disk the whole time. moonraker.log
// in particular is the one artefact that would say why Moonraker stopped.
std::string DebugBundleCollector::collect_local_log_tail(const std::string& log_name, int num_lines,
                                                         int condense_max_repeats,
                                                         LogOrigin* origin,
                                                         const LogLocator& locate) {
    // A remote printer's logs are not on our disk, and reading a same-named file
    // here would attribute this machine's logs to the printer.
    if (!locate && !moonraker_on_this_host())
        return {};

    const auto paths =
        locate
            ? locate(log_name)
            : helix::diag::candidate_log_paths(helix::diag::find_moonraker_processes(), log_name);
    if (paths.empty()) {
        spdlog::debug("[DebugBundle] No local path found for {} (no daemon argv to derive it from)",
                      log_name);
        return {};
    }

    helix::logs::TailSource source;
    std::string body = helix::logs::tail_file(paths, num_lines, &source);
    if (body.empty())
        return {};
    spdlog::info("[DebugBundle] Read {} from local disk ({} candidate path(s))", log_name,
                 paths.size());
    // Defaults, as at the HTTP call site: the second parameter is max_repeats,
    // not a line count.
    if (condense_max_repeats > 0)
        body = condense_klipper_log(body, condense_max_repeats);
    if (origin != nullptr)
        *origin = LogOrigin{"local", source.path, source.modified};
    return local_log_source_line(source.path, source.modified, std::time(nullptr)) + "\n" +
           sanitize_text_block(body);
}

std::string DebugBundleCollector::local_log_source_line(const std::string& path,
                                                        std::time_t modified, std::time_t now) {
    const std::string when = iso_utc(modified);
    const long long age = static_cast<long long>(now) - static_cast<long long>(modified);
    std::string age_text;
    if (age < 0) {
        age_text = "after this bundle's clock";
    } else if (age < 3600) {
        age_text = fmt::format("{} min before this bundle", age / 60);
    } else if (age < 172800) {
        age_text = fmt::format("{} h before this bundle", age / 3600);
    } else {
        age_text = fmt::format("{} days before this bundle", age / 86400);
    }
    return fmt::format("[read from local disk: {}, last written {} ({})]", path, when, age_text);
}

std::string DebugBundleCollector::pick_rotated_sibling(const std::vector<LogFileEntry>& listing,
                                                       const std::vector<std::string>& stems) {
    const LogFileEntry* best = nullptr;

    for (const auto& e : listing) {
        // Root-level only. A nested "mod/init.log.1" is another component's file
        // even when the basename would match.
        if (e.path.find('/') != std::string::npos)
            continue;

        for (const auto& stem : stems) {
            // Exactly "<stem>." + a non-empty suffix. The trailing dot is what
            // keeps "printer.log" from claiming "printer.log_backup.1" or
            // "printer.logger.2", and requiring a suffix excludes the active file.
            if (e.path.size() <= stem.size() + 1)
                continue;
            if (e.path.compare(0, stem.size(), stem) != 0 || e.path[stem.size()] != '.')
                continue;

            if (best == nullptr || e.modified > best->modified)
                best = &e;
            break;
        }
    }

    return best ? best->path : std::string{};
}

std::vector<DebugBundleCollector::LogFileEntry>
DebugBundleCollector::fetch_log_listing(const std::string& base_url) {
    std::vector<LogFileEntry> out;
    if (base_url.empty())
        return out;

    try {
        auto resp = moonraker_get(base_url, "/server/files/list?root=logs");
        const json* items = helix::json_util::find_array(resp, "result");
        if (!items)
            return out;

        for (const auto& item : *items) {
            auto path = helix::json_util::read_field<std::string>(item, "path");
            if (!path)
                continue;
            LogFileEntry e;
            e.path = std::move(*path);
            if (auto size = helix::json_util::read_field<uint64_t>(item, "size"))
                e.size = *size;
            if (auto modified = helix::json_util::read_field<double>(item, "modified"))
                e.modified = *modified;
            out.push_back(std::move(e));
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] Log listing failed: {}", e.what());
    }
    return out;
}

/// Prepend the newest rotated predecessor when the active log is too short to
/// have used its byte budget.
///
/// The predicate is the point: if the active log already fills the window we
/// were willing to spend, it reaches as far back as we can afford and there is
/// nothing to gain. It is only when the active log is SHORT that the window has
/// unspent room — and a short active log is exactly the fingerprint of the case
/// that burned us, a restart or reboot after the incident. So the extra GET
/// costs nothing in the common case and fires precisely when the evidence has
/// moved next door.
///
/// `active_raw_bytes` must be the PRE-CONDENSE fetch size. Measuring
/// active_body.size() instead compares a condensed body (~340 KB) against a raw
/// budget (4 MiB), so the predicate is true for every log that ever existed and
/// the "cheap in the common case" branch becomes a second multi-MiB GET plus a
/// second full condense pass on every bundle — on the 473 MB devices this code
/// exists to serve.
std::string DebugBundleCollector::prepend_rotated_predecessor(const std::string& base_url,
                                                              const std::vector<std::string>& stems,
                                                              const std::string& active_body,
                                                              int active_raw_bytes, int tail_bytes,
                                                              int num_lines,
                                                              int condense_max_repeats) {
    const auto used = active_raw_bytes;
    if (used >= tail_bytes)
        return active_body; // window already spent; nothing older is affordable

    auto listing = fetch_log_listing(base_url);
    const std::string sibling = pick_rotated_sibling(listing, stems);
    if (sibling.empty())
        return active_body;

    const int remaining = tail_bytes - used;
    auto older = fetch_log_tail(base_url, "/server/files/logs/" + sibling, num_lines, remaining,
                                condense_max_repeats);
    if (older.empty())
        return active_body;

    spdlog::info("[DebugBundle] Active log short ({} B); prepended {} ({} B)", used, sibling,
                 older.size());
    // Older first: the two halves are contiguous in time, and a reader scanning
    // downward should move forward through the incident, not backward.
    return older + "\n[helix] ---- rotated boundary: " + sibling +
           " above, active log below ----\n" + active_body;
}

std::string DebugBundleCollector::collect_klipper_log_tail(int num_lines, LogOrigin* origin,
                                                           const LogLocator& locate) {
    const std::string base_url = locate ? std::string{} : get_moonraker_url();
    if (base_url.empty())
        return collect_local_log_tail("klippy.log", num_lines, kKlipperCondenseMaxRepeats, origin,
                                      locate);
    int raw_bytes = 0;
    auto body = fetch_log_tail(base_url, "/server/files/klippy.log", num_lines, kKlipperTailBytes,
                               kKlipperCondenseMaxRepeats, &raw_bytes);
    if (body.empty())
        return collect_local_log_tail("klippy.log", num_lines, kKlipperCondenseMaxRepeats, origin);

    // klippy.log is the fragile one. Klipper's handler rotates on a clock jump,
    // and an RTC-less printer jumps its clock on every boot — Vger1700's device
    // carried both printer.log.1970-01-01 and printer.log.2025-12-31 as proof.
    // "klippy.log" is a Moonraker alias; on AD5M/AD5X the real file is
    // printer.log, so rotations must be matched under both names.
    static const std::vector<std::string> kStems = {"klippy.log", "printer.log"};

    std::time_t served_modified = 0;
    for (const auto& e : fetch_log_listing(base_url)) {
        if (std::find(kStems.begin(), kStems.end(), e.path) != kStems.end()) {
            served_modified = static_cast<std::time_t>(e.modified);
            break;
        }
    }

    // Moonraker serves <its data dir>/logs/klippy.log, but Klippy writes
    // wherever its -l points. When the running klippy.py's own file is newer,
    // the served copy is some earlier session's and the live one is the evidence.
    if (moonraker_on_this_host()) {
        const std::string live = live_klippy_log_path(helix::diag::find_moonraker_processes());
        struct ::stat st {};
        if (!live.empty() && ::stat(live.c_str(), &st) == 0 && st.st_size > 0 &&
            prefer_live_klippy_log(st.st_mtime, served_modified)) {
            std::string raw = read_file_tail_bytes(live, kKlipperTailBytes);
            if (!raw.empty()) {
                spdlog::info("[DebugBundle] Reading the running Klippy's log {} instead of "
                             "Moonraker's klippy.log",
                             live);
                if (origin != nullptr)
                    *origin = LogOrigin{"local", live, st.st_mtime};
                const std::string served_when = served_modified > 0
                                                    ? iso_utc(served_modified)
                                                    : std::string("at an unknown time");
                return local_log_source_line(live, st.st_mtime, std::time(nullptr)) +
                       "\n[helix] the running klippy.py logs to this file (its -l argument); "
                       "Moonraker's klippy.log was last written " +
                       served_when + "\n" +
                       shape_log_tail(std::move(raw), num_lines, kKlipperCondenseMaxRepeats, live);
            }
        }
    }

    if (origin != nullptr)
        *origin = LogOrigin{"moonraker", "", served_modified};
    return prepend_rotated_predecessor(base_url, kStems, body, raw_bytes, kKlipperTailBytes,
                                       num_lines, kKlipperCondenseMaxRepeats);
}

std::string DebugBundleCollector::live_klippy_log_path(const std::vector<diag::ProcMatch>& procs) {
    for (const auto& p : procs) {
        if (p.cmdline.find("klippy.py") == std::string::npos)
            continue;
        const std::string log_file = diag::parse_log_hints(p.cmdline).log_file;
        // Relative paths resolve against Klippy's cwd, which we cannot see.
        if (!log_file.empty() && log_file.front() == '/')
            return log_file;
    }
    return {};
}

bool DebugBundleCollector::prefer_live_klippy_log(std::time_t live_modified,
                                                  std::time_t served_modified) {
    if (served_modified <= 0)
        return true;
    return static_cast<long long>(live_modified) >
           static_cast<long long>(served_modified) + kLogStaleSlackS;
}

namespace {

/// "YYYY-MM-DD HH:MM:SS" at the start of @p s, as written; "" otherwise.
std::string leading_iso_stamp(std::string_view s) {
    if (s.size() < 19)
        return {};
    static constexpr const char* kShape = "dddd-dd-dd dd:dd:dd";
    for (size_t i = 0; i < 19; ++i) {
        const char c = s[i];
        const char want = kShape[i];
        if (want == 'd' ? !std::isdigit(static_cast<unsigned char>(c))
                        : (c != want && !(i == 10 && c == 'T')))
            return {};
    }
    std::string out(s.substr(0, 19));
    out[10] = ' ';
    return out;
}

/// Python's time.asctime() ("Mon Aug 17 17:46:01 2026") as "YYYY-MM-DD HH:MM:SS".
std::string asctime_to_iso(const std::string& s) {
    static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char wday[4] = {}, mon[4] = {};
    int day = 0, hh = 0, mm = 0, ss = 0, year = 0;
    if (std::sscanf(s.c_str(), "%3s %3s %d %d:%d:%d %d", wday, mon, &day, &hh, &mm, &ss, &year) !=
        7)
        return {};
    for (int m = 0; m < 12; ++m) {
        if (std::string_view(mon) == kMonths[m])
            return fmt::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", year, m + 1, day, hh, mm, ss);
    }
    return {};
}

/// The parsed wall-clock stamp as Unix seconds in the zone @p posix_tz
/// describes; 0 if either is unreadable.
std::time_t zone_stamp_to_time(const std::string& stamp, const char* posix_tz) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (std::sscanf(stamp.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6)
        return 0;
    const auto t = helix::timezone_env::posix_local_to_utc(posix_tz, y, mo, d, h, mi, s);
    return t && *t > 0 ? static_cast<std::time_t>(*t) : 0;
}

/// Lines of @p text, newest first.
template <typename Fn> void for_each_line_backward(const std::string& text, Fn&& fn) {
    size_t end = text.size();
    while (end > 0) {
        const size_t nl = text.rfind('\n', end - 1);
        const size_t begin = nl == std::string::npos ? 0 : nl + 1;
        if (fn(std::string_view(text).substr(begin, end - begin)))
            return;
        if (nl == std::string::npos)
            return;
        end = nl;
    }
}

} // namespace

std::string DebugBundleCollector::last_klippy_log_stamp(const std::string& log) {
    static const std::vector<std::string> kMarkers = {"Start printer at ", "Log rollover at "};
    std::string found;
    for_each_line_backward(log, [&](std::string_view line) {
        if (auto iso = leading_iso_stamp(line); !iso.empty()) {
            found = iso;
            return true;
        }
        for (const auto& marker : kMarkers) {
            const size_t at = line.find(marker);
            if (at == std::string_view::npos)
                continue;
            if (auto iso = asctime_to_iso(std::string(line.substr(at + marker.size())));
                !iso.empty()) {
                found = iso;
                return true;
            }
        }
        return false;
    });
    return found;
}

std::time_t DebugBundleCollector::last_klippy_connection(const std::string& moonraker_log,
                                                         const std::vector<JournalEntry>& journal,
                                                         const char* moonraker_posix_tz,
                                                         std::string* from, std::time_t not_after) {
    std::time_t best = 0;
    std::string best_from;

    // Moonraker stamps its log in its host's zone, which is not the zone the
    // screen shows once the user picks one.
    if (moonraker_posix_tz != nullptr) {
        for_each_line_backward(moonraker_log, [&](std::string_view line) {
            if (line.find("Klippy Connection Established") == std::string_view::npos)
                return false;
            std::time_t t = zone_stamp_to_time(leading_iso_stamp(line), moonraker_posix_tz);
            if (not_after > 0 && t > not_after) {
                spdlog::warn("[DebugBundle] moonraker.log's last Klippy connection reads after "
                             "this bundle; its zone is not the host's, so it is not used");
                t = 0;
            }
            if (t > 0) {
                best = t;
                best_from = "moonraker.log";
            }
            return true;
        });
    }

    for (const auto& e : journal) {
        if (e.kind != journal_kind::kReady)
            continue;
        const auto t = static_cast<std::time_t>(e.time);
        if (t > best) {
            best = t;
            best_from = "event_journal";
        }
    }

    if (from != nullptr)
        *from = best_from;
    return best;
}

std::time_t
DebugBundleCollector::klippy_connected_for_bundle(const std::string& moonraker_log,
                                                  const std::vector<JournalEntry>& journal,
                                                  bool moonraker_same_host, std::time_t bundle_time,
                                                  std::string* from, const char* localtime_path) {
    const std::optional<std::string> zone =
        moonraker_same_host ? helix::timezone_env::host_log_posix_tz(localtime_path) : std::nullopt;
    return last_klippy_connection(moonraker_log, journal, zone ? zone->c_str() : nullptr, from,
                                  bundle_time > 0 ? bundle_time + kLogStaleSlackS : 0);
}

json DebugBundleCollector::assess_klipper_log(const LogOrigin& origin,
                                              const std::string& last_stamp,
                                              std::time_t klippy_connected_at,
                                              const std::string& connected_from) {
    json meta;
    meta["source"] = origin.source;
    if (!origin.path.empty())
        meta["path"] = sanitize_value(origin.path);
    meta["modified"] = origin.modified > 0 ? json(iso_utc(origin.modified)) : json(nullptr);
    meta["last_stamp"] = last_stamp.empty() ? json(nullptr) : json(last_stamp);
    if (klippy_connected_at > 0) {
        meta["klippy_connected_at"] = iso_utc(klippy_connected_at);
        meta["klippy_connected_from"] = connected_from;
    } else {
        meta["klippy_connected_at"] = nullptr;
    }
    if (origin.modified > 0 && klippy_connected_at > 0) {
        meta["stale"] = static_cast<long long>(origin.modified) + kLogStaleSlackS <
                        static_cast<long long>(klippy_connected_at);
    } else {
        meta["stale"] = nullptr;
    }
    return meta;
}

std::string DebugBundleCollector::stale_klipper_log_banner(const json& meta) {
    const json* stale = helix::json_util::find_member(meta, "stale");
    if (stale == nullptr || !stale->is_boolean() || !stale->get<bool>())
        return {};
    return fmt::format(
        "[helix] STALE: this klippy.log was last written {}, before Klippy's latest connection "
        "at {} ({}). It does not cover the running Klippy session.",
        helix::json_util::safe_string(meta, "modified"),
        helix::json_util::safe_string(meta, "klippy_connected_at"),
        helix::json_util::safe_string(meta, "klippy_connected_from"));
}

std::string DebugBundleCollector::fetch_klipper_log_window(int tail_bytes) {
    const std::string base_url = get_moonraker_url();
    if (base_url.empty()) {
        return {};
    }
    // The line cap only backstops the byte window: a reader of shutdowns needs
    // every Stats line in it.
    constexpr int kWindowMaxLines = 1 << 20;
    return fetch_log_tail(base_url, "/server/files/klippy.log", kWindowMaxLines, tail_bytes);
}

std::string DebugBundleCollector::collect_moonraker_log_tail(int num_lines,
                                                             const LogLocator& locate) {
    // The log is condensed and fetched over a wide window: the condenser is shape-based rather than
    // Klipper-specific, so it collapses moonraker's log_request() padding just as well (1524 KiB of
    // a real file down to 240 KiB), and once the payload shrinks a bigger fetch costs little.
    // Measured on Vger1700's logs, 512 KiB reached 7656 lines for 167 KB shipped; 2 MiB reached all
    // 23862 for 240 KB.
    //
    // This matters more than the klippy budget does. moonraker.log carries the only
    // record of the gcode queue stalling (klippy_connection.wait() pending ages) and
    // the only host-CPU trace across a shutdown (proc_stats), it timestamps in wall
    // clock rather than uptime seconds, it sees every client rather than just us,
    // and it outlives the Klipper tree: on LYGVE39Y a rollback to Klipper 12 took
    // klippy.log with it while moonraker.log kept the whole incident.
    const std::string base_url = locate ? std::string{} : get_moonraker_url();
    if (base_url.empty())
        return collect_local_log_tail("moonraker.log", num_lines, kMoonrakerCondenseMaxRepeats,
                                      nullptr, locate);
    int raw_bytes = 0;
    auto body = fetch_log_tail(base_url, "/server/files/moonraker.log", num_lines,
                               kMoonrakerTailBytes, kMoonrakerCondenseMaxRepeats, &raw_bytes);
    if (body.empty())
        return collect_local_log_tail("moonraker.log", num_lines, kMoonrakerCondenseMaxRepeats);

    static const std::vector<std::string> kStems = {"moonraker.log"};
    return prepend_rotated_predecessor(base_url, kStems, body, raw_bytes, kMoonrakerTailBytes,
                                       num_lines, kMoonrakerCondenseMaxRepeats);
}

// Log tail from explicit paths (used by tests to pin path resolution order)

std::string DebugBundleCollector::collect_log_tail_from_paths(const std::vector<std::string>& paths,
                                                              int num_lines) {
    return helix::logs::tail_file(paths, num_lines);
}

} // namespace helix
