// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend.h"
#include "app_globals.h"
#include "host_identity.h"
#include "hv/requests.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_config_includes.h"
#include "platform_info.h"
#include "platform_table.h"
#include "system/debug_bundle_collector.h"
#include "system/moonraker_local_probe.h"
#include "system/text_sanitizer.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <functional>
#include <set>

using json = nlohmann::json;
namespace helix {

// Moonraker REST collection

namespace {
std::string s_moonraker_url;
}

void DebugBundleCollector::use_moonraker_url(const std::string& url) {
    s_moonraker_url = url;
}

std::string DebugBundleCollector::get_moonraker_url() {
    auto* api = get_moonraker_api();
    if (!api)
        return s_moonraker_url;
    return api->get_http_base_url();
}

namespace {

// Result of a raw HTTP GET. status==0 means the request never produced a
// response (network failure, timeout, or hv exception); callers should treat
// that as a hard failure distinct from an HTTP error code.
struct RawHttpResult {
    int status = 0;
    std::string body;
};

// Shared HTTP-GET primitive used by moonraker_get() (JSON) and platform-file
// fetchers (TEXT). Joins base + endpoint with a single slash if neither side
// supplies one, so callers can pass either form. Never throws.
RawHttpResult http_get_raw(const std::string& base_url, const std::string& endpoint,
                           int timeout_sec) {
    RawHttpResult result;
    if (base_url.empty()) {
        return result;
    }
    std::string url = base_url;
    if (!endpoint.empty() && endpoint[0] != '/' && !url.empty() && url.back() != '/') {
        url += '/';
    }
    url += endpoint;

    try {
        auto req = std::make_shared<HttpRequest>();
        req->method = HTTP_GET;
        req->url = url;
        req->timeout = timeout_sec;

        auto resp = requests::request(req);
        if (!resp) {
            return result;
        }
        result.status = static_cast<int>(resp->status_code);
        result.body = std::move(resp->body);
    } catch (const std::exception&) {
        // status stays 0 — caller treats as network failure.
    }
    return result;
}

} // namespace

bool DebugBundleCollector::moonraker_on_this_host() {
    std::string host;
    uint16_t port = helix::kDefaultMoonrakerPort;
    return helix::diag::split_host_port(get_moonraker_url(), host, port) &&
           helix::is_moonraker_on_same_host(host);
}

json DebugBundleCollector::moonraker_get(const std::string& base_url, const std::string& endpoint,
                                         int timeout_sec) {
    if (base_url.empty()) {
        return json{{"error", "Moonraker not connected"}};
    }

    auto raw = http_get_raw(base_url, endpoint, timeout_sec);
    if (raw.status == 0) {
        return json{{"error", "No response from " + endpoint}};
    }
    if (raw.status < 200 || raw.status >= 300) {
        return json{{"error", "HTTP " + std::to_string(raw.status) + " from " + endpoint}};
    }
    try {
        return json::parse(raw.body);
    } catch (const json::parse_error& e) {
        return json{{"error", "JSON parse error from " + endpoint + ": " + e.what()}};
    }
}

std::string
DebugBundleCollector::printer_objects_query(const std::vector<std::string>& extra_objects) {
    std::string query = "/printer/objects/query"
                        "?heater_bed&extruder&print_stats&toolhead&motion_report"
                        "&fan&display_status&virtual_sdcard";
    for (const auto& obj : extra_objects) {
        query += "&";
        query += obj;
    }
    return query;
}

json DebugBundleCollector::collect_moonraker_info(const PrinterSnapshot& snap,
                                                  const json& object_list) {
    json mr;
    std::string base_url = get_moonraker_url();

    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping moonraker info");
        mr["server_info"] = json{{"error", "Not connected"}};
        mr["printer_info"] = json{{"error", "Not connected"}};
        mr["system_info"] = json{{"error", "Not connected"}};
        mr["printer_state"] = json{{"error", "Not connected"}};
        mr["klipper_status"] = json{{"error", "Not connected"}};
        mr["update_status"] = json{{"error", "Not connected"}};
        mr["config"] = json{{"error", "Not connected"}};
        return mr;
    }

    spdlog::info("[DebugBundle] Collecting Moonraker info from {}", base_url);

    // Server info — version, components, klippy state
    try {
        mr["server_info"] = sanitize_json(moonraker_get(base_url, "/server/info"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] server_info collection failed: {}", e.what());
        mr["server_info"] = json{{"error", e.what()}};
    }

    // Printer info — hostname, klipper version, state
    try {
        mr["printer_info"] = sanitize_json(moonraker_get(base_url, "/printer/info"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] printer_info collection failed: {}", e.what());
        mr["printer_info"] = json{{"error", e.what()}};
    }

    // System info — OS, CPU, memory, network (heavy sanitization for MACs/IPs)
    try {
        mr["system_info"] = sanitize_json(moonraker_get(base_url, "/machine/system_info"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] system_info collection failed: {}", e.what());
        mr["system_info"] = json{{"error", e.what()}};
    }

    // Current printer state — temps, positions, fans, print progress, plus
    // the firmware's mains monitor when it publishes one: present-mains state
    // (voltage_type, duty_percent) is diagnostic data a support bundle wants.
    try {
        mr["printer_state"] = sanitize_json(
            moonraker_get(base_url, printer_objects_query(snap.mains_status_objects)));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] printer_state collection failed: {}", e.what());
        mr["printer_state"] = json{{"error", e.what()}};
    }

    // Everything else cheap that triage keeps asking for, limited to what this
    // printer publishes so the query names no object it would answer empty.
    try {
        mr["klipper_status"] = collect_klipper_status(base_url, object_list);
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] klipper_status collection failed: {}", e.what());
        mr["klipper_status"] = json{{"error", e.what()}};
    }

    // Installed versions and commits of every managed repo (klipper, plugins
    // such as klipper_openams). Moonraker answers from its cache; no refresh.
    try {
        mr["update_status"] =
            bound_response(moonraker_get(base_url, "/machine/update/status"), "version_info");
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] update_status collection failed: {}", e.what());
        mr["update_status"] = json{{"error", e.what()}};
    }

    try {
        mr["config"] = sanitize_json(moonraker_get(base_url, "/server/config"));
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] config collection failed: {}", e.what());
        mr["config"] = json{{"error", e.what()}};
    }

    return mr;
}

json DebugBundleCollector::collect_moonraker_local_probe() {
    json probe;

    // The endpoint comes from the API's base URL, NOT from Config: this runs on
    // HttpExecutor::slow() and Config is main-thread-only (see the note in
    // collect_update_info()). get_moonraker_url() is the same accessor
    // collect_moonraker_info() already uses from this thread.
    std::string host;
    uint16_t port = helix::kDefaultMoonrakerPort;
    const std::string base_url = get_moonraker_url();
    if (!helix::diag::split_host_port(base_url, host, port)) {
        probe["probed"] = false;
        probe["reason"] = "no moonraker endpoint configured";
        return probe;
    }

    const bool same_host = helix::is_moonraker_on_same_host(host);
    probe["same_host"] = same_host;
    probe["port"] = port;
    if (!same_host) {
        // Deliberately no listener/process data: those would describe THIS
        // machine, and a reader would take them for the printer's.
        return probe;
    }

    try {
        const auto listeners = helix::diag::listeners_on_port(port);
        probe["listening"] = !listeners.empty();
        json addrs = json::array();
        for (const auto& a : listeners) {
            addrs.push_back(a);
        }
        probe["listen_addrs"] = addrs;
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] listener probe failed: {}", e.what());
        probe["listen_error"] = e.what();
    }

    try {
        const auto procs = helix::diag::find_moonraker_processes();
        json arr = json::array();
        for (const auto& p : procs) {
            arr.push_back(json{{"pid", p.pid}, {"cmdline", sanitize_value(p.cmdline)}});
        }
        probe["processes"] = arr;
        probe["process_count"] = static_cast<int>(procs.size());
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] process probe failed: {}", e.what());
        probe["process_error"] = e.what();
    }

    return probe;
}

// Filament system info (AFC, Happy Hare, ACE, Spoolman, tool changers)

json DebugBundleCollector::filter_filament_objects(const json& object_list) {
    static const std::vector<std::string> prefixes = {
        "AFC", "mmu", "toolchanger", "tool ", "filament_switch_sensor", "filament_motion_sensor",
        // Creality CFS (K2 family): [box] is the CFS controller, [filament_rack]
        // is the slot-occupancy gate. Both expose state via printer.objects.query.
        // QIDI Box publishes box_stepper / box_config / box_extras under the same prefix.
        "box", "filament_rack",
        // klipper_openams: oams_manager, [oams N] units, [fps N] pressure sensors,
        // [filament_group T0] tool groups.
        "oams", "fps", "filament_group",
        // ACE: community drivers (ace, ace_manager, ace_instance_N) and
        // GoKlipper's filament_hub. AD5X IFS: ifs, ifs_materials, zmod_*.
        "ace", "filament_hub", "ifs", "zmod",
        // Snapmaker U1, and the dock-sensing extras of hotend changers.
        "filament_detect", "filament_feed", "filament_entangle", "print_task_config", "pin_watch",
        "medusahc"};

    json result = json::array();
    if (!object_list.is_array())
        return result;

    for (const auto& obj : object_list) {
        if (!obj.is_string())
            continue;
        std::string name = obj.get<std::string>();
        for (const auto& prefix : prefixes) {
            if (name.compare(0, prefix.size(), prefix) == 0) {
                result.push_back(name);
                break;
            }
        }
    }
    return result;
}

json DebugBundleCollector::filter_triage_objects(const json& object_list) {
    static const std::vector<std::string> bases = {"webhooks",
                                                   "configfile",
                                                   "idle_timeout",
                                                   "pause_resume",
                                                   "gcode_move",
                                                   "bed_mesh",
                                                   "probe",
                                                   "bltouch",
                                                   "smart_effector",
                                                   "beacon",
                                                   "cartographer",
                                                   "scanner",
                                                   "probe_eddy_current",
                                                   "heaters",
                                                   "quad_gantry_level",
                                                   "z_tilt",
                                                   "z_tilt_ng",
                                                   "exclude_object",
                                                   "system_stats",
                                                   "mcu",
                                                   "firmware_retraction"};

    json result = json::array();
    if (!object_list.is_array())
        return result;

    for (const auto& obj : object_list) {
        if (!obj.is_string())
            continue;
        const std::string name = obj.get<std::string>();
        for (const auto& base : bases) {
            if (name == base || name.rfind(base + " ", 0) == 0) {
                result.push_back(name);
                break;
            }
        }
    }
    return result;
}

std::string DebugBundleCollector::objects_query_path(const json& names) {
    std::string query = "/printer/objects/query?";
    bool first = true;
    for (const auto& n : names) {
        if (!n.is_string())
            continue;
        if (!first)
            query += '&';
        first = false;
        const std::string name = n.get<std::string>();
        for (char c : name) {
            if (c == ' ')
                query += "%20";
            else
                query += c;
        }
        if (name == "configfile")
            query += "=warnings";
    }
    return query;
}

json DebugBundleCollector::bound_status(json status, size_t max_field_bytes,
                                        size_t max_total_bytes) {
    if (!status.is_object())
        return status;

    std::vector<std::pair<size_t, std::string>> sizes;
    size_t total = 0;
    for (auto obj = status.begin(); obj != status.end(); ++obj) {
        if (obj.value().is_object()) {
            for (auto field = obj.value().begin(); field != obj.value().end(); ++field) {
                const size_t bytes = field.value().dump().size();
                if (bytes <= max_field_bytes)
                    continue;
                json summary{{"omitted_bytes", bytes}};
                if (field.value().is_array() || field.value().is_object()) {
                    summary["length"] = field.value().size();
                }
                if (field.value().is_array() && !field.value().empty() &&
                    field.value()[0].is_array()) {
                    summary["shape"] = json::array({field.value().size(), field.value()[0].size()});
                }
                field.value() = summary;
            }
        }
        const size_t bytes = obj.value().dump().size();
        sizes.emplace_back(bytes, obj.key());
        total += bytes;
    }

    std::sort(sizes.begin(), sizes.end(), std::greater<>());
    for (const auto& [bytes, key] : sizes) {
        if (total <= max_total_bytes)
            break;
        status[key] = json{{"omitted_bytes", bytes}};
        total -= bytes;
    }
    return status;
}

json DebugBundleCollector::fetch_object_list(const std::string& base_url) {
    json resp = moonraker_get(base_url, "/printer/objects/list");
    const json* objects = helix::json_util::find_path(resp, "result", "objects");
    if (objects && objects->is_array()) {
        return *objects;
    }
    return resp.contains("error") ? resp : json{{"error", "No objects in /printer/objects/list"}};
}

json DebugBundleCollector::collect_klipper_status(const std::string& base_url,
                                                  const json& object_list) {
    if (!object_list.is_array())
        return object_list;
    return query_objects_bounded(base_url, filter_triage_objects(object_list));
}

json DebugBundleCollector::query_objects_bounded(const std::string& base_url, const json& names) {
    if (names.empty())
        return json::object();
    return bound_response(moonraker_get(base_url, objects_query_path(names)), "status");
}

json DebugBundleCollector::bound_response(json resp, const char* map_key) {
    if (resp.contains("result") && resp["result"].contains(map_key)) {
        resp["result"][map_key] = bound_status(resp["result"][map_key]);
    }
    return sanitize_json(resp);
}

json DebugBundleCollector::extract_gcode_macro_names(const json& object_list) {
    static constexpr const char* kPrefix = "gcode_macro ";
    static constexpr size_t kPrefixLen = 12; // strlen("gcode_macro ")

    json result = json::array();
    if (!object_list.is_array())
        return result;

    for (const auto& obj : object_list) {
        if (!obj.is_string())
            continue;
        const std::string name = obj.get<std::string>();
        if (name.compare(0, kPrefixLen, kPrefix) != 0)
            continue;
        // Store the bare name: "gcode_macro A_CHANGE_FILAMENT" -> "A_CHANGE_FILAMENT".
        // A macro named exactly "gcode_macro " with nothing after it is not a
        // thing Klipper accepts, but an empty push would read as a real entry.
        if (name.size() <= kPrefixLen)
            continue;
        result.push_back(name.substr(kPrefixLen));
        if (result.size() >= kMaxGcodeMacroNames)
            break;
    }
    return result;
}

json DebugBundleCollector::collect_filament_system_info(const json& object_list) {
    json fs;
    std::string base_url = get_moonraker_url();

    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping filament system info");
        fs["object_list"] = json::array();
        fs["gcode_macros"] = json::array();
        fs["object_state"] = json{{"error", "Not connected"}};
        fs["spoolman_status"] = json{{"error", "Not connected"}};
        fs["afc_version"] = json{{"error", "Not connected"}};
        fs["mmu_version"] = json{{"error", "Not connected"}};
        return fs;
    }

    spdlog::info("[DebugBundle] Collecting filament system info from {}", base_url);

    json discovered = json::array();
    json macro_names = json::array();
    size_t total_macros = 0;
    try {
        discovered = filter_filament_objects(object_list);
        macro_names = extract_gcode_macro_names(object_list);
        for (const auto& obj : object_list) {
            if (obj.is_string() && obj.get<std::string>().rfind("gcode_macro ", 0) == 0) {
                ++total_macros;
            }
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] object_list discovery failed: {}", e.what());
    }
    fs["object_list"] = discovered;
    // Names only - see extract_gcode_macro_names(). NOT folded into
    // object_list, which drives the objects/query batch below.
    fs["gcode_macros"] = macro_names;
    if (total_macros > macro_names.size()) {
        fs["gcode_macros_truncated"] =
            json{{"captured", macro_names.size()}, {"total", total_macros}};
        spdlog::info("[DebugBundle] gcode_macro names truncated: {} of {} captured",
                     macro_names.size(), total_macros);
    }

    if (!discovered.empty()) {
        try {
            fs["object_state"] = query_objects_bounded(base_url, discovered);
        } catch (const std::exception& e) {
            spdlog::debug("[DebugBundle] filament object_state query failed: {}", e.what());
            fs["object_state"] = json{{"error", e.what()}};
        }
    } else {
        fs["object_state"] = json::object();
    }

    // Additional endpoints. Every section records its own failure: a missing
    // endpoint is diagnostic data about the printer, not a reason to drop the
    // rest of the bundle.
    const auto capture = [&](const char* key, const std::string& endpoint) {
        try {
            fs[key] = sanitize_json(moonraker_get(base_url, endpoint));
        } catch (const std::exception& e) {
            spdlog::debug("[DebugBundle] {} failed: {}", key, e.what());
            fs[key] = json{{"error", e.what()}};
        }
    };

    capture("spoolman_status", "/server/spoolman/status");
    capture("afc_version", "/server/database/item?namespace=afc-install");
    capture("mmu_version", "/server/database/item?namespace=mmu-install");

    // The per-lane override records. These decide the colour, material and
    // Spoolman link the UI actually shows, so a filament-identity report that
    // lacks them can only be answered by reading code.
    json overrides = json::object();
    for (const auto& ns : filament_override_namespaces()) {
        try {
            overrides[ns] =
                sanitize_json(moonraker_get(base_url, "/server/database/item?namespace=" + ns));
        } catch (const std::exception& e) {
            spdlog::debug("[DebugBundle] override namespace {} failed: {}", ns, e.what());
            overrides[ns] = json{{"error", e.what()}};
        }
    }
    fs["slot_overrides"] = overrides;

    // Namespace NAMES only, never their values. Enough to tell whether a
    // namespace we have never captured exists on this printer, at no risk.
    capture("database_namespaces", "/server/database/list");

    return fs;
}

std::vector<std::string> DebugBundleCollector::filament_override_namespaces() {
    // "lane_data" is the shared, cooperative namespace. A backend whose
    // firmware writes lane_data keeps its own records privately.
    std::vector<std::string> out{"lane_data"};
    for (auto& ns : helix::AmsBackend::private_lane_record_namespaces()) {
        out.push_back(std::move(ns));
    }
    return out;
}

// Platform-specific diagnostic files

enum class PlatformFileFormat { JSON, TEXT };

struct PlatformFile {
    std::string name;           // Logical name used as bundle key
    std::string moonraker_path; // Path rooted at Moonraker base URL
    PlatformFileFormat format;
};

// Returns the platform-specific files to capture, from the platform table.
// moonraker_path is rooted at the Moonraker base URL. Empty list = nothing to
// collect.
//
// Keep entries small (a few KB each) — this is the debug-bundle hot path. For
// larger files, route through a dedicated capture with a size cap.
static std::vector<PlatformFile> platform_diagnostic_files(const std::string& platform) {
    std::vector<PlatformFile> files;
    const auto* info = helix::platform::find(platform);
    if (!info) {
        return files;
    }
    for (const auto& path : info->diagnostic_files) {
        std::string name = path.substr(path.rfind('/') + 1);
        const bool is_json = name.size() > 5 && name.compare(name.size() - 5, 5, ".json") == 0;
        files.push_back(
            {std::move(name), path, is_json ? PlatformFileFormat::JSON : PlatformFileFormat::TEXT});
    }
    return files;
}

// Fetch a text file from Moonraker. Returns body + HTTP status; an HTTP-status
// of 404 is a normal "not present on this device" signal callers should treat
// as skip-silently. Truncates the body at kMaxTextBytes to keep bundles small.
static RawHttpResult http_get_text(const std::string& base_url, const std::string& endpoint,
                                   int timeout_sec) {
    auto raw = http_get_raw(base_url, endpoint, timeout_sec);
    // Cap text-file capture at 256 KB. Diagnostic files we currently ship are
    // < 8 KB; the cap is a guardrail against future entries that grow large.
    constexpr size_t kMaxTextBytes = 256 * 1024;
    if (raw.body.size() > kMaxTextBytes) {
        raw.body.resize(kMaxTextBytes);
        raw.body += "\n[truncated]\n";
    }
    return raw;
}

json DebugBundleCollector::collect_platform_files() {
    json result = json::object();
    const std::string platform = helix::platform::current_key();
    auto files = platform_diagnostic_files(platform);
    if (files.empty()) {
        return result;
    }

    const std::string base_url = get_moonraker_url();
    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping platform files");
        return result;
    }

    spdlog::info("[DebugBundle] Collecting {} platform file(s) for platform '{}'", files.size(),
                 platform);

    for (const auto& f : files) {
        if (f.format == PlatformFileFormat::JSON) {
            json fetched = moonraker_get(base_url, f.moonraker_path);
            // Files that Moonraker can't serve come back as {"error": "..."};
            // skip 404 silently (file simply doesn't exist on this device —
            // common on non-zmod AD5M installs), keep other errors inline.
            if (const json* error = helix::json_util::find_member(fetched, "error")) {
                std::string err = error->get<std::string>();
                if (err.find("HTTP 404") != std::string::npos) {
                    spdlog::debug("[DebugBundle] platform file '{}' not present (404)", f.name);
                    continue;
                }
                result[f.name] = fetched;
                continue;
            }
            result[f.name] = sanitize_json(fetched);
        } else {
            auto raw = http_get_text(base_url, f.moonraker_path, 15);
            if (raw.status == 404) {
                spdlog::debug("[DebugBundle] platform file '{}' not present (404)", f.name);
                continue;
            }
            if (raw.status < 200 || raw.status >= 300) {
                result[f.name] = json{
                    {"error", "HTTP " + std::to_string(raw.status) + " from " + f.moonraker_path}};
                continue;
            }
            // Line-by-line sanitize so the multi-line file body doesn't trip
            // sanitize_value()'s 4 KB ReDoS guard (which would redact the
            // whole file as [REDACTED_LONG_VALUE]).
            result[f.name] = sanitize_text_block(raw.body);
        }
    }

    return result;
}

// printer.cfg + its [include] tree

std::vector<std::string> DebugBundleCollector::parse_include_patterns(const std::string& body) {
    return helix::system::extract_includes(body);
}

std::vector<std::string>
DebugBundleCollector::resolve_include_pattern(const std::string& pattern,
                                              const std::string& including_file,
                                              const std::vector<std::string>& available) {
    // Klipper resolves an include relative to the directory of the file that
    // contains it, so an include inside "mod/a.cfg" of "b.cfg" means
    // "mod/b.cfg".
    std::string base;
    const size_t slash = including_file.find_last_of('/');
    if (slash != std::string::npos) {
        base = including_file.substr(0, slash + 1);
    }
    std::string full = (!pattern.empty() && pattern.front() == '/') ? pattern : base + pattern;

    // Collapse a leading "./" so "./foo.cfg" matches the listing's "foo.cfg".
    if (full.compare(0, 2, "./") == 0) {
        full = full.substr(2);
    }

    std::vector<std::string> matches;
    for (const auto& path : available) {
        if (helix::system::config_glob_match(full, path)) {
            matches.push_back(path);
        }
    }
    return matches;
}

json DebugBundleCollector::walk_include_tree(const std::string& root,
                                             const std::vector<std::string>& available,
                                             const ConfigFetcher& fetch, std::string* truncated_out,
                                             size_t* bytes_out) {
    json files = json::object();
    size_t total_bytes = 0;
    std::string truncate_reason;

    // Breadth-first over the include tree, deduped: a config included from two
    // places is fetched once, and an include cycle terminates.
    std::vector<std::string> queue{root};
    std::set<std::string> seen{root};

    for (size_t i = 0; i < queue.size(); ++i) {
        // By value, not by reference: the include loop below pushes onto `queue`,
        // and the reallocation that follows would leave a reference to queue[i]
        // dangling for every pattern after the first match.
        const std::string path = queue[i];

        if (files.size() >= kMaxConfigFiles) {
            truncate_reason = "file count";
            break;
        }
        if (total_bytes >= kMaxConfigBytes) {
            truncate_reason = "byte budget";
            break;
        }

        const ConfigFetchResult raw = fetch(path);
        if (raw.status == 404) {
            // A stale [include] of a deleted file is a Klipper startup error,
            // not our problem to report; note it and move on.
            spdlog::debug("[DebugBundle] config '{}' not present (404)", path);
            continue;
        }
        if (raw.status < 200 || raw.status >= 300) {
            files[path] = json{{"error", "HTTP " + std::to_string(raw.status)}};
            continue;
        }

        total_bytes += raw.body.size();
        // Per-LINE sanitize: sanitize_value() replaces any string over 4 KB
        // with [REDACTED_LONG_VALUE], so handing it a whole config would redact
        // the entire file. Line granularity still catches the things that
        // actually appear in a printer.cfg - notification macros carrying
        // Pushover/Telegram tokens, camera and Spoolman URLs with embedded
        // credentials, [include] paths carrying a home-directory username.
        files[path] = sanitize_text_block(raw.body);

        for (const auto& pattern : parse_include_patterns(raw.body)) {
            for (const auto& match : resolve_include_pattern(pattern, path, available)) {
                if (seen.insert(match).second) {
                    queue.push_back(match);
                }
            }
        }
    }

    if (truncated_out)
        *truncated_out = truncate_reason;
    if (bytes_out)
        *bytes_out = total_bytes;
    return files;
}

json DebugBundleCollector::collect_printer_config() {
    json result = json::object();
    const std::string base_url = get_moonraker_url();
    if (base_url.empty()) {
        spdlog::debug("[DebugBundle] Moonraker not connected, skipping printer config");
        return result;
    }

    // The config-root listing is what turns a glob include into filenames. If
    // it fails we can still ship printer.cfg itself, just without its tree.
    std::vector<std::string> available;
    try {
        auto listing = moonraker_get(base_url, "/server/files/list?root=config");
        if (const json* entries = helix::json_util::find_array(listing, "result")) {
            for (const auto& entry : *entries) {
                if (auto path = helix::json_util::read_field<std::string>(entry, "path")) {
                    available.push_back(*path);
                }
            }
        }
    } catch (const std::exception& e) {
        spdlog::debug("[DebugBundle] config listing failed: {}", e.what());
    }

    size_t total_bytes = 0;
    std::string truncate_reason;
    json files = walk_include_tree(
        "printer.cfg", available,
        [&base_url](const std::string& path) {
            auto raw = http_get_text(base_url, "/server/files/config/" + path, 15);
            return ConfigFetchResult{raw.status, std::move(raw.body)};
        },
        &truncate_reason, &total_bytes);

    result["files"] = files;
    result["bytes"] = total_bytes;
    if (!truncate_reason.empty()) {
        result["truncated"] = truncate_reason;
        spdlog::info("[DebugBundle] printer config capture truncated ({}) after {} file(s)",
                     truncate_reason, files.size());
    }
    spdlog::info("[DebugBundle] Collected {} config file(s), {} bytes", files.size(), total_bytes);
    return result;
}

} // namespace helix
