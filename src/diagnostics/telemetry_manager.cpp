// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/telemetry_manager.h"

#include "accel_sensor_manager.h"
#include "active_material_provider.h"
#include "active_theme.h"
#include "ams_backend_row.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "audio_settings_manager.h"
#include "board_identity.h"
#include "config.h"
#include "core/breakpoint.h"
#include "core/file_io.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "display_backend.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "filament_sensor_manager.h"
#include "gcode_gl_fallback.h"
#include "helix_thread.h"
#include "host_identity.h"
#include "hv/requests.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "install_provenance.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "klippy_state.h"
#include "load_cell_manager.h"
#include "memory_utils.h"
#include "moonraker_types.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "platform_capabilities.h"
#include "platform_table.h"
#include "print_stop_reason.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_network_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "random_bytes.h"
#include "runtime_config.h"
#include "screen_locality.h"
#include "screensaver_registry.h"
#include "sensor_manager.h"
#include "system/alert_outcomes.h"
#include "system/camera_stream_telemetry.h"
#include "system/crash_handler.h"
#include "system/crash_history.h"
#include "system/device_identity.h"
#include "system/drm_render_driver.h"
#include "system/ingest_client.h"
#include "system/sha256_util.h"
#include "system/tap_telemetry_keys.h"
#include "system/telemetry_outcomes.h"
#include "system/update_checker.h"
#include "system/usage_actions.h"
#include "system/usage_history.h"
#include "system_settings_manager.h"
#include "temperature_rules.h"
#include "temperature_sensor_manager.h"
#include "theme_loader.h"
#include "tool_state.h"
#include "version.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <optional>
#include <random>
#include <sstream>
#include <string_view>
#include <sys/utsname.h>
#include <unistd.h>
#include <utility>

// The memory snapshot's heap fields read mallinfo; which form exists is
// HELIX_HAS_MALLINFO2 / HELIX_HAS_MALLINFO in memory_utils.h.
#if defined(__GLIBC__)
#include <malloc.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace helix;

namespace {
/// A mock printer's sessions describe a printer that does not exist, so counting them would
/// invent devices in the fleet statistics. The user's choice is still saved as made.
bool mock_printer_in_use() {
    const RuntimeConfig* rc = get_runtime_config();
    return rc != nullptr && rc->should_mock_moonraker();
}

/// Strip instance suffix for aggregation (e.g., "favorite_macro:2" -> "favorite_macro")
std::string strip_instance_suffix(const std::string& id) {
    auto colon = id.find(':');
    return (colon != std::string::npos) ? id.substr(0, colon) : id;
}

/// Holds the unsent delta accumulator between hourly saves. Deleted on clean
/// shutdown; present at init() only after an unclean exit.
constexpr const char* kAccumulatorFile = "telemetry_snapshot.json";

/// Event kinds that carry a window's activity rather than a point in time.
constexpr const char* kDeltaKinds[] = {"panel_usage", "connection_stability", "screensaver_usage"};

/// Delta fields that add when two windows merge, and the one that takes the max.
constexpr const char* kDeltaSummedFields[] = {"session_duration_sec", "overlay_open_count",
                                              "connect_count",        "disconnect_count",
                                              "total_connected_sec",  "total_disconnected_sec",
                                              "klippy_error_count",   "klippy_shutdown_count",
                                              "screen_idle_sec",      "tap_count"};
constexpr const char* kDeltaSummedMaps[] = {
    "panel_time_sec",         "panel_visits",        "widget_interactions", "overlay_visits",
    "panel_active_sec",       "overlay_time_sec",    "modal_opens",         "feature_actions",
    "feature_first_use_days", "overlay_bounces",     "modal_bounces",       "saver_shown_sec",
    "saver_starts",           "saver_woke_by_touch", "saver_stopped_other", "saver_too_heavy",
    "saver_settled_levels",   "disabled_taps",       "touch_misses",        "alert_outcomes",
    "camera_streams"};
/// panel_usage maps keyed by a screen, dialog or widget id.
constexpr const char* kPanelUsageIdMaps[] = {
    "panel_time_sec",   "panel_visits", "widget_interactions", "overlay_visits", "panel_active_sec",
    "overlay_time_sec", "modal_opens",  "overlay_bounces",     "modal_bounces"};
constexpr const char* kDeltaMaxField = "longest_disconnect_sec";

bool is_delta_event(const json& event) {
    const std::string kind = helix::json_util::safe_string(event, "event");
    return std::any_of(std::begin(kDeltaKinds), std::end(kDeltaKinds),
                       [&](const char* k) { return kind == k; });
}

/// Fold an older window of the same kind into @p newer, which keeps its own
/// identity (boot_id, snapshot_seq, timestamp) so the merged row is the newer
/// row with the older one's activity added.
void merge_older_delta(json& newer, const json& older) {
    using helix::json_util::as_int64;
    for (const char* field : kDeltaSummedFields) {
        auto it = older.find(field);
        if (it != older.end()) {
            newer[field] = as_int64(newer[field]) + as_int64(*it);
        }
    }
    for (const char* map : kDeltaSummedMaps) {
        auto* it = helix::json_util::find_object(older, map);
        if (it == nullptr) {
            continue;
        }
        json& into = newer[map];
        if (!into.is_object()) {
            into = json::object();
        }
        for (const auto& [name, value] : it->items()) {
            into[name] = as_int64(into[name]) + as_int64(value);
        }
    }
    auto it = older.find(kDeltaMaxField);
    if (it != older.end()) {
        newer[kDeltaMaxField] = std::max(as_int64(newer[kDeltaMaxField]), as_int64(*it));
    }
}

/// True when a delta payload holds any time or count. A window that has just
/// been reset holds none and is not worth a row.
bool delta_has_activity(const json& payload) {
    for (const auto& [key, value] : payload.items()) {
        if (value.is_number() && helix::json_util::as_int64(value) > 0) {
            return true;
        }
        if (value.is_object() && !value.empty()) {
            return true;
        }
    }
    return false;
}

/// Whole seconds from @p from to @p to; zero when @p to is not later.
int whole_seconds(std::chrono::steady_clock::time_point from,
                  std::chrono::steady_clock::time_point to) {
    if (to <= from) {
        return 0;
    }
    return static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(to - from).count());
}

/// Move @p start forward by the whole seconds a window just reported, so the
/// sub-second remainder lands in the next window instead of being lost.
void advance_by_reported(std::chrono::steady_clock::time_point& start,
                         std::chrono::steady_clock::time_point now) {
    start += std::chrono::seconds(whole_seconds(start, now));
}
} // namespace

namespace {

/// [a-z0-9_]{1,max_len}: a value sent as-is that can carry no free text.
bool is_telemetry_identifier(const std::string& value, size_t max_len = 32) {
    return !value.empty() && value.size() <= max_len &&
           std::all_of(value.begin(), value.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
           });
}

/// Longest screen, dialog or widget id sent; XML component names stay well under it.
constexpr size_t kMaxScreenIdLen = 48;

/// Sets printer["detected_model"] to the saved printer type, "user_defined" for a
/// model name the user typed; leaves it unset when no type is known.
void add_detected_model(json& printer) {
    const auto& ptype = get_printer_state().profile_state().printer_type();
    if (!ptype.empty()) {
        printer["detected_model"] = PrinterDetector::telemetry_name(ptype);
    }
}

const char* mismatch_decision_id(PrinterDetector::MismatchDecision decision) {
    using Decision = PrinterDetector::MismatchDecision;
    switch (decision) {
    case Decision::Warn:
        return "warn";
    case Decision::NoDetection:
        return "no_detection";
    case Decision::ConfidenceTooLow:
        return "confidence_too_low";
    case Decision::Ambiguous:
        return "ambiguous";
    case Decision::MatchesSavedType:
        return "matches";
    case Decision::SavedTypeNotSpecific:
        return "saved_not_specific";
    case Decision::AlreadyDismissed:
        return "already_answered";
    }
    return "unknown";
}

/// What detection says about @p hw now, beside who chose the saved type and how
/// a mismatch warning was answered. Carries only our own database's names,
/// patterns and scores: never the hostname or other text from the printer.
json build_detection_section(const helix::PrinterDiscovery& hw) {
    auto* cfg = Config::get_instance();
    const auto text = [cfg](const char* key, const char* fallback = "") {
        return cfg->get<std::string>(cfg->df() + key, fallback);
    };
    const auto one_of = [](const std::string& value, std::initializer_list<const char*> allowed) {
        const bool known =
            std::any_of(allowed.begin(), allowed.end(), [&](const char* a) { return value == a; });
        return known ? value : std::string("unknown");
    };

    const auto now = PrinterDetector::auto_detect(hw);
    json detection;
    detection["detected_now"] = PrinterDetector::telemetry_name(now.type_name);
    detection["confidence"] = now.confidence;
    detection["margin"] = now.detected() ? now.margin() : 0;
    detection["runner_up"] = PrinterDetector::telemetry_name(now.runner_up_type_name);
    constexpr size_t contender_cap = 5;
    json contenders = json::array();
    for (const auto& name : now.contenders) {
        if (contenders.size() >= contender_cap)
            break;
        contenders.push_back(PrinterDetector::telemetry_name(name));
    }
    detection["contenders"] = contenders;

    detection["type_source"] =
        one_of(text(helix::wizard::kTypeSource),
               {"auto", "preset", "wizard", "printer_manager", "mismatch_prompt"});

    const PrinterDetector::MismatchAnswer answered{
        PrinterDetector::canonical_type_name(text(helix::wizard::TYPE_MISMATCH_SHOWN_FOR)),
        PrinterDetector::canonical_type_name(text(helix::wizard::kTypeMismatchShownForDetected))};
    detection["mismatch_decision"] = mismatch_decision_id(PrinterDetector::classify_type_mismatch(
        PrinterDetector::canonical_type_name(text(helix::wizard::PRINTER_TYPE)), now, answered));
    if (!answered.saved.empty()) {
        detection["mismatch_answer"] =
            one_of(text(helix::wizard::kTypeMismatchAnswer), {"keep", "choose_model", "closed"});
    }

    if (PrinterDetector::is_shipped_hostname_rule(now.type_name, now.hostname_rule)) {
        detection["hostname_rule"] = now.hostname_rule;
    }

    const BuildVolume bv = hw.build_volume();
    const auto mm = [](float v) { return static_cast<int>(std::lround(v)); };
    if (bv.x_max > bv.x_min && bv.y_max > bv.y_min) {
        detection["travel"] = {{"x_min", mm(bv.x_min)},
                               {"x_max", mm(bv.x_max)},
                               {"y_min", mm(bv.y_min)},
                               {"y_max", mm(bv.y_max)},
                               {"z_max", mm(bv.z_max)}};
    }
    if (bv.declared_bed_x > 0 && bv.declared_bed_y > 0) {
        detection["declared_bed"] = {{"x", mm(bv.declared_bed_x)}, {"y", mm(bv.declared_bed_y)}};
    }
    return detection;
}

/// @p id when it is a plain identifier, else "other": a screen, dialog or
/// widget id never carries free text.
std::string screen_key(const std::string& id) {
    return is_telemetry_identifier(id, kMaxScreenIdLen) ? id : std::string("other");
}

/// Splits @p key at ':' into exactly @p n parts; empty when the count differs.
std::vector<std::string> split_key(const std::string& key, size_t n) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t colon; (colon = key.find(':', start)) != std::string::npos; start = colon + 1) {
        parts.push_back(key.substr(start, colon - start));
    }
    parts.push_back(key.substr(start));
    return parts.size() == n ? parts : std::vector<std::string>{};
}

/// "<screen>:<control>", both plain identifiers.
bool is_disabled_tap_key(const std::string& key) {
    const auto parts = split_key(key, 2);
    return !parts.empty() && is_telemetry_identifier(parts[0], kMaxScreenIdLen) &&
           is_telemetry_identifier(parts[1], kMaxScreenIdLen);
}

/// "<breakpoint>:<scale>:<bucket>" with every part from its fixed set.
bool is_touch_miss_key(const std::string& key) {
    const auto parts = split_key(key, 3);
    if (parts.empty() || helix::breakpoint_from_name(parts[0].c_str()) < 0) {
        return false;
    }
    const std::string& scale = parts[1];
    const bool scale_ok =
        scale == "auto" ||
        (!scale.empty() && scale.size() <= 3 &&
         std::all_of(scale.begin(), scale.end(), [](char c) { return c >= '0' && c <= '9'; }));
    return scale_ok && std::any_of(std::begin(helix::tap_audit::kMissBuckets),
                                   std::end(helix::tap_audit::kMissBuckets),
                                   [&](const char* b) { return parts[2] == b; });
}

/// A wizard event's time: wall seconds, monotonic seconds and this process's boot id.
helix::telemetry::UsageHistory::WizardTime
wizard_time(int64_t wall_sec, std::chrono::steady_clock::time_point mono, const std::string& boot) {
    return {wall_sec,
            std::chrono::duration_cast<std::chrono::seconds>(mono.time_since_epoch()).count(),
            boot};
}

/// "<service>:<field>": a plain identifier and a field from camera_telemetry::kFieldKeys.
bool is_camera_stream_key(const std::string& key) {
    const auto parts = split_key(key, 2);
    return !parts.empty() && is_telemetry_identifier(parts[0], kMaxScreenIdLen) &&
           std::any_of(std::begin(helix::camera_telemetry::kFieldKeys),
                       std::end(helix::camera_telemetry::kFieldKeys),
                       [&](const char* f) { return parts[1] == f; });
}

/// The id a home widget is reported under. A plugin's widget is "plugin_widget"
/// (its id is the plugin author's text); an id no built-in widget has is "other".
std::string home_widget_key(const std::string& base_id) {
    const helix::PanelWidgetDef* def = helix::find_widget_def(base_id);
    if (def == nullptr) {
        return "other";
    }
    if (def->category == helix::WidgetCategory::Plugins) {
        return "plugin_widget";
    }
    return screen_key(base_id);
}

/// The unreported alert outcome counts, nonzero ones only, keyed "<alert>:<outcome>".
json alert_outcomes_json() {
    json out = json::object();
    for (size_t a = 0; a < helix::alerts::kAlertCount; ++a) {
        for (size_t o = 0; o < helix::alerts::kOutcomeCount; ++o) {
            const auto alert = static_cast<helix::alerts::Alert>(a);
            const auto outcome = static_cast<helix::alerts::Outcome>(o);
            if (const uint32_t n = helix::alerts::pending(alert, outcome); n > 0) {
                out[std::string(helix::alerts::key(alert)) + ":" +
                    std::string(helix::alerts::key(outcome))] = n;
            }
        }
    }
    return out;
}

/// The unreported feature-use counts, nonzero ones only.
json feature_actions_json() {
    json out = json::object();
    for (size_t i = 0; i < helix::usage::kActionCount; ++i) {
        const auto action = static_cast<helix::usage::Action>(i);
        if (const uint32_t n = helix::usage::pending(action); n > 0) {
            out[std::string(helix::usage::key(action))] = n;
        }
    }
    return out;
}

/// Keeps the keys of @p payload[@p map] that @p valid accepts.
template <typename Valid> void keep_valid_keys(json& payload, const char* map, Valid valid) {
    if (auto* ids = helix::json_util::find_object(payload, map)) {
        json kept = json::object();
        for (const auto& [k, v] : ids->items()) {
            if (valid(k)) {
                kept[k] = v;
            }
        }
        payload[map] = std::move(kept);
    }
}

/// Drop from a panel_usage payload every feature_actions or alert_outcomes key not on its fixed
/// list and every id-map key that is not a plain identifier. The payload read
/// back from disk is the one place such keys can come from.
void sanitize_panel_usage(json& payload) {
    if (auto* actions = helix::json_util::find_object(payload, "feature_actions")) {
        json kept = json::object();
        for (const auto& [k, v] : actions->items()) {
            if (helix::usage::action_for_key(k).has_value()) {
                kept[k] = v;
            }
        }
        payload["feature_actions"] = std::move(kept);
    }
    for (const char* map : kPanelUsageIdMaps) {
        keep_valid_keys(payload, map, [](const std::string& k) {
            return is_telemetry_identifier(k, kMaxScreenIdLen);
        });
    }
    keep_valid_keys(payload, "disabled_taps", is_disabled_tap_key);
    keep_valid_keys(payload, "touch_misses", is_touch_miss_key);
    keep_valid_keys(payload, "camera_streams", is_camera_stream_key);
    keep_valid_keys(payload, "alert_outcomes",
                    [](const std::string& k) { return helix::alerts::parse_key(k).has_value(); });
}

/// Keeps [A-Za-z0-9 .+_-] (and ',' when allowed), drops everything else, collapses
/// runs of spaces, cuts to @p max_len and trims trailing spaces.
std::string sanitize_hardware_text(const std::string& text, size_t max_len, bool allow_comma) {
    std::string out;
    for (char c : text) {
        const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '_' || c == '-' ||
                          c == ' ' || (allow_comma && c == ',');
        if (!keep) {
            continue;
        }
        if (c == ' ' && (out.empty() || out.back() == ' ')) {
            continue;
        }
        out.push_back(c);
    }
    if (out.size() > max_len) {
        out.resize(max_len);
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

/// Longest device-tree property read whole; a `compatible` list runs to a few hundred bytes.
constexpr size_t kMaxDeviceTreeProperty = 4096;

/// Property @p name from the first of @p roots that holds it; "" when none does,
/// when it is longer than kMaxDeviceTreeProperty (a cut list would name a middle
/// entry) or off Linux.
std::string read_device_tree_property(const std::vector<std::string>& roots, const char* name) {
#if defined(__linux__)
    for (const auto& root : roots) {
        std::ifstream in(root + "/" + name, std::ios::binary);
        if (!in.good()) {
            continue;
        }
        std::string bytes(kMaxDeviceTreeProperty, '\0');
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        const auto got = static_cast<size_t>(in.gcount());
        if (got == bytes.size()) {
            return {};
        }
        bytes.resize(got);
        return bytes;
    }
#else
    (void)roots;
    (void)name;
#endif
    return {};
}

/// @p renderer without its "(R)" and "(TM)" marks.
std::string strip_trademark_marks(const char* renderer) {
    std::string text(renderer);
    for (const char* mark : {"(R)", "(TM)"}) {
        for (auto at = text.find(mark); at != std::string::npos; at = text.find(mark)) {
            text.erase(at, std::char_traits<char>::length(mark));
        }
    }
    return text;
}

} // namespace

namespace helix {
namespace telemetry_context {
std::atomic<int> print_state_int{-1};
std::atomic<int> active_panel_int{-1};
std::atomic<bool> gcode_renderer_loaded{false};
std::atomic<int> klippy_state_int{-1};
std::atomic<bool> screensaver_active{false};
std::atomic<bool> awake_hold_held{false};
std::atomic<bool> job_holding_machine{false};
std::atomic<bool> awake_holds_lapsed{false};
std::atomic<int> gcode_viewer_render_mode{0};
std::atomic<uint32_t> gcode_watchdog_kicks{0};
TimedState conn_state{-1};
TimedState display_sleep{0};

namespace {
// Strings cannot be atomics; one lock guards both. Writers hold it for a
// string copy, so a reader on the monitor thread never waits on a wedged main
// thread. Never destroyed: NavigationManager publishes from its own teardown,
// which can run after this file's statics are gone.
struct ScreenContext {
    std::mutex mutex;
    GlRenderer gl_renderer;
    GlRenderer persisted_gl_renderer; ///< previous run's, for the session event only
    std::string top_overlay;
    std::string top_modal;
};

ScreenContext& screen_context() {
    static auto* context = new ScreenContext();
    return *context;
}
} // namespace

void set_gl_renderer(const char* raw_renderer, const char* raw_version, bool refused) {
    GlRenderer recorded;
    recorded.name = normalize_gl_renderer(raw_renderer);
    recorded.software = gcode::gl_renderer_is_software(raw_renderer);
    recorded.driver = normalize_gl_driver_tag(raw_renderer);
    recorded.version = normalize_gl_version(raw_version);
    recorded.denylisted = refused;
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.gl_renderer = std::move(recorded);
}

GlRenderer gl_renderer() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.gl_renderer;
}

GlRenderer prior_run_gl_renderer() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.persisted_gl_renderer;
}

void seed_persisted_gl_renderer(GlRenderer persisted) {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.persisted_gl_renderer = std::move(persisted);
}

namespace {
constexpr const char* kGlIdentityPath = "/display/gl_identity";
} // namespace

void persist_gl_renderer() {
    auto* cfg = Config::get_instance();
    if (cfg == nullptr) {
        return;
    }
    GlRenderer current;
    {
        auto& ctx = screen_context();
        std::lock_guard<std::mutex> lock(ctx.mutex);
        current = ctx.gl_renderer;
    }
    if (current.name.empty()) {
        return;
    }
    json identity = {{"renderer", current.name},
                     {"driver", current.driver},
                     {"version", current.version},
                     {"denylisted", current.denylisted},
                     {"software", current.software}};
    const json* stored = cfg->try_get_json(kGlIdentityPath);
    if (stored != nullptr && *stored == identity) {
        return;
    }
    cfg->set<json>(kGlIdentityPath, identity);
    cfg->save();
}

void load_persisted_gl_renderer() {
    auto* cfg = Config::get_instance();
    if (cfg == nullptr) {
        return;
    }
    const json* node = cfg->try_get_json(kGlIdentityPath);
    GlRenderer persisted;
    if (node != nullptr && node->is_object()) {
        const json& stored = *node;
        // Every value is re-sanitized: the file is user-writable.
        auto text = [&](const char* key) {
            const auto it = stored.find(key);
            return it != stored.end() && it->is_string() ? it->get<std::string>() : std::string();
        };
        auto flag = [&](const char* key) {
            const auto it = stored.find(key);
            return it != stored.end() && it->is_boolean() && it->get<bool>();
        };
        persisted.name = normalize_gl_renderer(text("renderer").c_str());
        persisted.driver = sanitize_hardware_text(text("driver"), 32, false);
        persisted.version = normalize_gl_version(text("version").c_str());
        persisted.denylisted = flag("denylisted");
        persisted.software = flag("software");
    }
    seed_persisted_gl_renderer(std::move(persisted));
}

void set_top_overlay(std::string overlay_id) {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.top_overlay = std::move(overlay_id);
}

std::string top_overlay() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.top_overlay;
}

void set_top_modal(std::string component_name) {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.top_modal = std::move(component_name);
}

std::string top_modal() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.top_modal;
}
} // namespace telemetry_context

std::string normalize_gl_renderer(const char* renderer) {
    constexpr size_t kMaxLen = 40;
    if (renderer == nullptr) {
        return {};
    }
    std::string text = strip_trademark_marks(renderer);
    const auto detail = text.find('(');
    if (detail != std::string::npos) {
        text.erase(detail);
    }
    return sanitize_hardware_text(text, kMaxLen, false);
}

std::string normalize_gl_driver_tag(const char* renderer) {
    constexpr size_t kMaxLen = 32;
    if (renderer == nullptr) {
        return {};
    }
    const std::string text = strip_trademark_marks(renderer);
    const auto open = text.find('(');
    if (open == std::string::npos) {
        return {};
    }
    auto tag = text.substr(open + 1);
    tag = tag.substr(0, tag.find_first_of("),"));
    return sanitize_hardware_text(tag, kMaxLen, false);
}

std::string normalize_gl_version(const char* version) {
    constexpr size_t kMaxLen = 48;
    return version == nullptr ? std::string() : sanitize_hardware_text(version, kMaxLen, false);
}

std::string normalize_dt_model(const std::string& bytes) {
    constexpr size_t kMaxLen = 48;
    return sanitize_hardware_text(bytes.substr(0, bytes.find('\0')), kMaxLen, false);
}

void add_host_hardware_identity(nlohmann::json& host, const std::vector<std::string>& dt_roots,
                                const std::string& drm_class_dir) {
    const std::string model = normalize_dt_model(read_device_tree_property(dt_roots, "model"));
    if (!model.empty()) {
        host["board_model"] = model;
    }
    const std::string soc =
        soc_from_dt_compatible(read_device_tree_property(dt_roots, "compatible"));
    if (!soc.empty()) {
        host["soc"] = soc;
    }
    const std::string gpu_driver =
        sanitize_hardware_text(drm_render_driver_name_at(drm_class_dir), 32, false);
    if (!gpu_driver.empty()) {
        host["gpu_driver"] = gpu_driver;
    }
}

std::string soc_from_dt_compatible(const std::string& bytes) {
    constexpr size_t kMaxLen = 32;
    const std::string list = bytes.substr(0, bytes.find_last_not_of('\0') + 1);
    const auto last_separator = list.rfind('\0');
    const size_t from = last_separator == std::string::npos ? 0 : last_separator + 1;
    return sanitize_hardware_text(list.substr(from), kMaxLen, true);
}

const char* gcode_render_mode_name(int mode) {
    switch (mode) {
    case 0:
        return "auto";
    case 1:
        return "3d";
    case 2:
        return "2d";
    case 3:
        return "thumbnail";
    default:
        return "unknown";
    }
}
} // namespace helix

// Singleton

TelemetryManager& TelemetryManager::instance() {
    static TelemetryManager inst;
    return inst;
}

std::optional<bool>
TelemetryManager::classify_moonraker_locality(const std::string& websocket_url) {
    if (websocket_url.empty()) {
        return std::nullopt;
    }

    const std::string host = helix::extract_host_from_websocket_url(websocket_url);
    if (host.empty()) {
        return std::nullopt;
    }

    return helix::is_moonraker_on_same_host(host);
}

TelemetryManager::~TelemetryManager() {
    if (initialized_.load()) {
        shutdown();
    }
}

// Lifecycle

void TelemetryManager::init(const std::string& config_dir, const std::string& identity_dir) {
    if (initialized_.load()) {
        spdlog::debug("[TelemetryManager] Already initialized, skipping");
        return;
    }

    spdlog::info("[TelemetryManager] Initializing with config dir: {}", config_dir);

    config_dir_ = config_dir;
    helix::telemetry_context::load_persisted_gl_renderer();
    identity_dir_ = identity_dir.empty() ? config_dir : identity_dir;

    // Reset in-memory state for clean initialization
    enabled_.store(false);
    shutting_down_.store(false);
    had_update_restart_ = false;
    crash_event_queued_ = false;
    init_time_ = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        in_flight_ = 0;
        attempted_ = 0;
    }

    // Reset session trackers
    current_panel_.clear();
    top_overlay_.clear();
    screen_idle_ = false;
    discard_usage_counts(tracker_now());
    connect_count_ = 0;
    disconnect_count_ = 0;
    total_connected_sec_ = 0;
    total_disconnected_sec_ = 0;
    longest_disconnect_sec_ = 0;
    klippy_error_count_ = 0;
    klippy_shutdown_count_ = 0;
    connection_tracking_connected_ = false;
    connection_state_start_time_ = {};
    outage_start_time_ = {};
    connection_window_start_ = panel_window_start_;
    error_rate_limit_.clear();
    filament_op_failures_ = 0;
    filament_op_last_failure_.clear();
    filament_op_pool_.clear();
    snapshot_seq_ = 0;
    frame_ring_count_ = 0;
    frame_ring_idx_ = 0;
    panel_names_.clear();
    current_panel_id_ = 0;
    pending_settings_changes_.clear();
    is_shutdown_snapshot_ = false;

    try {
        fs::create_directories(config_dir_);
    } catch (const fs::filesystem_error& e) {
        spdlog::error("[TelemetryManager] Failed to create config dir '{}': {}", config_dir_,
                      e.what());
    }

    if (identity_dir_ != config_dir_) {
        std::error_code ec;
        fs::create_directories(identity_dir_, ec);
        if (ec) {
            spdlog::error("[TelemetryManager] Failed to create identity dir '{}': {}",
                          identity_dir_, ec.message());
        }
    }

    ensure_device_id();

    // One id per init(); never persisted, so a restart is a new boot.
    boot_id_ = generate_boot_id();

    load_queue();

    usage_history_ = std::make_unique<helix::telemetry::UsageHistory>(
        identity_dir_ + "/" + helix::telemetry::kUsageHistoryFile);
    usage_history_->load();

    // Load enabled state from settings.json via Config singleton (the single
    // source of truth shared with SystemSettingsManager). A telemetry_config.json
    // left by older installs is folded in by migrate_v13_to_v14() in
    // config_migrations.cpp, which runs before Config finishes loading, so by
    // now /telemetry_enabled is already authoritative. Nothing else may sync
    // this value at startup: a second writer would disable telemetry for
    // anyone whose settings.json lacks the key.
    {
        Config* cfg = Config::get_instance();
        const bool user_enabled = cfg->get<bool>("/telemetry_enabled", false);
        enabled_.store(user_enabled && !mock_printer_in_use());
        spdlog::info("[TelemetryManager] Loaded enabled state: {}{}",
                     user_enabled ? "true" : "false",
                     user_enabled && !enabled_.load() ? " (inactive: mock printer)" : "");
    }

    // A wizard run the last process left open was abandoned there. With
    // telemetry off it waits for a later run that ends with an opt-in, unless
    // setup is already done and no such run is coming.
    const bool had_wizard_state = usage_history_->has_wizard_state();
    usage_history_->wizard_abandon_open();
    if (enabled_.load()) {
        for (const auto& report : usage_history_->take_wizard_reports()) {
            enqueue_event(build_wizard_run_event(report));
        }
    } else if (Config::get_instance()->get<bool>("/wizard_completed", false)) {
        usage_history_->take_wizard_reports();
    }
    if (had_wizard_state) {
        persist_usage_history();
    }

    // Send what an unclean exit left unsent (respects opt-in)
    recover_accumulator();

    // Check for crash file from a previous session (respects opt-in)
    check_previous_crash();

    // Check for update success flag from a previous session
    check_previous_update();

    initialized_.store(true);
    spdlog::info("[TelemetryManager] Initialization complete (enabled={}, queue={})",
                 enabled_.load() ? "true" : "false", queue_size());
}

void TelemetryManager::shutdown() {
    if (!initialized_.load()) {
        spdlog::debug("[TelemetryManager] Not initialized, skipping shutdown");
        return;
    }

    spdlog::info("[TelemetryManager] Shutting down...");

    is_shutdown_snapshot_ = true;

    flush_settings_changes();

    // Record session-summary events before shutting down
    record_panel_usage();
    record_connection_stability();
    record_screensaver_usage();
    record_performance_snapshot();
    // Drain the final AsyncLifetime skip window. is_shutdown_snapshot_ is true
    // so record_async_lifetime_snapshot emits even if this window's count is
    // zero — that zero confirms no orphan work survived to shutdown.
    record_async_lifetime_snapshot();
    flush_filament_ops();

    shutting_down_.store(true);

    // Stop auto-send timer first (LVGL call — skip if LVGL already torn down)
    if (lv_is_initialized()) {
        stop_auto_send();
    } else {
        auto_send_timer_ = nullptr;
        snapshot_timer_ = nullptr;
        settings_debounce_timer_ = nullptr;
    }

    save_queue();

    // The shutdown deltas above hold everything; nothing is left to recover.
    std::error_code ec;
    fs::remove(fs::path(config_dir_) / kAccumulatorFile, ec);

    if (send_thread_.joinable()) {
        spdlog::debug("[TelemetryManager] Joining send thread...");
        send_thread_.join();
    }

    initialized_.store(false);
    shutting_down_.store(false);
    spdlog::info("[TelemetryManager] Shutdown complete");
}

// Enable / Disable

void TelemetryManager::set_enabled(bool enabled) {
    const bool active = enabled && !mock_printer_in_use();
    const bool was_active = enabled_.exchange(active);
    spdlog::info("[TelemetryManager] Telemetry {}{}", enabled ? "enabled" : "disabled",
                 enabled && !active ? " (inactive: mock printer)" : "");

    // Start/stop auto-send timer based on enabled state.
    // The timer triggers DNS resolution (HTTP request to telemetry.helixscreen.org)
    // which crashes on statically-linked platforms (AD5M/CC1) where glibc NSS
    // modules are dynamically loaded with ABI mismatches. Only run when enabled.
    if (active && discovery_complete_) {
        start_auto_send();
    } else if (!active) {
        stop_auto_send();
        // Operations counted while it was on are not sent once it is off.
        std::lock_guard<std::mutex> lock(mutex_);
        filament_op_pool_.clear();
    }
    // Turning telemetry off forgets the dates it kept; the startup re-assert
    // of an already-off setting is no turn-off.
    if (was_active && !active && usage_history_) {
        usage_history_->erase();
    }
    // Nothing done while telemetry is off is reported: what was counted before
    // either edge is dropped, so a window starts at the turn-on.
    if (was_active != active) {
        discard_usage_counts(tracker_now());
    }

    // NOTE: set_enabled() must be called from the LVGL thread since it
    // creates/deletes LVGL timers above. enabled_ is atomic for safe reads
    // from any thread, but the function itself is LVGL-thread-only.

    // Persist to settings.json via Config (single source of truth).
    // SystemSettingsManager::set_telemetry_enabled() also calls this path,
    // so this is the one writer of /telemetry_enabled.
    Config* cfg = Config::get_instance();
    cfg->set<bool>("/telemetry_enabled", enabled);
    cfg->save();
    spdlog::debug("[TelemetryManager] Persisted enabled state to settings.json");
}

bool TelemetryManager::is_enabled() const {
    return enabled_.load();
}

// Event Recording

void TelemetryManager::record_session() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording session event");
    auto event = build_session_event();
    enqueue_event(std::move(event));
}

void TelemetryManager::record_print_outcome(const std::string& outcome, int duration_sec,
                                            int phases_completed, float filament_used_mm,
                                            const std::string& filament_type, int nozzle_temp,
                                            int bed_temp, const helix::PrintOutcomeDetail& detail) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording print outcome: {} ({}s)", outcome, duration_sec);
    helix::PrintOutcomeDetail aged = detail;
    aged.days_since_coach = days_since_run(helix::telemetry::TrackedRun::Coach);
    aged.days_since_pa_tower = days_since_run(helix::telemetry::TrackedRun::PaTower);
    aged.days_since_calibration = days_since_run(helix::telemetry::TrackedRun::Calibration);
    auto event =
        build_print_outcome_event(outcome, duration_sec, phases_completed, filament_used_mm,
                                  filament_type, nozzle_temp, bed_temp, aged);
    enqueue_event(std::move(event));
}

void TelemetryManager::record_update_failure(const std::string& reason, const std::string& version,
                                             const std::string& platform, int http_code,
                                             int64_t file_size, int exit_code,
                                             const UpdateFailureDetail& detail) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::info("[TelemetryManager] Recording update failure: reason={} version={}", reason,
                 version);
    auto event = build_update_failed_event(reason, version, platform, http_code, file_size,
                                           exit_code, detail);
    enqueue_event(std::move(event));
}

void TelemetryManager::record_memory_snapshot(const std::string& trigger) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording memory snapshot (trigger={})", trigger);
    auto event = build_memory_snapshot_event(trigger);
    rendered_frames_at_memory_snapshot_ = rendered_frames_total_;
    watchdog_kicks_at_memory_snapshot_ =
        helix::telemetry_context::gcode_watchdog_kicks.load(std::memory_order_relaxed);
    enqueue_event(std::move(event));
}

void TelemetryManager::record_memory_warning(const helix::MemoryWarningEvent& warning) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording memory warning (level={})",
                  helix::pressure_level_to_string(warning.level));
    // At warning and above, name who holds the memory: HelixScreen is often
    // the victim of another process on a shared board, not the cause.
    std::vector<helix::ProcessRss> top;
    if (warning.level >= helix::MemoryPressureLevel::warning) {
        top = helix::top_processes_by_rss(kTopProcessCount);
    }
    enqueue_event(build_memory_warning_event(warning, top));
}

void TelemetryManager::record_hardware_profile() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording hardware profile");
    auto event = build_hardware_profile_event();
    enqueue_event(std::move(event));
}

void TelemetryManager::record_settings_snapshot() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording settings snapshot");
    auto event = build_settings_snapshot_event();
    enqueue_event(std::move(event));
}

void TelemetryManager::notify_panel_changed(const std::string& panel_name) {
    auto now = tracker_now();
    flush_screen_time(now);

    // Flush time for the previous panel
    if (!current_panel_.empty()) {
        auto elapsed =
            std::chrono::duration_cast<std::chrono::seconds>(now - panel_start_time_).count();
        panel_time_sec_[current_panel_] += static_cast<int>(elapsed);
    }

    current_panel_ = panel_name;
    panel_start_time_ = now;
    panel_visits_[panel_name]++;

    // Maintain panel ID for frame time ring buffer
    auto it = std::find(panel_names_.begin(), panel_names_.end(), panel_name);
    if (it != panel_names_.end()) {
        current_panel_id_ = static_cast<uint16_t>(std::distance(panel_names_.begin(), it));
    } else {
        panel_names_.push_back(panel_name);
        current_panel_id_ = static_cast<uint16_t>(panel_names_.size() - 1);
    }

    spdlog::trace("[TelemetryManager] Panel changed to '{}' (visits={})", panel_name,
                  panel_visits_[panel_name]);
}

void TelemetryManager::notify_overlay_opened(const std::string& overlay_name) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    overlay_open_count_++;
    const std::string key = screen_key(overlay_name);
    const int visits = ++overlay_visits_[key];
    overlay_opened_at_[key] = tracker_now();
    spdlog::trace("[TelemetryManager] Overlay '{}' opened (total={}, visits={})", key,
                  overlay_open_count_, visits);
}

void TelemetryManager::notify_widget_interaction(const std::string& widget_id) {
    if (!enabled_.load() || !initialized_.load())
        return;
    // Aggregation is by widget, so "favorite_macro:2" counts as "favorite_macro".
    const std::string base_id = home_widget_key(strip_instance_suffix(widget_id));
    const int count = ++widget_interactions_[base_id];
    spdlog::trace("[TelemetryManager] Widget interaction '{}' (count={})", base_id, count);
}

void TelemetryManager::notify_top_overlay_changed(const std::string& overlay_id) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    const std::string key = overlay_id.empty() ? std::string() : screen_key(overlay_id);
    if (key == top_overlay_) {
        return;
    }
    flush_screen_time(tracker_now());
    top_overlay_ = key;
}

void TelemetryManager::notify_screen_idle(bool idle) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    if (idle == screen_idle_) {
        return;
    }
    flush_screen_time(tracker_now());
    screen_idle_ = idle;
}

void TelemetryManager::notify_modal_opened(const std::string& component_name) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    const std::string key = screen_key(component_name);
    modal_opens_[key]++;
    modal_opened_at_[key] = tracker_now();
}

void TelemetryManager::note_close(
    std::unordered_map<std::string, std::chrono::steady_clock::time_point>& opened_at,
    std::unordered_map<std::string, int>& bounces, const std::string& key, bool by_user) {
    auto it = opened_at.find(key);
    if (it == opened_at.end()) {
        return;
    }
    if (by_user && tracker_now() - it->second < kBounceTime) {
        bounces[key]++;
    }
    opened_at.erase(it);
}

void TelemetryManager::notify_tap() {
    if (enabled_.load() && initialized_.load()) {
        tap_count_++;
    }
}

void TelemetryManager::notify_disabled_tap(const std::string& control) {
    if (!enabled_.load() || !initialized_.load()) {
        return;
    }
    const std::string& screen = top_overlay_.empty() ? current_panel_ : top_overlay_;
    disabled_taps_[screen_key(screen) + ":" + screen_key(control)]++;
}

void TelemetryManager::notify_touch_miss(const std::string& key) {
    if (enabled_.load() && initialized_.load() && is_touch_miss_key(key)) {
        touch_misses_[key]++;
    }
}

void TelemetryManager::notify_camera_session(const std::string& service,
                                             const helix::camera_telemetry::Summary& summary) {
    if (!enabled_.load() || !initialized_.load()) {
        return;
    }
    const std::string prefix = screen_key(service) + ":";
    camera_streams_[prefix + "starts"]++;
    if (summary.failed) {
        camera_streams_[prefix + "start_failures"]++;
    }
    if (summary.fps_bucket) {
        camera_streams_[prefix + helix::camera_telemetry::kFpsBucketKeys[*summary.fps_bucket]]++;
    }
    if (summary.fallback_sec > 0) {
        camera_streams_[prefix + "fallback_sec"] += static_cast<int>(summary.fallback_sec);
    }
}

void TelemetryManager::notify_overlay_closed(const std::string& overlay_name, bool by_user) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    note_close(overlay_opened_at_, overlay_bounces_, screen_key(overlay_name), by_user);
}

void TelemetryManager::notify_modal_closed(const std::string& component_name, bool by_user) {
    if (shutting_down_.load() || !initialized_.load()) {
        return;
    }
    note_close(modal_opened_at_, modal_bounces_, screen_key(component_name), by_user);
}

int* TelemetryManager::screen_time_bucket(std::unordered_map<std::string, int>& panel_active,
                                          std::unordered_map<std::string, int>& overlay_time,
                                          int& idle) const {
    if (screen_idle_) {
        return &idle;
    }
    if (!top_overlay_.empty()) {
        return &overlay_time[top_overlay_];
    }
    if (!current_panel_.empty()) {
        return &panel_active[current_panel_];
    }
    return nullptr;
}

void TelemetryManager::flush_screen_time(std::chrono::steady_clock::time_point now) {
    const int secs = whole_seconds(screen_segment_start_, now);
    if (secs <= 0) {
        return;
    }
    if (int* bucket = screen_time_bucket(panel_active_sec_, overlay_time_sec_, screen_idle_sec_)) {
        *bucket += secs;
    }
    screen_segment_start_ += std::chrono::seconds(secs);
}

void TelemetryManager::record_panel_usage() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    // One instant for the event and the reset, so no second is reported twice
    // or dropped between them.
    const auto now = tracker_now();
    spdlog::debug("[TelemetryManager] Recording panel usage delta (seq={})", snapshot_seq_);
    json delta = panel_usage_delta(now);
    add_first_use_days(delta);
    json event = build_delta_event("panel_usage", delta);
    // The model lets usage split by printer; it is the hardware profile's own value.
    json printer = json::object();
    add_detected_model(printer);
    if (!printer.empty()) {
        event["printer"] = std::move(printer);
    }
    enqueue_event(std::move(event));
    reset_panel_usage_window(now, delta);
}

nlohmann::json
TelemetryManager::panel_usage_delta(std::chrono::steady_clock::time_point now) const {
    json delta;
    delta["session_duration_sec"] = whole_seconds(panel_window_start_, now);

    auto panel_time = panel_time_sec_;
    if (!current_panel_.empty()) {
        const int open = whole_seconds(panel_start_time_, now);
        if (open > 0) {
            panel_time[current_panel_] += open;
        }
    }
    delta["panel_time_sec"] = json(panel_time);
    delta["panel_visits"] = json(panel_visits_);
    delta["widget_interactions"] = json(widget_interactions_);
    delta["overlay_open_count"] = overlay_open_count_;
    delta["overlay_visits"] = json(overlay_visits_);

    auto panel_active = panel_active_sec_;
    auto overlay_time = overlay_time_sec_;
    int idle = screen_idle_sec_;
    if (const int open = whole_seconds(screen_segment_start_, now); open > 0) {
        if (int* bucket = screen_time_bucket(panel_active, overlay_time, idle)) {
            *bucket += open;
        }
    }
    delta["panel_active_sec"] = json(panel_active);
    delta["overlay_time_sec"] = json(overlay_time);
    delta["screen_idle_sec"] = idle;
    delta["modal_opens"] = json(modal_opens_);
    delta["overlay_bounces"] = json(overlay_bounces_);
    delta["modal_bounces"] = json(modal_bounces_);
    delta["disabled_taps"] = json(disabled_taps_);
    delta["touch_misses"] = json(touch_misses_);
    delta["camera_streams"] = json(camera_streams_);
    delta["tap_count"] = tap_count_;
    delta["feature_actions"] = feature_actions_json();
    delta["alert_outcomes"] = alert_outcomes_json();
    return delta;
}

void TelemetryManager::reset_panel_usage_window(std::chrono::steady_clock::time_point now,
                                                const nlohmann::json& reported) {
    if (!current_panel_.empty()) {
        advance_by_reported(panel_start_time_, now);
    }
    advance_by_reported(panel_window_start_, now);
    advance_by_reported(screen_segment_start_, now);
    clear_panel_accumulators();
    // Only what the report carried comes off: a use counted since stays.
    if (const auto* actions = helix::json_util::find_object(reported, "feature_actions")) {
        for (const auto& [k, v] : actions->items()) {
            if (const auto action = helix::usage::action_for_key(k)) {
                helix::usage::consume(*action,
                                      static_cast<uint32_t>(helix::json_util::as_int64(v)));
            }
        }
    }
    if (const auto* alerts = helix::json_util::find_object(reported, "alert_outcomes")) {
        for (const auto& [k, v] : alerts->items()) {
            if (const auto parsed = helix::alerts::parse_key(k)) {
                helix::alerts::consume(parsed->first, parsed->second,
                                       static_cast<uint32_t>(helix::json_util::as_int64(v)));
            }
        }
    }
}

void TelemetryManager::clear_panel_accumulators() {
    panel_time_sec_.clear();
    panel_visits_.clear();
    widget_interactions_.clear();
    overlay_open_count_ = 0;
    overlay_visits_.clear();
    panel_active_sec_.clear();
    overlay_time_sec_.clear();
    screen_idle_sec_ = 0;
    modal_opens_.clear();
    overlay_bounces_.clear();
    modal_bounces_.clear();
    disabled_taps_.clear();
    touch_misses_.clear();
    camera_streams_.clear();
    tap_count_ = 0;
}

void TelemetryManager::discard_usage_counts(std::chrono::steady_clock::time_point now) {
    clear_panel_accumulators();
    overlay_opened_at_.clear();
    modal_opened_at_.clear();
    for (auto& counter : helix::usage::counters()) {
        counter.store(0, std::memory_order_relaxed);
    }
    for (auto& per_alert : helix::alerts::counters()) {
        for (auto& counter : per_alert) {
            counter.store(0, std::memory_order_relaxed);
        }
    }
    panel_start_time_ = now;
    panel_window_start_ = now;
    screen_segment_start_ = now;
}

void TelemetryManager::set_screensaver_usage(helix::SaverUsage* usage) {
    saver_usage_ = usage;
}

void TelemetryManager::record_screensaver_usage() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load() || !saver_usage_) {
        return;
    }

    const auto now = tracker_now();
    json delta = screensaver_usage_delta(now);
    if (delta_has_activity(delta)) {
        spdlog::debug("[TelemetryManager] Recording screensaver usage delta (seq={})",
                      snapshot_seq_);
        enqueue_event(build_delta_event("screensaver_usage", delta));
    }
    saver_usage_->reset_window(now);
}

nlohmann::json
TelemetryManager::screensaver_usage_delta(std::chrono::steady_clock::time_point now) const {
    json delta = json::object();
    if (!saver_usage_) {
        return delta;
    }
    const helix::SaverUsageWindow w = saver_usage_->window(now);
    delta["saver_shown_sec"] = json(w.shown_sec);
    delta["saver_starts"] = json(w.starts);
    delta["saver_woke_by_touch"] = json(w.woke_by_touch);
    delta["saver_stopped_other"] = json(w.stopped_other);
    delta["saver_too_heavy"] = json(w.too_heavy);
    delta["saver_settled_levels"] = json(w.settled_levels);
    return delta;
}

void TelemetryManager::notify_connection_state_changed(int state) {
    auto now = tracker_now();

    if (state == 2 && !connection_tracking_connected_) {
        // Transitioning to connected from disconnected. The window gets the
        // part of the outage it spans; the longest is the whole outage.
        if (connection_state_start_time_.time_since_epoch().count() > 0) {
            total_disconnected_sec_ += whole_seconds(connection_state_start_time_, now);
            longest_disconnect_sec_ =
                std::max(longest_disconnect_sec_, whole_seconds(outage_start_time_, now));
        }
        connect_count_++;
        connection_tracking_connected_ = true;
        connection_state_start_time_ = now;

        spdlog::trace("[TelemetryManager] Connection state: connected (count={})", connect_count_);
    } else if (state != 2 && connection_tracking_connected_) {
        // Transitioning from connected to disconnected
        if (connection_state_start_time_.time_since_epoch().count() > 0) {
            total_connected_sec_ += whole_seconds(connection_state_start_time_, now);
        }
        disconnect_count_++;
        connection_tracking_connected_ = false;
        connection_state_start_time_ = now;
        outage_start_time_ = now;

        spdlog::trace("[TelemetryManager] Connection state: disconnected (count={})",
                      disconnect_count_);
    } else if (connection_state_start_time_.time_since_epoch().count() == 0) {
        // First state notification — initialize tracking
        connection_tracking_connected_ = (state == 2);
        connection_state_start_time_ = now;
        outage_start_time_ = now;
        if (state == 2) {
            connect_count_++;
        }
        spdlog::trace("[TelemetryManager] Connection tracking initialized (connected={})",
                      connection_tracking_connected_);
    }
}

void TelemetryManager::notify_klippy_state_changed(int state) {
    if (state == 2) {
        klippy_shutdown_count_++;
        spdlog::trace("[TelemetryManager] Klippy shutdown (count={})", klippy_shutdown_count_);
    } else if (state == 3) {
        klippy_error_count_++;
        spdlog::trace("[TelemetryManager] Klippy error (count={})", klippy_error_count_);
    }
}

void TelemetryManager::record_connection_stability() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    const auto now = tracker_now();
    spdlog::debug("[TelemetryManager] Recording connection stability delta (seq={})",
                  snapshot_seq_);
    enqueue_event(build_delta_event("connection_stability", connection_stability_delta(now)));
    reset_connection_window(now);
}

nlohmann::json
TelemetryManager::connection_stability_delta(std::chrono::steady_clock::time_point now) const {
    int connected_sec = total_connected_sec_;
    int disconnected_sec = total_disconnected_sec_;
    int longest_sec = longest_disconnect_sec_;
    if (connection_state_start_time_.time_since_epoch().count() > 0) {
        const int open = whole_seconds(connection_state_start_time_, now);
        if (connection_tracking_connected_) {
            connected_sec += open;
        } else {
            disconnected_sec += open;
            longest_sec = std::max(longest_sec, whole_seconds(outage_start_time_, now));
        }
    }

    json delta;
    delta["session_duration_sec"] = whole_seconds(connection_window_start_, now);
    delta["connect_count"] = connect_count_;
    delta["disconnect_count"] = disconnect_count_;
    delta["total_connected_sec"] = connected_sec;
    delta["total_disconnected_sec"] = disconnected_sec;
    delta["longest_disconnect_sec"] = longest_sec;
    delta["klippy_error_count"] = klippy_error_count_;
    delta["klippy_shutdown_count"] = klippy_shutdown_count_;
    return delta;
}

void TelemetryManager::reset_connection_window(std::chrono::steady_clock::time_point now) {
    if (connection_state_start_time_.time_since_epoch().count() > 0) {
        advance_by_reported(connection_state_start_time_, now);
    }
    advance_by_reported(connection_window_start_, now);
    connect_count_ = 0;
    disconnect_count_ = 0;
    total_connected_sec_ = 0;
    total_disconnected_sec_ = 0;
    longest_disconnect_sec_ = 0;
    klippy_error_count_ = 0;
    klippy_shutdown_count_ = 0;
}

void TelemetryManager::write_update_success_flag(const std::string& config_dir,
                                                 const std::string& version,
                                                 const std::string& from_version,
                                                 const std::string& platform) {
    json flag;
    flag["version"] = version;
    flag["from_version"] = from_version;
    flag["platform"] = platform;

    // Use ISO 8601 timestamp
    auto now = std::chrono::system_clock::now();
    auto tt = std::chrono::system_clock::to_time_t(now);
    struct tm utc {};
    gmtime_r(&tt, &utc);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
    flag["timestamp"] = buf;

    std::string path = config_dir + "/update_success.json";
    std::ofstream ofs(path);
    if (ofs) {
        ofs << helix::json_util::safe_dump(flag);
        spdlog::info("[TelemetryManager] Wrote update success flag: {}", path);
    } else {
        spdlog::error("[TelemetryManager] Failed to write update success flag: {}", path);
    }
}

void TelemetryManager::check_previous_update() {
    std::string flag_path = config_dir_ + "/update_success.json";

    if (!fs::exists(flag_path)) {
        return;
    }

    spdlog::info("[TelemetryManager] Found update success flag from previous session");

    json flag;
    {
        std::ifstream ifs(flag_path);
        if (!ifs) {
            spdlog::warn("[TelemetryManager] Could not open update success flag");
            std::remove(flag_path.c_str());
            return;
        }
        try {
            flag = json::parse(ifs);
        } catch (const json::parse_error& e) {
            spdlog::warn("[TelemetryManager] Malformed update success flag: {}", e.what());
            std::remove(flag_path.c_str());
            return;
        }
    }

    // Always clean up the flag file
    std::remove(flag_path.c_str());

    // The try above covers only json::parse, and it catches parse_error only —
    // neither protects the reads below. A flag file that parsed but isn't an
    // object carries nothing worth reporting, so drop it rather than enqueue an
    // event whose every field reads "unknown".
    if (!flag.is_object()) {
        spdlog::warn("[TelemetryManager] Update success flag is not an object; discarding");
        return;
    }

    if (enabled_.load()) {
        // safe_string, not .value(): the installer writes this file, and a null
        // field (e.g. an unresolved platform) would throw type_error.302 out of
        // .value() — uncaught here, and this runs during telemetry init.
        const std::string version = helix::json_util::safe_string(flag, "version", "unknown");
        auto event = build_update_success_event(
            version, helix::json_util::safe_string(flag, "from_version", "unknown"),
            helix::json_util::safe_string(flag, "platform", "unknown"),
            helix::json_util::safe_string(flag, "timestamp", get_timestamp()));
        enqueue_event(std::move(event));
        save_queue();
        spdlog::info("[TelemetryManager] Enqueued update_success event (version={})", version);
    } else {
        spdlog::debug("[TelemetryManager] Update success event discarded (telemetry disabled)");
    }
}

// Queue Management

size_t TelemetryManager::queue_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

nlohmann::json TelemetryManager::get_queue_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return json(queue_);
}

void TelemetryManager::clear_queue() {
    std::lock_guard<std::mutex> lock(mutex_);
    queue_.clear();
    filament_op_pool_.clear();
    attempted_ = 0;
    // A purge ends the window the count describes. Carrying it forward would
    // mark the first batch after the next opt-in as incomplete when nothing
    // from that window was ever discarded.
    events_dropped_since_send_ = 0;
    spdlog::info("[TelemetryManager] Queue cleared");
}

void TelemetryManager::clear_all_data() {
    clear_queue();
    if (usage_history_) {
        usage_history_->erase();
    }
}

// Transmission

nlohmann::json TelemetryManager::build_batch() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return front_batch_locked();
}

nlohmann::json TelemetryManager::front_batch_locked() const {
    size_t batch_size = std::min(queue_.size(), kMaxBatchSize);
    return json(std::vector<json>(queue_.begin(), queue_.begin() + static_cast<long>(batch_size)));
}

void TelemetryManager::remove_sent_events(size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t to_remove = std::min(count, queue_.size());
    queue_.erase(queue_.begin(), queue_.begin() + static_cast<long>(to_remove));
    in_flight_ = 0;
    attempted_ -= std::min(attempted_, to_remove);
    spdlog::debug("[TelemetryManager] Removed {} sent events, {} remaining", to_remove,
                  queue_.size());

    // The server has no way to tell a quiet window from a lossy one, so a
    // batch that follows a discard is an incomplete record of the span it
    // covers. Reporting it here rather than in enqueue_event() costs one line
    // per send window instead of one per discarded event.
    if (events_dropped_since_send_ > 0) {
        spdlog::warn("[TelemetryManager] {} events were discarded unsent before this batch — "
                     "the window it covers is incomplete",
                     events_dropped_since_send_);
        events_dropped_since_send_ = 0;
    }
}

nlohmann::json TelemetryManager::claim_batch() {
    std::lock_guard<std::mutex> lock(mutex_);
    json batch = front_batch_locked();
    in_flight_ = batch.size();
    attempted_ = std::max(attempted_, in_flight_);
    return batch;
}

void TelemetryManager::release_in_flight() {
    std::lock_guard<std::mutex> lock(mutex_);
    in_flight_ = 0;
}

void TelemetryManager::try_send(bool force) {
    // `force` (crash-bundle consent path) bypasses the opt-in gate and the
    // send-interval backoff, but never the initialized/shutting-down guards.
    if ((!enabled_.load() && !force) || !initialized_.load() || shutting_down_.load()) {
        return;
    }

    if (queue_size() == 0) {
        spdlog::debug("[TelemetryManager] try_send: queue empty, nothing to send");
        return;
    }

    auto now = std::chrono::steady_clock::now();
    int backoff = backoff_multiplier_.load();
    auto interval = next_attempt_delay(backoff);

    if (!force && send_attempted_ && now - last_send_time_ < interval) {
        spdlog::debug("[TelemetryManager] try_send: too soon (backoff={}x), skipping", backoff);
        return;
    }

    // Join the previous send thread if one was started. Reassigning a thread
    // that is still joinable is std::terminate, so this waits for its POST.
    if (send_thread_.joinable()) {
        send_thread_.join();
    }

    auto batch = claim_batch();
    if (batch.empty()) {
        return;
    }

    last_send_time_ = now;
    send_attempted_ = true;

    spdlog::info("[TelemetryManager] Sending batch of {} events", batch.size());

    // Send on background thread; joined on next try_send() call or shutdown().
    // Wrap — EAGAIN under thread exhaustion throws std::system_error ([L083]).
    // claim_batch() above copies the front of queue_ and marks it in flight;
    // events leave only through remove_sent_events() inside do_send on
    // success. If the thread never starts, nothing will release the claim, so
    // it is released here and the next try_send tick retries the same events.
    try {
        send_thread_ = helix::make_thread([this, batch = std::move(batch)]() { do_send(batch); });
    } catch (const std::system_error& e) {
        release_in_flight();
        spdlog::error("[TelemetryManager] Failed to spawn send thread: {} — events remain "
                      "queued for next try_send",
                      e.what());
    }
}

void TelemetryManager::do_send(const nlohmann::json& batch) {
    // However the send ends, its batch stops being in flight.
    struct InFlightRelease {
        TelemetryManager* self;
        ~InFlightRelease() {
            self->release_in_flight();
        }
    } in_flight_release{this};

    try {
        // transport_available() makes no request of its own: off Android it
        // only asks whether a CA bundle exists. It is checked before any HTTPS
        // request because on devices without one (e.g., AD5M stock firmware),
        // glibc's NSS resolver can crash with SIGSEGV during SSL handshake.
        if (!ssl_verified_) {
            if (!helix::ingest::transport_available()) {
                spdlog::warn("[TelemetryManager] No CA certificate bundle found — telemetry "
                             "sends disabled. Set SSL_CERT_FILE or install ca-certificates.");
                // Don't crash — just disable telemetry sends
                send_disabled_ = true;
            }
            ssl_verified_ = true;
        }
        if (send_disabled_) {
            return;
        }

        // One send window drains the whole queue. Sending a single batch per
        // window caps throughput at kMaxBatchSize per kSendInterval, which is
        // below the rate the periodic producers enqueue at, so the queue sits
        // saturated and enqueue_event() discards the oldest events for good
        // (prestonbrown/helixscreen#1476). The bound stops a producer that
        // outruns the drain from spinning this thread.
        nlohmann::json pending = batch;

        for (size_t attempt = 0; attempt < kMaxBatchesPerSend; ++attempt) {
            auto [status_code, resp_body] =
                helix::ingest::post(kEndpointUrl, helix::json_util::safe_dump(pending), 30);

            if (shutting_down_.load()) {
                spdlog::debug("[TelemetryManager] Shutting down, aborting send result processing");
                return;
            }

            if (status_code < 200 || status_code >= 300) {
                // Failure: keep events, increase backoff
                int new_backoff = std::min(backoff_multiplier_.load() * 2, kMaxBackoffMultiplier);
                spdlog::warn(
                    "[TelemetryManager] Send failed (HTTP {}), will retry with backoff={}x",
                    status_code, new_backoff);
                backoff_multiplier_.store(new_backoff);
                return;
            }

            // Success: remove sent events from queue and persist
            spdlog::info("[TelemetryManager] Successfully sent {} events (HTTP {})", pending.size(),
                         status_code);
            remove_sent_events(pending.size());
            save_queue();
            backoff_multiplier_.store(1);

            pending = claim_batch();
            if (pending.empty()) {
                return;
            }
        }

        spdlog::debug("[TelemetryManager] Drain bound reached, {} events left for the next send",
                      queue_size());
    } catch (const std::exception& e) {
        spdlog::error("[TelemetryManager] Send exception: {}", e.what());
        backoff_multiplier_.store(std::min(backoff_multiplier_.load() * 2, kMaxBackoffMultiplier));
    }
}

// Auto-send Scheduler

void TelemetryManager::start_auto_send() {
    discovery_complete_ = true;

    if (!is_enabled()) {
        spdlog::debug("[TelemetryManager] Telemetry disabled, skipping auto-send timer");
        return;
    }

    if (auto_send_timer_) {
        spdlog::debug("[TelemetryManager] Auto-send timer already running");
        return;
    }

    auto_send_initial_fired_ = false;

    auto_send_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (!self)
                return;

            // After the initial delay fires, switch to the normal hourly interval
            if (!self->auto_send_initial_fired_) {
                self->auto_send_initial_fired_ = true;
                lv_timer_set_period(timer, kAutoSendIntervalMs);
            }

            if (self->is_enabled()) {
                self->on_auto_send_tick();
            }
        },
        kInitialSendDelayMs, this);

    spdlog::info("[TelemetryManager] Auto-send timer started (initial delay: {}s, interval: {}s)",
                 kInitialSendDelayMs / 1000, kAutoSendIntervalMs / 1000);

    start_snapshot_timer();
    start_frame_perf_timer();
}

void TelemetryManager::on_auto_send_tick() {
    spdlog::debug("[TelemetryManager] Auto-send timer fired");
    try_send();
    record_memory_snapshot("hourly");
    // Events are not saved as they are enqueued, and the unsent window lives
    // only in memory: both are persisted here.
    save_queue();
    save_accumulator();
}

std::chrono::steady_clock::time_point TelemetryManager::tracker_now() const {
    return manual_clock_ ? *manual_clock_ : std::chrono::steady_clock::now();
}

int64_t TelemetryManager::wall_now_sec() const {
    return manual_wall_sec_ ? *manual_wall_sec_ : static_cast<int64_t>(std::time(nullptr));
}

int64_t TelemetryManager::today_day() const {
    return manual_day_ ? *manual_day_
                       : helix::telemetry::utc_day(static_cast<std::time_t>(wall_now_sec()));
}

void TelemetryManager::persist_usage_history() {
    if (!usage_history_) {
        return;
    }
    if (enabled_.load()) {
        usage_history_->save();
    } else if (usage_history_->has_wizard_state()) {
        usage_history_->save();
    } else {
        usage_history_->erase();
    }
}

void TelemetryManager::notify_wizard_step(const std::string& step, int order) {
    if (shutting_down_.load() || !initialized_.load() || !usage_history_ ||
        !is_telemetry_identifier(step)) {
        return;
    }
    usage_history_->wizard_step(step, order, wizard_time(wall_now_sec(), tracker_now(), boot_id_));
    persist_usage_history();
}

void TelemetryManager::notify_wizard_finished() {
    if (shutting_down_.load() || !initialized_.load() || !usage_history_) {
        return;
    }
    auto reports =
        usage_history_->wizard_finish(wizard_time(wall_now_sec(), tracker_now(), boot_id_));
    if (!enabled_.load()) {
        // Declined: nothing about this setup leaves the device or stays on it.
        usage_history_->erase();
        return;
    }
    for (const auto& report : reports) {
        enqueue_event(build_wizard_run_event(report));
    }
    persist_usage_history();
}

nlohmann::json TelemetryManager::build_wizard_run_event(const nlohmann::json& report) const {
    json event;
    stamp_envelope(event);
    event["event"] = "wizard_run";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    for (const char* key :
         {"furthest_step", "abandoned_step", "completed", "duration_sec", "attempt"}) {
        if (const auto* v = helix::json_util::find_member(report, key)) {
            event[key] = *v;
        }
    }
    return event;
}

namespace {

/// The feature_actions key that marks a run of @p run.
helix::usage::Action run_action(helix::telemetry::TrackedRun run) {
    switch (run) {
    case helix::telemetry::TrackedRun::Coach:
        return helix::usage::Action::CoachRunStarted;
    case helix::telemetry::TrackedRun::PaTower:
        return helix::usage::Action::PaTowerStarted;
    case helix::telemetry::TrackedRun::Calibration:
        return helix::usage::Action::CalibrationRunStarted;
    }
    return helix::usage::Action::CoachRunStarted;
}

constexpr helix::telemetry::TrackedRun kTrackedRuns[] = {helix::telemetry::TrackedRun::Coach,
                                                         helix::telemetry::TrackedRun::PaTower,
                                                         helix::telemetry::TrackedRun::Calibration};

} // namespace

int TelemetryManager::days_since_run(helix::telemetry::TrackedRun run) const {
    // A run counted since the last report ran today; the history has not seen it yet.
    if (helix::usage::pending(run_action(run)) > 0) {
        return 0;
    }
    if (!usage_history_) {
        return helix::kRunAgeCapDays;
    }
    return usage_history_->days_since(run, today_day(), helix::kRunAgeCapDays);
}

void TelemetryManager::add_first_use_days(nlohmann::json& delta) {
    if (!usage_history_) {
        return;
    }
    const int64_t today = today_day();
    usage_history_->first_seen_day(today);
    json first_use = json::object();
    if (const auto* actions = helix::json_util::find_object(delta, "feature_actions")) {
        for (const auto& [k, v] : actions->items()) {
            if (const auto days = usage_history_->mark_first_use(k, today)) {
                first_use[k] = *days;
            }
        }
        for (const auto run : kTrackedRuns) {
            if (actions->contains(std::string(helix::usage::key(run_action(run))))) {
                usage_history_->mark_run(run, today);
            }
        }
    }
    delta["feature_first_use_days"] = std::move(first_use);
    usage_history_->save();
}

void TelemetryManager::stop_auto_send() {
    if (auto_send_timer_) {
        lv_timer_delete(auto_send_timer_);
        auto_send_timer_ = nullptr;
        spdlog::info("[TelemetryManager] Auto-send timer stopped");
    }
    stop_snapshot_timer();
    stop_frame_perf_timer();
    stop_settings_debounce_timer();
}

// Device ID Utilities

std::string TelemetryManager::generate_boot_id() {
    unsigned char bytes[8];
    fill_random_bytes(bytes, sizeof(bytes));
    char hex[17];
    std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x%02x%02x%02x%02x", bytes[0], bytes[1],
                  bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7]);
    return std::string(hex);
}

void TelemetryManager::stamp_envelope(json& event) const {
    event["schema_version"] = kSchemaVersion;
    event["app_version"] = HELIX_VERSION;
    event["app_platform"] = helix::platform::current_key();
    event["app_board"] = helix::board::current_info().key;
    event["boot_id"] = boot_id_;
}

std::string TelemetryManager::generate_uuid_v4() {
    unsigned char bytes[16];
    fill_random_bytes(bytes, sizeof(bytes));

    // Set version 4 (bits 12-15 of time_hi_and_version)
    bytes[6] = (bytes[6] & 0x0F) | 0x40;

    // Set variant RFC 4122 (bits 6-7 of clock_seq_hi_and_reserved)
    bytes[8] = (bytes[8] & 0x3F) | 0x80;

    // Format as 8-4-4-4-12
    char uuid[37];
    std::snprintf(uuid, sizeof(uuid),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", bytes[0],
                  bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8],
                  bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);

    return std::string(uuid);
}

std::string TelemetryManager::hash_device_id(const std::string& uuid, const std::string& salt) {
    // Double-hash: SHA-256(SHA-256(uuid) + salt)
    std::string first_hash = helix::sha256_hex(uuid);
    std::string combined = first_hash + salt;
    return helix::sha256_hex(combined);
}

// Persistence

void TelemetryManager::save_queue() const {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        std::string path = get_queue_path();
        if (helix::text_io::write_file_atomic(path, helix::json_util::safe_dump(json(queue_), 2))) {
            spdlog::trace("[TelemetryManager] Saved {} events to {}", queue_.size(), path);
        } else {
            spdlog::warn("[TelemetryManager] Failed to write queue file {}: {}", path,
                         strerror(errno));
        }
    } catch (const std::exception& e) {
        spdlog::error("[TelemetryManager] Failed to save queue: {}", e.what());
    }
}

void TelemetryManager::load_queue() {
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        std::string path = get_queue_path();
        std::ifstream file(path);
        if (!file.good()) {
            spdlog::debug("[TelemetryManager] No queue file at {}, starting with empty queue",
                          path);
            return;
        }

        // An empty file is not a corrupt queue: start fresh rather than let
        // json::parse() report it as one.
        if (file.peek() == std::ifstream::traits_type::eof()) {
            spdlog::debug("[TelemetryManager] Queue file is empty, starting fresh");
            return;
        }

        json arr = json::parse(file);
        if (!arr.is_array()) {
            spdlog::warn("[TelemetryManager] Queue file is not a JSON array, ignoring");
            return;
        }

        queue_.clear();
        for (auto& event : arr) {
            queue_.push_back(std::move(event));
        }

        while (queue_.size() > kMaxQueueSize) {
            queue_.erase(queue_.begin());
        }

        // A previous process may have delivered any of these without living to
        // remove them, so none is a merge target.
        attempted_ = queue_.size();

        spdlog::info("[TelemetryManager] Loaded {} events from queue", queue_.size());
    } catch (const json::exception& e) {
        spdlog::warn("[TelemetryManager] Failed to parse queue file (corrupt?): {}", e.what());
        queue_.clear();
    } catch (const std::exception& e) {
        spdlog::warn("[TelemetryManager] Failed to load queue: {}", e.what());
    }
}

// Crash Reporting

void TelemetryManager::check_previous_crash() {
    std::string crash_path = config_dir_ + "/crash.txt";

    if (!crash_handler::has_crash_file(crash_path)) {
        spdlog::debug("[TelemetryManager] No crash file found at {}", crash_path);
        return;
    }

    // If update_success.json exists alongside crash.txt, this crash was from
    // the expected post-update restart (old binary dying after install.sh swap).
    // Don't enqueue a crash telemetry event. Don't delete crash.txt here:
    // CrashReporter::consume_crash_file() rotates it to crash_1.txt for
    // offline analysis once the report is handled.
    std::string update_flag = config_dir_ + "/update_success.json";
    std::error_code ec;
    if (fs::exists(update_flag, ec) && !ec) {
        spdlog::info("[TelemetryManager] Crash file is from post-update restart, suppressing");
        had_update_restart_ = true;
        return;
    }

    spdlog::info("[TelemetryManager] Found crash file from previous session");

    auto crash_data = crash_handler::read_crash_file(crash_path);
    if (crash_data.is_null()) {
        spdlog::warn("[TelemetryManager] Failed to parse crash file, skipping telemetry event");
        return;
    }

    // Client-side dedup: skip if this fingerprint is already in the crash
    // history, where it lands when a telemetry event is queued or the
    // reporter's own send succeeds.
    std::string bt0;
    const json* backtrace = helix::json_util::find_array(crash_data, "backtrace");
    if (backtrace && !backtrace->empty()) {
        bt0 = (*backtrace)[0].get<std::string>();
    }
    std::string fp = helix::crash_fingerprint(crash_data.value("signal_name", ""),
                                              crash_data.value("app_version", ""), bt0);
    if (helix::CrashHistory::instance().has_fingerprint(fp)) {
        spdlog::info("[TelemetryManager] Duplicate crash ({}), skipping telemetry event", fp);
        return;
    }

    // Only enqueue if telemetry is enabled (respect user opt-in)
    if (enabled_.load()) {
        enqueue_event(build_crash_event(crash_data));
        save_queue();
        crash_event_queued_ = true;
        spdlog::info("[TelemetryManager] Enqueued crash event (signal={}, name={})",
                     crash_data.value("signal", 0), crash_data.value("signal_name", "unknown"));

        // Record fingerprint so we don't re-send this crash on subsequent boots.
        // CrashReporter also records when its own send succeeds, but that path may
        // not run (user dismisses modal, network down, etc.).
        helix::CrashHistoryEntry hist_entry;
        hist_entry.timestamp = get_timestamp();
        hist_entry.signal_name = crash_data.value("signal_name", "");
        hist_entry.signal = crash_data.value("signal", 0);
        hist_entry.app_version = crash_data.value("app_version", "");
        hist_entry.uptime_sec = crash_data.value("uptime_sec", 0);
        hist_entry.fault_addr = crash_data.value("fault_addr", "");
        hist_entry.fault_code_name = crash_data.value("fault_code_name", "");
        hist_entry.abort_msg = crash_data.value("abort_msg", "");
        hist_entry.sent_via = "telemetry";
        hist_entry.fingerprint = fp;
        helix::CrashHistory::instance().add_entry(hist_entry);
    } else {
        spdlog::debug("[TelemetryManager] Crash event discarded (telemetry disabled)");
    }

    // crash.txt is not removed here: CrashReporter owns its lifecycle. Once the
    // report is sent, saved locally, dismissed or suppressed, consume_crash_file()
    // rotates it to crash_1.txt.
}

namespace {

/// A /proc/self/maps line with its path cut to the file name. The install
/// directory can name the account HelixScreen runs under, and symbolizing a
/// crash needs only the file name, the address range and the file offset.
std::string strip_map_directory(const std::string& line) {
    const size_t path_start = line.find('/');
    const size_t last_slash = line.rfind('/');
    if (path_start == std::string::npos) {
        return line;
    }
    return line.substr(0, path_start) + line.substr(last_slash + 1);
}

/// A whole "0x..." hex string as a number; nullopt for anything else.
std::optional<uint64_t> parse_hex_address(std::string_view text) {
    if (text.size() < 3 || text.size() > 18 || text[0] != '0' ||
        (text[1] != 'x' && text[1] != 'X')) {
        return std::nullopt;
    }
    uint64_t value = 0;
    for (char c : text.substr(2)) {
        int digit = 0;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            return std::nullopt;
        }
        value = (value << 4) | static_cast<uint64_t>(digit);
    }
    return value;
}

std::optional<uint64_t> hex_member(const json& data, const char* key) {
    const std::string text = helix::json_util::safe_string(data, key);
    return parse_hex_address(text);
}

/// The [start, end) addresses of the helix-screen binary's code: the text range
/// the crash handler wrote, or else the binary's executable mapping.
std::optional<std::pair<uint64_t, uint64_t>> binary_code_range(const json& crash_data) {
    const auto start = hex_member(crash_data, "text_start");
    const auto end = hex_member(crash_data, "text_end");
    if (start && end && *start < *end) {
        return std::make_pair(*start, *end);
    }
    const json* maps = helix::json_util::find_array(crash_data, "memory_map");
    if (maps == nullptr) {
        return std::nullopt;
    }
    for (const auto& line : *maps) {
        if (!line.is_string()) {
            continue;
        }
        const auto& text = line.get_ref<const std::string&>();
        const size_t slash = text.rfind('/');
        const size_t dash = text.find('-');
        const size_t space = text.find(' ');
        if (slash == std::string::npos || dash == std::string::npos || space == std::string::npos ||
            dash > space || text.compare(slash + 1, std::string::npos, "helix-screen") != 0 ||
            text.find(" r-xp ") == std::string::npos) {
            continue;
        }
        const auto lo = parse_hex_address("0x" + text.substr(0, dash));
        const auto hi = parse_hex_address("0x" + text.substr(dash + 1, space - dash - 1));
        if (lo && hi && *lo < *hi) {
            return std::make_pair(*lo, *hi);
        }
    }
    return std::nullopt;
}

/// The first backtrace frame inside the helix-screen binary, as "0x..." offset
/// from its load base: stable for one build across devices and ASLR. "" when no
/// frame falls inside the binary or the load base is unknown.
std::string crash_frame_offset(const json& crash_data) {
    const auto base = hex_member(crash_data, "load_base");
    const auto range = binary_code_range(crash_data);
    const json* frames = helix::json_util::find_array(crash_data, "backtrace");
    if (!base || !range || frames == nullptr) {
        return "";
    }
    for (const auto& frame : *frames) {
        if (!frame.is_string()) {
            continue;
        }
        const auto addr = parse_hex_address(frame.get_ref<const std::string&>());
        if (addr && *addr >= range->first && *addr < range->second && *addr >= *base) {
            return fmt::format("{:#x}", *addr - *base);
        }
    }
    return "";
}

} // namespace

nlohmann::json TelemetryManager::build_crash_event(const nlohmann::json& crash_data) const {
    json event;
    stamp_envelope(event);
    // The crash belongs to whichever binary wrote crash.txt, which after an
    // update is not the one running now. Without a recorded version it is unknown.
    event["app_version"] = "unknown";
    event["event"] = "crash";
    event["device_id"] = get_hashed_device_id();

    // Use timestamp from crash file if available, otherwise current time
    const json* timestamp = helix::json_util::find_member(crash_data, "timestamp");
    event["timestamp"] = timestamp ? *timestamp : json(get_timestamp());

    // Copy crash-specific fields (signal info, backtrace, register state).
    // "app_version" is in this list on purpose: it carries the version that crashed.
    for (const char* key : {"signal", "signal_name", "app_version", "uptime_sec", "recorded_by",
                            "backtrace", "fault_addr", "fault_code", "fault_code_name", "reg_pc",
                            "reg_sp", "reg_lr", "reg_bp", "load_base"}) {
        if (const json* value = helix::json_util::find_member(crash_data, key)) {
            event[key] = *value;
        }
    }
    // Only the offset leaves the device, never an absolute address or a path.
    event["crash_frame"] = crash_frame_offset(crash_data);

    // MIPS spells the link register "ra". Forward it under "reg_lr" so the
    // crash worker's Registers table shows the return address alongside PC.
    if (!event.contains("reg_lr")) {
        if (const json* reg_ra = helix::json_util::find_member(crash_data, "reg_ra")) {
            event["reg_lr"] = *reg_ra;
        }
    }

    // The callee-saved registers, so one holding a wrong value reaches the
    // crash event. Argument and scratch registers stay in the local report:
    // at a crash they can hold a piece of user data.
    const auto extra =
        crash_handler::extra_registers(crash_data, crash_handler::RegisterSet::CalleeSaved);
    if (!extra.empty()) {
        json regs = json::object();
        for (const auto& [name, value] : extra) {
            regs[name] = value;
        }
        event["extra_registers"] = std::move(regs);
    }

    // Filter memory map to executable mappings (.so files, main binary) to keep
    // telemetry payload small while retaining the data needed to identify which
    // library a crash PC belongs to.
    if (const json* memory_map = helix::json_util::find_array(crash_data, "memory_map")) {
        json filtered_maps = json::array();
        for (const auto& line : *memory_map) {
            if (!line.is_string()) {
                continue;
            }
            const auto& s = line.get_ref<const std::string&>();
            // Only include executable mappings (r-xp) that map a file
            if (s.find("r-xp") != std::string::npos &&
                (s.find(".so") != std::string::npos ||
                 s.find("helix-screen") != std::string::npos ||
                 s.find("helix_screen") != std::string::npos)) {
                filtered_maps.push_back(strip_map_directory(s));
            }
        }
        if (!filtered_maps.empty()) {
            event["memory_map"] = std::move(filtered_maps);
        }
    }

    return event;
}

bool TelemetryManager::enqueue_crash_event_unconditional() {
    if (!initialized_.load() || shutting_down_.load()) {
        return false;
    }

    // The opt-in boot path (or a prior consent) already captured this crash;
    // don't enqueue a second copy.
    if (crash_event_queued_) {
        spdlog::debug(
            "[TelemetryManager] Crash already queued this session, skipping consent enqueue");
        return false;
    }

    std::string crash_path = config_dir_ + "/crash.txt";
    if (!crash_handler::has_crash_file(crash_path)) {
        return false;
    }

    // A crash alongside update_success.json is the expected post-update restart
    // (old binary dying after the install.sh swap), not a real crash.
    std::string update_flag = config_dir_ + "/update_success.json";
    std::error_code ec;
    if (fs::exists(update_flag, ec) && !ec) {
        spdlog::debug("[TelemetryManager] Consent crash is post-update restart, suppressing");
        return false;
    }

    auto crash_data = crash_handler::read_crash_file(crash_path);
    if (crash_data.is_null()) {
        spdlog::warn("[TelemetryManager] Consent crash: unparseable crash file at {}", crash_path);
        return false;
    }

    // The user explicitly consented to share this crash by sending the bundle,
    // so emit the telemetry crash event regardless of the opt-in setting.
    //
    // Deliberately NO CrashHistory fingerprint dedup here: the caller reaches
    // this only after CrashReporter::try_auto_send() succeeded, which already
    // recorded this crash's fingerprint. A has_fingerprint() check would
    // therefore ALWAYS be true and silently suppress every consent event.
    // Duplicate boot-vs-consent enqueues are prevented by crash_event_queued_
    // above, and the modal is only shown for fresh, non-duplicate crashes
    // (see Application crash-dialog gating on had_update_restart()/is_duplicate()).
    enqueue_event(build_crash_event(crash_data));
    save_queue();
    crash_event_queued_ = true;
    spdlog::info("[TelemetryManager] Enqueued crash event via bundle consent "
                 "(opt-in bypassed, signal={}, name={})",
                 crash_data.value("signal", 0), crash_data.value("signal_name", "unknown"));
    return true;
}

// Internal Helpers

void TelemetryManager::enqueue_event(nlohmann::json event) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (queue_.size() >= kMaxQueueSize) {
        const size_t first_free = std::min(in_flight_, queue_.size());
        const std::string kind = helix::json_util::safe_string(event, "event");
        const bool delta = is_delta_event(event);

        if (delta) {
            // A row a send has attempted may already be stored. It may only be
            // resent as it is, where its key dedups; merging would report its
            // window again under the new seq. Rows of another boot stay apart
            // so per-boot and per-version attribution holds.
            const size_t first_mergeable =
                std::min(std::max(in_flight_, attempted_), queue_.size());
            const std::string boot = helix::json_util::safe_string(event, "boot_id");
            for (size_t i = queue_.size(); i-- > first_mergeable;) {
                if (helix::json_util::safe_string(queue_[i], "event") == kind &&
                    helix::json_util::safe_string(queue_[i], "boot_id") == boot) {
                    merge_older_delta(event, queue_[i]);
                    queue_[i] = std::move(event);
                    spdlog::debug("[TelemetryManager] Queue at capacity ({}), merged {} delta",
                                  kMaxQueueSize, kind);
                    return;
                }
            }
        }

        events_dropped_since_send_++;
        auto victim = std::find_if(queue_.begin() + static_cast<long>(first_free), queue_.end(),
                                   [](const json& queued) { return !is_delta_event(queued); });
        if (victim == queue_.end()) {
            if (delta) {
                spdlog::warn("[TelemetryManager] Queue at capacity ({}) with nothing evictable, "
                             "dropping incoming {} delta: its window is lost",
                             kMaxQueueSize, kind);
            } else {
                spdlog::debug("[TelemetryManager] Queue at capacity ({}) with nothing evictable, "
                              "dropping incoming {} event",
                              kMaxQueueSize, kind);
            }
            return;
        }
        spdlog::debug("[TelemetryManager] Queue at capacity ({}), dropping oldest {} event",
                      kMaxQueueSize, helix::json_util::safe_string(*victim, "event"));
        if (static_cast<size_t>(victim - queue_.begin()) < attempted_) {
            --attempted_;
        }
        queue_.erase(victim);
    }

    queue_.push_back(std::move(event));
    spdlog::trace("[TelemetryManager] Event enqueued, queue size: {}", queue_.size());
}

nlohmann::json TelemetryManager::build_session_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "session";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    // app section
    json app;
    app["version"] = HELIX_VERSION;
    app["platform"] = helix::platform::current_key();
    app["board"] = helix::board::current_info().key;

    if (auto* dm = DisplayManager::instance()) {
        int w = dm->width();
        int h = dm->height();
        if (w > 0 && h > 0) {
            app["display"] = std::to_string(w) + "x" + std::to_string(h);
        }
        if (auto* backend = dm->backend()) {
            app["display_backend"] = display_backend_type_to_string(backend->type());

            // Input type: SDL=mouse, FBDEV/DRM=touch
            if (backend->type() == DisplayBackendType::SDL) {
                app["input_type"] = "mouse";
            } else {
                app["input_type"] = "touch";
            }
        }
        app["has_backlight"] = dm->has_backlight_control();
        app["has_hw_blank"] = dm->uses_hardware_blank();
    }

    // Theme and language (always available, don't depend on DisplayManager)
    app["theme"] = DisplaySettingsManager::instance().get_dark_mode() ? "dark" : "light";
    app["locale"] = SystemSettingsManager::instance().get_language();

    // Which tool (if any) this system can use to read a .zip release archive.
    // Paired with app.version this answers "can this platform go zip-only?":
    // a platform is safe to un-gate once ~100% of its active devices report
    // both a new enough version and zip_tool != "none".
    //
    // Probed at most once per process: available_zip_tool() may exec
    // `python3 -c "import zipfile, zlib"` when no unzip binary exists, which is
    // slow on MIPS hardware, and the answer cannot change while we run.
    // Deliberately OUTSIDE the DisplayManager guard above — this is not a
    // display property, and would silently vanish on headless/early-init.
    static const char* const zip_tool = []() -> const char* {
        switch (UpdateChecker::available_zip_tool(helix::ChildEnvironment::snapshot())) {
        case UpdateChecker::ZipTool::Unzip:
            return "unzip";
        case UpdateChecker::ZipTool::Python:
            return "python";
        case UpdateChecker::ZipTool::None:
            break;
        }
        return "none";
    }();
    app["zip_tool"] = zip_tool;

    // The 3D preview's inputs: what the user picked, whether a driver crash
    // blocked the GPU path, and the renderer once a GL context has existed
    // (the first G-code preview creates it, often after this event).
    app["gcode_render_mode"] =
        helix::gcode_render_mode_name(DisplaySettingsManager::instance().get_gcode_render_mode());
    if (auto* cfg = Config::get_instance()) {
        app["gpu_3d_blocked"] = cfg->get<bool>("/display/gpu_3d_blocked", false);
    }
    add_gl_renderer(app, /*allow_prior_run=*/true);

    app["install_source"] = helix::install_provenance::read_install_source(config_dir_);
    app["host_mod"] = helix::install_provenance::detect_host_mod();

    event["app"] = app;

    // host section (always available, doesn't require printer connection)
    json host;

    {
        struct utsname uts;
        if (uname(&uts) == 0) {
            host["arch"] = std::string(uts.machine);
        }
    }

    // CPU model from /proc/cpuinfo (first "model name" or "Hardware" line)
    {
        std::ifstream cpuinfo("/proc/cpuinfo");
        if (cpuinfo.good()) {
            std::string line;
            while (std::getline(cpuinfo, line)) {
                // x86: "model name	: Intel(R) Core..."
                // ARM: "Hardware	: BCM2711"
                if (line.rfind("model name", 0) == 0 || line.rfind("Hardware", 0) == 0) {
                    auto pos = line.find(':');
                    if (pos != std::string::npos && pos + 2 < line.size()) {
                        host["cpu_model"] = line.substr(pos + 2);
                    }
                    break;
                }
            }
        }
    }

    // Board and SoC from the device tree, GPU kernel driver from the DRM render
    // node: the device tree names the hardware on mainline arm64 boards, where
    // /proc/cpuinfo names neither. Each is absent when unreadable.
    add_host_hardware_identity(host, {"/proc/device-tree", "/sys/firmware/devicetree/base"},
                               "/sys/class/drm");

    // RAM and CPU cores from PlatformCapabilities
    {
        auto caps = helix::PlatformCapabilities::detect();
        if (caps.total_ram_mb > 0) {
            host["ram_total_mb"] = static_cast<int>(caps.total_ram_mb);
        }
        if (caps.cpu_cores > 0) {
            host["cpu_cores"] = caps.cpu_cores;
        }
    }

    // Where the display runs relative to the printer. Derived from the same
    // host-identity check that gates every klippy-UDS feature, so the metric
    // and the gate can never disagree.
    {
        auto* cfg = Config::get_instance();
        const std::string moonraker_host = cfg->get<std::string>(cfg->df() + "moonraker_host", "");
        host["screen_locality"] = helix::screen_locality_for_host(moonraker_host);
    }

    // printer & features sections (require discovery data)
    auto* client = get_moonraker_client();
    if (client) {
        const auto& hw = client->hardware();

        // printer section
        json printer;
        if (!hw.kinematics().empty()) {
            printer["kinematics"] = hw.kinematics();
        }

        BuildVolume bv = hw.build_volume();
        PrinterDetector::apply_nominal_build_volume(
            get_printer_state().profile_state().printer_type(), bv);
        if (bv.x_max > 0 && bv.y_max > 0) {
            // Format as "XxYxZ" using integer dimensions
            std::string vol = std::to_string(static_cast<int>(bv.printable_x())) + "x" +
                              std::to_string(static_cast<int>(bv.printable_y()));
            if (bv.printable_z() > 0) {
                vol += "x" + std::to_string(static_cast<int>(bv.printable_z()));
            }
            printer["build_volume"] = vol;
        }

        if (!hw.mcu().empty()) {
            printer["mcu"] = hw.mcu();
        }
        printer["mcu_count"] = static_cast<int>(hw.mcu_list().empty() ? (hw.mcu().empty() ? 0 : 1)
                                                                      : hw.mcu_list().size());

        // An extruder count is a tool count: strict grammar, shared with
        // detection's tool_count heuristic, so an extruder-prefixed heater
        // that is not a numbered extruder (extruder_mixing,
        // extruder_stepper) must not inflate it.
        printer["extruder_count"] = static_cast<int>(helix::count_extruder_names(hw.heaters()));

        printer["has_heated_bed"] = hw.has_heater_bed();
        printer["has_chamber"] = hw.supports_chamber();

        if (!hw.software_version().empty()) {
            printer["klipper_version"] = hw.software_version();
        }
        if (!hw.moonraker_version().empty()) {
            printer["moonraker_version"] = hw.moonraker_version();
        }

        add_detected_model(printer);

        event["printer"] = printer;

        // features array
        json features = json::array();

        // Leveling
        if (hw.has_bed_mesh())
            features.push_back("bed_mesh");
        if (hw.has_qgl())
            features.push_back("qgl");
        if (hw.has_z_tilt())
            features.push_back("z_tilt");
        if (hw.has_screws_tilt())
            features.push_back("screws_tilt");

        // Hardware
        if (hw.has_probe())
            features.push_back("probe");
        if (hw.has_heater_bed())
            features.push_back("heated_bed");
        if (hw.supports_chamber())
            features.push_back("chamber");
        if (hw.has_accelerometer())
            features.push_back("accelerometer");
        if (hw.has_filament_sensors())
            features.push_back("filament_sensor");
        if (hw.has_led())
            features.push_back("led");
        if (hw.has_speaker())
            features.push_back("speaker");

        // Software
        if (hw.has_firmware_retraction())
            features.push_back("firmware_retraction");
        if (hw.has_exclude_object())
            features.push_back("exclude_object");
        if (hw.has_timelapse())
            features.push_back("timelapse");

        // Spoolman and HelixPlugin from PrinterState
        auto& ps = get_printer_state();
        if (ps.is_spoolman_available()) {
            features.push_back("spoolman");
        }
        if (ps.plugin_status_state().service_has_helix_plugin()) {
            features.push_back("helix_plugin");
        }

        // MMU
        if (const char* feature = ams_backend_row(hw.mmu_type()).telemetry_feature) {
            features.push_back(feature);
        }

        event["features"] = features;

        // Add OS from discovery to host section
        if (!hw.os_version().empty()) {
            host["os"] = hw.os_version();
        }
    }

    // Emit host section (always, even without printer connection)
    if (!host.empty()) {
        event["host"] = host;
    }

    return event;
}

nlohmann::json TelemetryManager::build_print_outcome_event(
    const std::string& outcome, int duration_sec, int phases_completed, float filament_used_mm,
    const std::string& filament_type, int nozzle_temp, int bed_temp,
    const helix::PrintOutcomeDetail& detail) const {
    json event;
    stamp_envelope(event);
    event["event"] = "print_outcome";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["outcome"] = outcome;
    event["duration_sec"] = duration_sec;
    event["phases_completed"] = phases_completed;
    event["filament_used_mm"] = filament_used_mm;
    event["filament_type"] = filament_type;
    event["nozzle_temp"] = nozzle_temp;
    event["bed_temp"] = bed_temp;
    if (detail.progress_pct >= 0) {
        event["progress_pct"] = std::min(detail.progress_pct, 100);
    }
    if (!detail.cancel_origin.empty()) {
        event["cancel_origin"] = detail.cancel_origin;
    }
    if (!detail.failure_class.empty()) {
        event["failure_class"] = detail.failure_class;
    }
    if (detail.cancelled_first_layer >= 0) {
        event["cancelled_first_layer"] = detail.cancelled_first_layer == 1;
    }
    for (const auto& [key, days] :
         {std::pair{"days_since_coach", detail.days_since_coach},
          std::pair{"days_since_pa_tower", detail.days_since_pa_tower},
          std::pair{"days_since_calibration", detail.days_since_calibration}}) {
        if (days >= 0) {
            event[key] = std::min(days, helix::kRunAgeCapDays);
        }
    }

    return event;
}

nlohmann::json TelemetryManager::build_update_failed_event(
    const std::string& reason, const std::string& version, const std::string& platform,
    int http_code, int64_t file_size, int exit_code, const UpdateFailureDetail& detail) const {
    json event;
    stamp_envelope(event);
    event["event"] = "update_failed";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["reason"] = reason;
    event["version"] = version;
    event["from_version"] = HELIX_VERSION;
    event["platform"] = platform;

    if (http_code >= 0) {
        event["http_code"] = http_code;
    }
    if (file_size >= 0) {
        event["file_size"] = file_size;
    }
    if (exit_code >= 0) {
        event["exit_code"] = exit_code;
    }
    if (!detail.transfer_error.empty()) {
        event["transfer_error"] = detail.transfer_error;
        event["transfer_code"] = detail.transfer_code;
    }
    if (!detail.host.empty()) {
        event["host"] = detail.host;
    }
    if (!detail.install_detail.empty()) {
        event["install_detail"] = detail.install_detail;
    }

    return event;
}

nlohmann::json TelemetryManager::build_update_success_event(const std::string& version,
                                                            const std::string& from_version,
                                                            const std::string& platform,
                                                            const std::string& timestamp) const {
    json event;
    stamp_envelope(event);
    event["event"] = "update_success";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = timestamp;
    event["version"] = version;
    event["from_version"] = from_version;
    event["platform"] = platform;

    return event;
}

nlohmann::json TelemetryManager::build_memory_snapshot_event(const std::string& trigger) const {
    json event;
    stamp_envelope(event);
    event["event"] = "memory_snapshot";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["trigger"] = trigger;

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());

    auto stats = helix::MemoryMonitor::get_current_stats();
    event["rss_kb"] = static_cast<int>(stats.vm_rss_kb);
    event["vm_size_kb"] = static_cast<int>(stats.vm_size_kb);
    event["vm_data_kb"] = static_cast<int>(stats.vm_data_kb);
    event["vm_swap_kb"] = static_cast<int>(stats.vm_swap_kb);
    event["vm_peak_kb"] = static_cast<int>(stats.vm_peak_kb);
    event["vm_hwm_kb"] = static_cast<int>(stats.vm_hwm_kb);

    // Smaps breakdown
    helix::SmapsRollup smaps;
    if (helix::read_smaps_rollup(smaps)) {
        event["private_dirty_kb"] = static_cast<int>(smaps.private_dirty_kb);
        event["private_clean_kb"] = static_cast<int>(smaps.private_clean_kb);
        event["shared_clean_kb"] = static_cast<int>(smaps.shared_clean_kb);
        event["pss_kb"] = static_cast<int>(smaps.pss_kb);
    }

    // System memory
    auto sys = helix::get_system_memory_info();
    event["system_total_mb"] = static_cast<int>(sys.total_mb());
    event["system_available_mb"] = static_cast<int>(sys.available_mb());

    // glibc ptmalloc arena stats — fragmentation fingerprint for heap-abort
    // crash classes (#758, #771). uordblks = allocated bytes; fordblks = bytes
    // stranded in the free list. Flat uordblks + growing fordblks is classic
    // fragmentation and is the signal we can't get from RSS alone.
#if defined(HELIX_HAS_MALLINFO2)
    {
        struct mallinfo2 mi = mallinfo2();
        event["malloc_arena_kb"] = static_cast<int>(mi.arena / 1024);
        event["malloc_uordblks_kb"] = static_cast<int>(mi.uordblks / 1024);
        event["malloc_fordblks_kb"] = static_cast<int>(mi.fordblks / 1024);
        event["malloc_hblks"] = static_cast<int>(mi.hblks);
        event["malloc_hblkhd_kb"] = static_cast<int>(mi.hblkhd / 1024);
    }
#elif defined(HELIX_HAS_MALLINFO)
    {
        struct mallinfo mi = mallinfo();
        event["malloc_arena_kb"] = static_cast<int>(mi.arena / 1024);
        event["malloc_uordblks_kb"] = static_cast<int>(mi.uordblks / 1024);
        event["malloc_fordblks_kb"] = static_cast<int>(mi.fordblks / 1024);
        event["malloc_hblks"] = static_cast<int>(mi.hblks);
        event["malloc_hblkhd_kb"] = static_cast<int>(mi.hblkhd / 1024);
    }
#endif

    // What the printer was doing, so a snapshot's memory reads against the
    // print. The PrintJobState value as an int, as memory_warning sends it.
    event["print_state"] =
        helix::telemetry_context::print_state_int.load(std::memory_order_relaxed);

    // Candidate causes for a heap that grows on one device class (#2215): what the
    // Moonraker link, Klipper and the display were doing, and how many descriptors and
    // threads the process holds. The state fields are -1 / 0 until first published; the
    // "_sec" companions are left out when no state was ever published.
    {
        namespace tc = helix::telemetry_context;
        event["conn_state"] = tc::conn_state.code.load(std::memory_order_relaxed);
        if (const int sec = tc::conn_state.seconds_in_state(); sec >= 0) {
            event["conn_state_sec"] = sec;
        }
        event["klippy_state"] = tc::klippy_state_int.load(std::memory_order_relaxed);
        event["display_sleep"] = tc::display_sleep.code.load(std::memory_order_relaxed);
        if (const int sec = tc::display_sleep.seconds_in_state(); sec >= 0) {
            event["display_sleep_sec"] = sec;
        }
    }
    if (const auto fds = helix::read_open_fd_count()) {
        event["fd_count"] = *fds;
    }
    if (const auto threads = helix::read_thread_count()) {
        event["thread_count"] = *threads;
    }
    add_ui_activity(event);

    return event;
}

void TelemetryManager::add_ui_activity(json& event) const {
    namespace tc = helix::telemetry_context;
    // Ids are XML component names, never user text.
    event["top_overlay"] = tc::top_overlay();
    event["top_modal"] = tc::top_modal();

    int timers = 0;
    int anims = 0;
    if (lv_is_initialized()) {
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
            ++timers;
        }
        anims = static_cast<int>(lv_anim_count_running());
    }
    event["lv_timer_count"] = timers;
    event["lv_anim_count"] = anims;
    event["frames_rendered"] =
        static_cast<int64_t>(rendered_frames_total_ - rendered_frames_at_memory_snapshot_);

    event["screensaver_active"] = tc::screensaver_active.load(std::memory_order_relaxed);
    event["awake_hold"] = tc::awake_hold_held.load(std::memory_order_relaxed);
    event["job_holds_machine"] = tc::job_holding_machine.load(std::memory_order_relaxed);
    event["awake_holds_lapsed"] = tc::awake_holds_lapsed.load(std::memory_order_relaxed);

    event["gcode_renderer_loaded"] = tc::gcode_renderer_loaded.load(std::memory_order_relaxed);
    event["gcode_viewer_render_mode"] =
        tc::gcode_viewer_render_mode.load(std::memory_order_relaxed);
    event["gcode_watchdog_kicks"] =
        static_cast<int64_t>(tc::gcode_watchdog_kicks.load(std::memory_order_relaxed) -
                             watchdog_kicks_at_memory_snapshot_);
}

nlohmann::json
TelemetryManager::build_memory_warning_event(const helix::MemoryWarningEvent& warning,
                                             const std::vector<helix::ProcessRss>& top) const {
    json event;
    stamp_envelope(event);
    event["event"] = "memory_warning";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["level"] = helix::pressure_level_to_string(warning.level);
    event["reason"] = warning.reason;
    if (!warning.reason_code.empty()) {
        event["reason_code"] = warning.reason_code;
    }

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());

    // Process stats
    event["rss_kb"] = static_cast<int>(warning.stats.vm_rss_kb);
    event["vm_size_kb"] = static_cast<int>(warning.stats.vm_size_kb);
    event["vm_hwm_kb"] = static_cast<int>(warning.stats.vm_hwm_kb);
    event["vm_swap_kb"] = static_cast<int>(warning.stats.vm_swap_kb);

    // System memory
    event["system_total_mb"] = static_cast<int>(warning.system_info.total_mb());
    event["system_available_mb"] = static_cast<int>(warning.system_info.available_mb());

    // Growth
    event["growth_5min_kb"] = static_cast<int>(warning.growth_5min_kb);

    // Smaps breakdown
    event["private_dirty_kb"] = static_cast<int>(warning.smaps.private_dirty_kb);
    event["private_clean_kb"] = static_cast<int>(warning.smaps.private_clean_kb);
    event["shared_clean_kb"] = static_cast<int>(warning.smaps.shared_clean_kb);
    event["shared_dirty_kb"] = static_cast<int>(warning.smaps.shared_dirty_kb);
    event["pss_kb"] = static_cast<int>(warning.smaps.pss_kb);
    event["swap_pss_kb"] = static_cast<int>(warning.smaps.swap_pss_kb);

    // Context fields — populated by main-thread producers via plain atomics so
    // the monitor thread can read them without locking. Lets us distinguish
    // "3D-renderer-during-print holds memory" from "slow idle creep" without
    // cross-referencing other event streams. (No string mirror — racing reads
    // of std::string across threads is UB; the int IDs are sufficient.)
    event["print_state"] =
        helix::telemetry_context::print_state_int.load(std::memory_order_relaxed);
    event["active_panel"] =
        helix::telemetry_context::active_panel_int.load(std::memory_order_relaxed);
    event["gcode_renderer_loaded"] =
        helix::telemetry_context::gcode_renderer_loaded.load(std::memory_order_relaxed);

    if (!top.empty()) {
        json processes = json::array();
        for (const auto& p : top) {
            processes.push_back({{"name", p.name}, {"rss_mb", p.rss_mb}});
        }
        event["top_processes"] = std::move(processes);
    }

    return event;
}

// Hardware profile helper methods

nlohmann::json TelemetryManager::build_hw_fans_section(const helix::PrinterDiscovery& hw) {
    json fans;
    fans["total"] = static_cast<int>(hw.fans().size());
    int part_cooling = 0, heater_fan = 0, controller_fan = 0, generic = 0;
    for (const auto& fan_name : hw.fans()) {
        if (fan_name.rfind("controller_fan", 0) == 0) {
            controller_fan++;
        } else if (fan_name.rfind("heater_fan", 0) == 0) {
            heater_fan++;
        } else if (fan_name.rfind("fan", 0) == 0) {
            part_cooling++;
        } else {
            generic++;
        }
    }
    fans["part_cooling"] = part_cooling;
    fans["heater_fan"] = heater_fan;
    fans["controller_fan"] = controller_fan;
    fans["generic"] = generic;

    // Name-level data for printer detection analysis
    json names = json::array();
    size_t cap = 200;
    for (const auto& fan_name : hw.fans()) {
        if (names.size() >= cap)
            break;
        names.push_back(fan_name);
    }
    fans["names"] = std::move(names);

    return fans;
}

nlohmann::json TelemetryManager::build_hw_sensors_section(const helix::PrinterDiscovery& hw) {
    json sensors;
    sensors["filament"] = static_cast<int>(helix::FilamentSensorManager::instance().sensor_count());
    sensors["load_cell"] =
        static_cast<int>(helix::sensors::LoadCellManager::instance().sensor_count());
    sensors["temperature_extra"] =
        static_cast<int>(helix::sensors::TemperatureSensorManager::instance().sensor_count());
    sensors["accel"] =
        static_cast<int>(helix::sensors::AccelSensorManager::instance().sensor_count());

    // Name-level data for printer detection analysis
    constexpr size_t cap = 200;
    json temp_names = json::array();
    for (const auto& name : hw.sensors()) {
        if (temp_names.size() >= cap)
            break;
        temp_names.push_back(name);
    }
    sensors["temperature_names"] = std::move(temp_names);

    json fil_names = json::array();
    for (const auto& name : hw.filament_sensor_names()) {
        if (fil_names.size() >= cap)
            break;
        fil_names.push_back(name);
    }
    sensors["filament_names"] = std::move(fil_names);

    return sensors;
}

nlohmann::json TelemetryManager::build_hw_probe_section(const helix::PrinterDiscovery& hw) {
    json probe;
    probe["has_probe"] = hw.has_probe();
    probe["has_bed_mesh"] = hw.has_bed_mesh();
    probe["has_qgl"] = hw.has_qgl();
    probe["has_z_tilt"] = hw.has_z_tilt();
    probe["has_screws_tilt"] = hw.has_screws_tilt();
    return probe;
}

nlohmann::json TelemetryManager::build_hw_capabilities_section(const helix::PrinterDiscovery& hw) {
    json capabilities;
    capabilities["has_chamber"] = hw.supports_chamber();
    capabilities["has_accelerometer"] = hw.has_accelerometer();
    capabilities["has_firmware_retraction"] = hw.has_firmware_retraction();
    capabilities["has_exclude_object"] = hw.has_exclude_object();
    capabilities["has_timelapse"] = hw.has_timelapse();
    capabilities["has_klippain_shaketune"] = hw.has_klippain_shaketune();
    capabilities["has_speaker"] = hw.has_speaker();
    return capabilities;
}

nlohmann::json TelemetryManager::build_hw_ams_section(const helix::PrinterDiscovery& hw) const {
    json ams;
    ams["type"] = ams_type_telemetry_slug(hw.mmu_type());
    ams["unit_count"] = lv_subject_get_int(AmsState::instance().get_backend_count_subject());
    // Bays that exist: the slot-count subject is the index span, which counts a
    // box held at its address while off the bus.
    AmsBackend* ams_backend = AmsState::instance().get_backend();
    ams["total_slots"] = ams_backend ? ams_backend->get_system_info().present_slot_count() : 0;
    return ams;
}

nlohmann::json TelemetryManager::build_hw_macros_section(const helix::PrinterDiscovery& hw) {
    json macros;
    macros["total_count"] = static_cast<int>(hw.macros().size());
    macros["has_helix_macros"] = !hw.helix_macros().empty();
    macros["has_print_start"] = hw.has_macro("PRINT_START");
    // Each flag reports what PrinterDiscovery's macro scan matched (name tables in
    // include/macro_patterns.h and the scan itself), so telemetry never spells names.
    macros["has_nozzle_clean"] = hw.has_nozzle_clean_macro();
    macros["has_heat_soak"] = hw.has_heat_soak_macro();
    macros["has_purge_line"] = hw.has_purge_line_macro();
    macros["led_macro_count"] = static_cast<int>(hw.led_macros().size());

    // Name-level data for printer detection analysis. Sorted, so the report and
    // which names the cap keeps do not depend on the set's hash order.
    std::vector<std::string> sorted(hw.macros().begin(), hw.macros().end());
    std::sort(sorted.begin(), sorted.end());
    constexpr size_t cap = 200;
    if (sorted.size() > cap)
        sorted.resize(cap);
    macros["names"] = sorted;

    return macros;
}

nlohmann::json TelemetryManager::build_hardware_profile_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "hardware_profile";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    try {
        // printer section
        json printer;
        add_detected_model(printer);

        // Moonraker topology
        // Whether HelixScreen runs on the printer or drives it over the network.
        // Omitted, never guessed, when no URL is known: absent has to stay
        // distinguishable from a measured "remote".
        if (auto* topology_api = get_moonraker_api()) {
            if (auto is_local = classify_moonraker_locality(topology_api->get_websocket_url())) {
                event["moonraker_is_local"] = *is_local;
            }
        }

        auto* client = get_moonraker_client();
        if (client) {
            const auto& hw = client->hardware();

            if (!hw.kinematics().empty()) {
                printer["kinematics"] = hw.kinematics();
            }
            event["printer"] = printer;

            auto* detect_api = get_moonraker_api();
            event["detection"] = build_detection_section(detect_api ? detect_api->hardware() : hw);

            // mcus section
            json mcus;
            mcus["primary"] = hw.mcu();
            mcus["count"] = static_cast<int>(hw.mcu_list().empty() ? (hw.mcu().empty() ? 0 : 1)
                                                                   : hw.mcu_list().size());
            if (!hw.mcu_list().empty()) {
                mcus["chips"] = json(hw.mcu_list());
            }
            event["mcus"] = mcus;

            // build_volume section
            // Read from IMoonrakerAPI (not client): the build volume a later
            // configfile read sets lands in the main thread's discovery only
            auto* api = get_moonraker_api();
            BuildVolume bv = api ? api->hardware().build_volume() : hw.build_volume();
            PrinterDetector::apply_nominal_build_volume(
                get_printer_state().profile_state().printer_type(), bv);
            if (bv.x_max > 0 && bv.y_max > 0) {
                json build_volume;
                build_volume["x_mm"] = static_cast<int>(bv.printable_x());
                build_volume["y_mm"] = static_cast<int>(bv.printable_y());
                build_volume["z_mm"] = static_cast<int>(bv.printable_z());
                event["build_volume"] = build_volume;
            }

            // extruders section
            // The same tool count the session event's extruder_count
            // reports, through the same counter.
            json extruders;
            extruders["count"] = static_cast<int>(helix::count_extruder_names(hw.heaters()));
            extruders["has_chamber_heater"] = hw.has_chamber_heater();
            extruders["has_heater_bed"] = hw.has_heater_bed();
            event["extruders"] = extruders;

            event["fans"] = build_hw_fans_section(hw);

            // steppers section
            json steppers;
            steppers["count"] = static_cast<int>(hw.steppers().size());
            json stepper_names = json::array();
            constexpr size_t stepper_cap = 200;
            for (const auto& name : hw.steppers()) {
                if (stepper_names.size() >= stepper_cap)
                    break;
                stepper_names.push_back(name);
            }
            steppers["names"] = std::move(stepper_names);
            event["steppers"] = steppers;

            // leds section
            json leds;
            leds["count"] = static_cast<int>(hw.leds().size());
            leds["has_led_effects"] = hw.has_led_effects();
            json led_names = json::array();
            constexpr size_t led_cap = 200;
            for (const auto& name : hw.leds()) {
                if (led_names.size() >= led_cap)
                    break;
                led_names.push_back(name);
            }
            leds["names"] = std::move(led_names);
            event["leds"] = leds;

            event["sensors"] = build_hw_sensors_section(hw);
            event["probe"] = build_hw_probe_section(hw);
            event["capabilities"] = build_hw_capabilities_section(hw);

            // ams section (only if MMU detected)
            if (hw.mmu_type() != AmsType::NONE) {
                event["ams"] = build_hw_ams_section(hw);
            }

            // tools section
            json tools;
            tools["count"] = ToolState::instance().tool_count();
            tools["is_multi_tool"] = ToolState::instance().is_multi_tool();
            event["tools"] = tools;

            event["macros"] = build_hw_macros_section(hw);

            // Full Klipper object list for detection analysis
            json objects = json::array();
            constexpr size_t obj_cap = 500;
            for (const auto& obj : hw.printer_objects()) {
                if (objects.size() >= obj_cap)
                    break;
                objects.push_back(obj);
            }
            event["printer_objects"] = std::move(objects);
        } else {
            event["printer"] = printer;
        }

        // plugins section
        json plugins;
        plugins["helix_plugin_installed"] =
            get_printer_state().plugin_status_state().service_has_helix_plugin();
        event["plugins"] = plugins;

        // display_backend
        if (auto* dm = DisplayManager::instance()) {
            if (auto* backend = dm->backend()) {
                event["display_backend"] = display_backend_type_to_string(backend->type());
            }
        }

    } catch (const std::exception& e) {
        spdlog::warn("[TelemetryManager] Error building hardware profile: {}", e.what());
    }

    return event;
}

nlohmann::json TelemetryManager::build_settings_snapshot_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "settings_snapshot";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    const auto& active_theme = helix::active_theme();
    bool dark_mode = DisplaySettingsManager::instance().get_dark_mode();
    // theme_name: full theme identifier e.g. "Nord (Dark)", "Catppuccin (Light)"
    event["theme_name"] = active_theme.name + (dark_mode ? " (Dark)" : " (Light)");
    event["theme"] = dark_mode ? "dark" : "light";
    event["brightness_pct"] = DisplaySettingsManager::instance().get_brightness();
    event["screensaver_timeout_sec"] = DisplaySettingsManager::instance().get_display_dim_sec();
    event["screen_blank_timeout_sec"] = DisplaySettingsManager::instance().get_display_sleep_sec();
    const auto& display = DisplaySettingsManager::instance();
    event["screensaver_type"] = display.screensaver_enabled()
                                    ? helix::ui::screensaver_name(static_cast<ScreensaverType>(
                                          display.get_screensaver_type()))
                                    : helix::ui::kScreensaverOffName;
    event["locale"] = SystemSettingsManager::instance().get_language();
    event["sound_enabled"] = AudioSettingsManager::instance().get_sounds_enabled();
    event["auto_update_channel"] = SystemSettingsManager::instance().get_update_channel();
    event["animations_enabled"] = DisplaySettingsManager::instance().get_animations_enabled();
    event["time_format"] =
        DisplaySettingsManager::instance().get_time_format() == TimeFormat::HOUR_12 ? "12h" : "24h";

    // Adoption flags with no overlay or widget visit to derive them from.
    event["spoolman_configured"] = get_printer_state().is_spoolman_available();
    event["theme_changed"] = active_theme.filename != helix::kDefaultTheme;
    auto* cfg = Config::get_instance();
    event["multi_printer"] = cfg && cfg->get_printer_ids().size() > 1;

    // Home widget placement snapshot
    try {
        json widgets = json::array();
        auto& widget_config = helix::cached_panel_widget_config("home");
        for (const auto& page : widget_config.pages()) {
            for (const auto& entry : page.widgets) {
                if (entry.enabled) {
                    widgets.push_back(home_widget_key(strip_instance_suffix(entry.id)));
                }
            }
        }
        event["home_widgets"] = widgets;
    } catch (const std::exception& e) {
        spdlog::debug("[TelemetryManager] Failed to snapshot home widgets: {}", e.what());
    }

    return event;
}

nlohmann::json TelemetryManager::build_delta_event(const char* kind,
                                                   const nlohmann::json& payload) const {
    json event;
    stamp_envelope(event);
    event["event"] = kind;
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    for (const auto& [key, value] : payload.items()) {
        event[key] = value;
    }
    event["snapshot_seq"] = snapshot_seq_;
    event["is_shutdown"] = is_shutdown_snapshot_;
    return event;
}

// Print Start Context + Error Tracking

void TelemetryManager::record_print_start_context(const std::string& source, bool has_thumbnail,
                                                  int64_t file_size_bytes,
                                                  int estimated_duration_sec,
                                                  const std::string& slicer, int tool_count_used,
                                                  bool ams_active) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    spdlog::debug("[TelemetryManager] Recording print start context: source={}, slicer={}", source,
                  slicer);
    auto event = build_print_start_context_event(source, has_thumbnail, file_size_bytes,
                                                 estimated_duration_sec, slicer, tool_count_used,
                                                 ams_active);
    enqueue_event(std::move(event));
}

void TelemetryManager::notify_print_started_in_app() {
    print_started_in_app_.store(true);
}

bool TelemetryManager::consume_print_started_in_app() {
    return print_started_in_app_.exchange(false);
}

void TelemetryManager::notify_print_cancel_requested() {
    print_cancels_requested_.fetch_add(1, std::memory_order_relaxed);
}

void TelemetryManager::record_error(const std::string& category, const std::string& code,
                                    const std::string& context) {
    if (!admit_error(category)) {
        return;
    }
    spdlog::debug("[TelemetryManager] Recording error: category={}, code={}, context={}", category,
                  code, context);
    enqueue_event(build_error_event(category, code, context));
}

void TelemetryManager::record_main_loop_hang(uint32_t stalled_ms,
                                             const helix::HangMemoryContext& memory,
                                             const helix::HangThreadState& thread) {
    if (!admit_error("ui")) {
        return;
    }
    auto event =
        build_error_event("ui", "main_loop_hang", fmt::format("stalled_{}s", stalled_ms / 1000));
    event["active_panel"] =
        helix::telemetry_context::active_panel_int.load(std::memory_order_relaxed);
    std::string overlay = helix::telemetry_context::top_overlay();
    if (!overlay.empty()) {
        event["active_overlay"] = std::move(overlay);
    }
    add_gl_renderer(event);
    if (memory.mem_available_mb) {
        event["mem_available_mb"] = *memory.mem_available_mb;
    }
    event["pressure_level"] = helix::pressure_level_to_string(memory.pressure);
    if (memory.major_faults) {
        event["major_faults"] = *memory.major_faults;
    }
    if (!thread.state.empty()) {
        event["main_state"] = thread.state;
    }
    if (!thread.wchan.empty()) {
        event["main_wchan"] = thread.wchan;
    }
    spdlog::debug("[TelemetryManager] Recording main loop hang: {}", event["context"].dump());
    enqueue_event(std::move(event));
}

void TelemetryManager::add_gl_renderer(nlohmann::json& section, bool allow_prior_run) {
    auto renderer = helix::telemetry_context::gl_renderer();
    if (renderer.name.empty() && allow_prior_run) {
        renderer = helix::telemetry_context::prior_run_gl_renderer();
        if (!renderer.name.empty()) {
            section["gl_identity_prior_run"] = true;
        }
    }
    if (renderer.name.empty()) {
        return;
    }
    section["gl_renderer"] = renderer.name;
    section["gl_software"] = renderer.software;
    if (!renderer.driver.empty()) {
        section["gl_driver"] = renderer.driver;
    }
    if (!renderer.version.empty()) {
        section["gl_version"] = renderer.version;
    }
    section["gpu_denylisted"] = renderer.denylisted;
}

bool TelemetryManager::admit_error(const std::string& category) {
    // Check shutdown/initialized BEFORE touching the mutex — background threads
    // (libhv health timer) can call this after shutdown() has run, and locking a
    // destroyed mutex causes SIGBUS on ARM.
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return false;
    }

    // The category keys the rate-limit map and is sent as-is, so it must be a
    // short identifier.
    if (!is_telemetry_identifier(category)) {
        spdlog::trace("[TelemetryManager] Ignoring error with invalid category");
        return false;
    }

    // Rate limit: max 1 event per category per 5 minutes
    // Guarded by mutex_ since record_error() is called from background threads
    auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = error_rate_limit_.find(category);
        if (it != error_rate_limit_.end() && now - it->second < kErrorRateLimitInterval) {
            spdlog::trace("[TelemetryManager] Error event rate-limited: category={}", category);
            return false;
        }
        error_rate_limit_[category] = now;

        // Prune expired entries to prevent unbounded growth
        if (error_rate_limit_.size() > 200) {
            for (auto prune_it = error_rate_limit_.begin(); prune_it != error_rate_limit_.end();) {
                if (now - prune_it->second >= kErrorRateLimitInterval) {
                    prune_it = error_rate_limit_.erase(prune_it);
                } else {
                    ++prune_it;
                }
            }
        }
    }

    return true;
}

nlohmann::json TelemetryManager::build_print_start_context_event(
    const std::string& source, bool has_thumbnail, int64_t file_size_bytes,
    int estimated_duration_sec, const std::string& slicer, int tool_count_used,
    bool ams_active) const {
    json event;
    stamp_envelope(event);
    event["event"] = "print_start_context";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["source"] = source;
    event["has_thumbnail"] = has_thumbnail;
    event["file_size_bucket"] = bucket_file_size(file_size_bytes);
    event["estimated_duration_bucket"] = bucket_duration(estimated_duration_sec);
    event["slicer"] = slicer;
    event["tool_count_used"] = tool_count_used;
    event["ams_active"] = ams_active;

    return event;
}

nlohmann::json TelemetryManager::build_error_event(const std::string& category,
                                                   const std::string& code,
                                                   const std::string& context) const {
    json event;
    stamp_envelope(event);
    event["event"] = "error_encountered";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["category"] = category;
    event["code"] = code;
    event["context"] = context;

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());

    return event;
}

std::string TelemetryManager::bucket_file_size(int64_t bytes) {
    if (bytes < 1024 * 1024)
        return "<1MB";
    if (bytes < 10 * 1024 * 1024)
        return "1-10MB";
    if (bytes < 50 * 1024 * 1024)
        return "10-50MB";
    if (bytes < 100LL * 1024 * 1024)
        return "50-100MB";
    return "100MB+";
}

std::string TelemetryManager::bucket_duration(int sec) {
    if (sec < 1800)
        return "<30min";
    if (sec < 3600)
        return "30min-1hr";
    if (sec < 14400)
        return "1-4hr";
    if (sec < 43200)
        return "4-12hr";
    return "12hr+";
}

std::string TelemetryManager::bucket_short_duration(int sec) {
    if (sec < 10)
        return "<10s";
    if (sec < 30)
        return "10-30s";
    if (sec < 60)
        return "30-60s";
    if (sec < 120)
        return "1-2min";
    if (sec < 300)
        return "2-5min";
    if (sec < 900)
        return "5-15min";
    if (sec < 3600)
        return "15-60min";
    return "1hr+";
}

// Filament operations

void TelemetryManager::record_filament_op(const std::string& backend,
                                          helix::telemetry::FilamentOp op,
                                          helix::telemetry::FilamentOpOutcome outcome,
                                          helix::telemetry::FilamentOpError error, int duration_sec,
                                          bool during_print) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }
    using namespace helix::telemetry;
    const bool success = outcome == FilamentOpOutcome::Succeeded;
    FilamentOpTally tally{backend,      op, outcome, error, bucket_short_duration(duration_sec),
                          during_print, 1};
    const std::string key = fmt::format(
        "{}|{}|{}|{}|{}|{}", backend, filament_op_name(op), filament_op_outcome_name(outcome),
        filament_op_error_name(error), tally.duration_bucket, during_print);
    bool queue_now = false;
    bool pool_full = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = tracker_now();
        auto last = filament_op_last_failure_.find(key);
        queue_now = !success && filament_op_failures_ < kMaxFilamentOpFailures &&
                    (last == filament_op_last_failure_.end() ||
                     now - last->second >= kFilamentOpRepeatInterval);
        auto pooled = filament_op_pool_.find(key);
        if (queue_now) {
            // The repeats pooled since the last one alike ride on this event.
            if (pooled != filament_op_pool_.end()) {
                tally.count += pooled->second.count;
                filament_op_pool_.erase(pooled);
            }
            filament_op_last_failure_[key] = now;
            ++filament_op_failures_;
        } else if (pooled != filament_op_pool_.end()) {
            ++pooled->second.count;
        } else {
            filament_op_pool_.emplace(key, tally);
        }
        pool_full = filament_op_pool_.size() > kMaxPooledFilamentOps;
    }
    spdlog::debug("[TelemetryManager] filament_op {}: {} ({}s)", queue_now ? "queued" : "pooled",
                  key, duration_sec);
    if (queue_now) {
        enqueue_event(build_filament_op_event(tally));
    }
    if (pool_full) {
        flush_filament_ops();
    }
}

void TelemetryManager::flush_filament_ops() {
    std::unordered_map<std::string, FilamentOpTally> pool;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pool.swap(filament_op_pool_);
    }
    // Built now, so each is stamped when its tally closes.
    for (const auto& [key, tally] : pool) {
        enqueue_event(build_filament_op_event(tally));
    }
}

void TelemetryManager::record_calibration_outcome(const std::string& type,
                                                  helix::telemetry::CalibrationOutcome outcome,
                                                  helix::telemetry::FailureClass failure_class,
                                                  int duration_sec) {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }
    if (!is_telemetry_identifier(type)) {
        spdlog::trace("[TelemetryManager] Ignoring calibration outcome with invalid type");
        return;
    }
    spdlog::debug("[TelemetryManager] Recording calibration outcome: {} {} ({}s)", type,
                  helix::telemetry::calibration_outcome_name(outcome), duration_sec);
    enqueue_event(build_calibration_outcome_event(type, outcome, failure_class, duration_sec));
}

nlohmann::json TelemetryManager::build_calibration_outcome_event(
    const std::string& type, helix::telemetry::CalibrationOutcome outcome,
    helix::telemetry::FailureClass failure_class, int duration_sec) const {
    json event;
    stamp_envelope(event);
    event["event"] = "calibration_outcome";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["type"] = type;
    event["outcome"] = helix::telemetry::calibration_outcome_name(outcome);
    event["failure_class"] = helix::telemetry::failure_class_name(failure_class);
    event["duration_bucket"] = bucket_short_duration(duration_sec);
    return event;
}

nlohmann::json TelemetryManager::build_filament_op_event(const FilamentOpTally& tally) const {
    using namespace helix::telemetry;
    json event;
    stamp_envelope(event);
    event["event"] = "filament_op";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["backend"] = tally.backend;
    event["op"] = filament_op_name(tally.op);
    event["outcome"] = filament_op_outcome_name(tally.outcome);
    event["error_class"] = filament_op_error_name(tally.error);
    event["duration_bucket"] = tally.duration_bucket;
    event["during_print"] = tally.during_print;
    event["count"] = tally.count;
    return event;
}

std::string TelemetryManager::get_hashed_device_id() const {
    // Safe without mutex: device_uuid_ and device_salt_ are immutable after
    // init() completes, and callers verify initialized_ flag before calling
    return hash_device_id(device_uuid_, device_salt_);
}

std::string TelemetryManager::get_timestamp() const {
    auto now = std::chrono::system_clock::now();
    auto time_t_now = std::chrono::system_clock::to_time_t(now);

    struct tm utc_tm;
#ifdef _WIN32
    gmtime_s(&utc_tm, &time_t_now);
#else
    gmtime_r(&time_t_now, &utc_tm);
#endif

    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm);
    return std::string(buf);
}

namespace {

/// The uuid and salt a device identity document holds, or nullopt when it is
/// unreadable or lacks either.
std::optional<std::pair<std::string, std::string>> read_device_identity(const std::string& path) {
    const json data = json::parse(helix::text_io::read_file(path).value_or(""), nullptr, false);
    if (!data.is_object()) {
        return std::nullopt;
    }
    std::string uuid = helix::json_util::safe_string(data, "uuid", "");
    std::string salt = helix::json_util::safe_string(data, "salt", "");
    if (uuid.empty() || salt.empty()) {
        return std::nullopt;
    }
    return std::make_pair(std::move(uuid), std::move(salt));
}

} // namespace

void helix::telemetry::move_device_identity(const std::string& from, const std::string& to) {
    std::error_code ec;
    if (from == to || !fs::exists(from, ec)) {
        return;
    }
    const auto old_identity = read_device_identity(from);
    if (old_identity && fs::exists(to, ec) && !read_device_identity(to)) {
        const auto stamp = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
        const std::string aside = fmt::format("{}.unreadable-{}", to, stamp);
        fs::rename(to, aside, ec);
        if (ec) {
            spdlog::error("[TelemetryManager] Keeping {}: could not set unreadable {} aside: {}",
                          from, to, ec.message());
            return;
        }
        spdlog::warn("[TelemetryManager] Set unreadable device identity {} aside as {}", to, aside);
    }
    if (fs::exists(to, ec)) {
        if (old_identity && read_device_identity(to) == old_identity) {
            fs::remove(from, ec);
            spdlog::info("[TelemetryManager] Removed duplicate device identity {}", from);
        } else {
            spdlog::warn("[TelemetryManager] Keeping {}: {} already holds a different identity",
                         from, to);
        }
        return;
    }
    if (!old_identity) {
        spdlog::warn("[TelemetryManager] Not moving unreadable device identity {}", from);
        return;
    }
    const auto bytes = helix::text_io::read_file(from);
    if (!bytes ||
        !helix::text_io::write_file_atomic(to, *bytes, helix::text_io::Durability::Fsync)) {
        spdlog::error("[TelemetryManager] Could not move device identity {} -> {}", from, to);
        return;
    }
    fs::remove(from, ec);
    spdlog::info("[TelemetryManager] Moved device identity {} -> {}", from, to);
}

void TelemetryManager::ensure_device_id() {
    std::lock_guard<std::mutex> lock(mutex_);

    const std::string device_path = get_device_id_path();
    helix::telemetry::move_device_identity(
        config_dir_ + "/" + helix::telemetry::kDeviceIdentityFile, device_path);

    if (const auto identity = read_device_identity(device_path)) {
        device_uuid_ = identity->first;
        device_salt_ = identity->second;
        spdlog::info("[TelemetryManager] Loaded device identity from {}", device_path);
        return;
    }
    if (std::error_code ec; fs::exists(device_path, ec)) {
        spdlog::warn("[TelemetryManager] Device file missing uuid/salt, regenerating");
    }

    device_uuid_ = generate_uuid_v4();
    device_salt_ = generate_uuid_v4(); // Salt is also a random UUID for simplicity

    spdlog::info("[TelemetryManager] Generated new device identity");

    json data;
    data["uuid"] = device_uuid_;
    data["salt"] = device_salt_;
    if (helix::text_io::write_file_atomic(device_path, helix::json_util::safe_dump(data, 2),
                                          helix::text_io::Durability::Fsync)) {
        spdlog::debug("[TelemetryManager] Saved device identity to {}", device_path);
    } else {
        spdlog::error("[TelemetryManager] Failed to write device identity to {}", device_path);
    }
}

// Persistence Paths

std::string TelemetryManager::get_queue_path() const {
    return config_dir_ + "/telemetry_queue.json";
}

std::string TelemetryManager::get_device_id_path() const {
    return identity_dir_ + "/" + helix::telemetry::kDeviceIdentityFile;
}

// Frame Time Sampling

void TelemetryManager::record_frame_time(uint32_t frame_time_us) {
    // Skip idle frames where LVGL did no rendering work.
    // Validated on Pi 4 (DRM/dumb buffers): minimum real render is ~1.3ms,
    // giving 2.6x safety margin above 500µs threshold.
    if (frame_time_us < kIdleFrameThresholdUs)
        return;
    ++rendered_frames_total_;

    // Always record even when telemetry is disabled to keep the buffer warm —
    // if telemetry is re-enabled mid-session the first snapshot has real data.
    // No mutex needed — LVGL thread only.
    auto& sample = frame_ring_[frame_ring_idx_ % kFrameRingSize];
    sample.frame_time_us = frame_time_us;
    sample.panel_id = current_panel_id_;
    frame_ring_idx_++;
    frame_ring_count_++;
}

nlohmann::json TelemetryManager::build_performance_snapshot_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "performance_snapshot";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();
    event["snapshot_seq"] = snapshot_seq_;
    event["is_shutdown"] = is_shutdown_snapshot_;
    // The session event usually goes out before the first 3D preview creates a
    // GL context; the hourly snapshot carries the renderer from then on.
    add_gl_renderer(event);

    size_t count = std::min(frame_ring_count_, kFrameRingSize);
    if (count == 0) {
        event["frame_time_p50_ms"] = 0;
        event["frame_time_p95_ms"] = 0;
        event["frame_time_p99_ms"] = 0;
        event["dropped_frame_count"] = 0;
        event["total_frame_count"] = 0;
        event["worst_panel"] = "";
        event["worst_panel_p95_ms"] = 0;
        return event;
    }

    std::vector<uint32_t> times;
    times.reserve(count);
    int dropped = 0;
    std::unordered_map<uint16_t, std::vector<uint32_t>> per_panel;

    size_t start = (frame_ring_count_ > kFrameRingSize) ? (frame_ring_idx_ % kFrameRingSize) : 0;
    for (size_t i = 0; i < count; ++i) {
        size_t idx = (start + i) % kFrameRingSize;
        uint32_t ft = frame_ring_[idx].frame_time_us;
        times.push_back(ft);
        if (ft > kDroppedFrameThresholdUs)
            dropped++;
        per_panel[frame_ring_[idx].panel_id].push_back(ft);
    }

    std::sort(times.begin(), times.end());

    auto percentile = [&](double p) -> int {
        size_t idx = static_cast<size_t>(p * static_cast<double>(times.size() - 1));
        return static_cast<int>(times[idx] / 1000);
    };

    event["frame_time_p50_ms"] = percentile(0.50);
    event["frame_time_p95_ms"] = percentile(0.95);
    event["frame_time_p99_ms"] = percentile(0.99);
    event["dropped_frame_count"] = dropped;
    // Same window as `dropped`: both come from the ring's retained samples, so
    // dropped / total is a true rate even after the ring wraps.
    event["total_frame_count"] = static_cast<int64_t>(count);

    // Per-panel breakdown
    json panels_obj = json::object();
    std::string worst_panel;
    int worst_p95 = 0;

    for (auto& panel_entry : per_panel) {
        uint16_t pid = panel_entry.first;
        auto& ptimes = panel_entry.second;
        if (pid >= panel_names_.size())
            continue;

        std::sort(ptimes.begin(), ptimes.end());
        size_t n = ptimes.size();

        auto panel_pct = [&](double p) -> int {
            size_t idx = static_cast<size_t>(p * static_cast<double>(n - 1));
            return static_cast<int>(ptimes[idx] / 1000);
        };

        int p95_ms = panel_pct(0.95);
        if (p95_ms > worst_p95) {
            worst_p95 = p95_ms;
            worst_panel = panel_names_[pid];
        }

        int over_budget = 0;
        for (auto ft : ptimes) {
            if (ft > kDroppedFrameThresholdUs)
                over_budget++;
        }

        json panel_stats;
        panel_stats["p50_ms"] = panel_pct(0.50);
        panel_stats["p95_ms"] = p95_ms;
        panel_stats["p99_ms"] = panel_pct(0.99);
        panel_stats["max_ms"] = static_cast<int>(ptimes.back() / 1000);
        panel_stats["frames"] = static_cast<int>(n);
        panel_stats["over_budget_pct"] =
            std::round(static_cast<double>(over_budget) / static_cast<double>(n) * 1000.0) / 10.0;

        panels_obj[panel_names_[pid]] = panel_stats;
    }

    event["worst_panel"] = worst_panel;
    event["worst_panel_p95_ms"] = worst_p95;
    event["panels"] = panels_obj;

    return event;
}

void TelemetryManager::record_performance_snapshot() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load())
        return;

    // Skip if no active frames were recorded since last snapshot
    if (frame_ring_count_ == 0) {
        spdlog::debug("[TelemetryManager] Skipping frame perf snapshot — no active frames");
        return;
    }

    spdlog::debug("[TelemetryManager] Recording performance snapshot (seq={})", snapshot_seq_);
    auto event = build_performance_snapshot_event();
    enqueue_event(event);

    frame_ring_count_ = 0;
    frame_ring_idx_ = 0;
}

// Settings Changes Event

void TelemetryManager::notify_setting_changed(const std::string& setting_name,
                                              const std::string& old_value,
                                              const std::string& new_value) {
    if (!enabled_.load() || !initialized_.load() || shutting_down_.load())
        return;

    pending_settings_changes_.push_back({setting_name, old_value, new_value});
    spdlog::trace("[TelemetryManager] Setting changed: {}='{}' -> '{}'", setting_name, old_value,
                  new_value);

    start_settings_debounce_timer();
}

void TelemetryManager::flush_settings_changes() {
    if (pending_settings_changes_.empty() || !enabled_.load())
        return;

    auto event = build_settings_changes_event();
    enqueue_event(event);
    pending_settings_changes_.clear();
}

nlohmann::json TelemetryManager::build_settings_changes_event() const {
    json event;
    stamp_envelope(event);
    event["event"] = "settings_changes";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    json changes = json::array();
    for (const auto& c : pending_settings_changes_) {
        changes.push_back(
            {{"setting", c.setting}, {"old_value", c.old_value}, {"new_value", c.new_value}});
    }
    event["changes"] = changes;
    return event;
}

void TelemetryManager::start_settings_debounce_timer() {
    if (settings_debounce_timer_) {
        lv_timer_reset(settings_debounce_timer_);
        return;
    }

    settings_debounce_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (self && !self->shutting_down_.load()) {
                self->flush_settings_changes();
            }
            lv_timer_delete(timer);
            if (self)
                self->settings_debounce_timer_ = nullptr;
        },
        kSettingsDebounceMs, this);
    lv_timer_set_repeat_count(settings_debounce_timer_, 1);
}

void TelemetryManager::stop_settings_debounce_timer() {
    if (settings_debounce_timer_) {
        lv_timer_delete(settings_debounce_timer_);
        settings_debounce_timer_ = nullptr;
    }
}

// AsyncLifetimeGuard skip-rate telemetry
//
// `helix::async_lifetime::note_skipped` is called from the three skip paths in
// include/async_lifetime_guard.h. The counters accumulate per-tag and are
// drained here on the periodic snapshot timer (and once at shutdown) so each
// event represents the delta window since the previous flush. A hot producer
// in this event is the early signal that an owner is repeatedly dying with
// pending work — the shape of bug 5KNWUEKY before it crashed (#1165).

void TelemetryManager::record_async_lifetime_snapshot() {
    // Drain first, unconditionally. The counters are global and always
    // accumulating, so an early return that skipped the drain would let a
    // telemetry-disabled span pile up and the next opt-in
    // (`set_enabled(true)`) would report a whole-session total as if it were
    // one window.
    auto snap = helix::async_lifetime::take_snapshot();

    if (shutting_down_.load() || !initialized_.load() || !enabled_.load()) {
        return;
    }

    // Skip empty windows: no deferred callbacks were dropped since the last
    // flush, so the event carries no signal and only burns an enqueue slot.
    // The shutdown flush is exempt — a zero-count shutdown event confirms the
    // session ended cleanly with no orphan work.
    if (snap.total == 0 && !is_shutdown_snapshot_) {
        return;
    }

    enqueue_event(build_async_lifetime_snapshot_event(snap));
}

nlohmann::json TelemetryManager::build_async_lifetime_snapshot_event(
    const helix::async_lifetime::SkipSnapshot& snap) const {
    json event;
    stamp_envelope(event);
    event["event"] = "async_lifetime_skips";
    event["device_id"] = get_hashed_device_id();
    event["timestamp"] = get_timestamp();

    auto now = std::chrono::steady_clock::now();
    auto uptime = std::chrono::duration_cast<std::chrono::seconds>(now - init_time_);
    event["uptime_sec"] = static_cast<int>(uptime.count());
    event["is_shutdown"] = is_shutdown_snapshot_;

    event["total_skips"] = snap.total;
    event["other_count"] = snap.other_count;

    json tags = json::array();
    for (const auto& entry : snap.entries) {
        tags.push_back({{"tag", entry.tag}, {"count", entry.count}});
    }
    event["tags"] = std::move(tags);

    if (snap.total > 0) {
        spdlog::info("[TelemetryManager] AsyncLifetime skip snapshot: total={} distinct={}",
                     snap.total, snap.entries.size());
    } else {
        spdlog::debug("[TelemetryManager] AsyncLifetime skip snapshot: zero skips in window");
    }

    return event;
}

// Periodic Snapshot

void TelemetryManager::fire_periodic_snapshot() {
    if (shutting_down_.load() || !initialized_.load() || !enabled_.load())
        return;

    spdlog::info("[TelemetryManager] Firing periodic snapshot (seq={})", snapshot_seq_);

    record_panel_usage();
    record_connection_stability();
    record_screensaver_usage();
    record_async_lifetime_snapshot();
    flush_filament_ops();

    snapshot_seq_++;
    // Queue first: if power is lost before the accumulator is rewritten, the
    // stale accumulator carries this window's key and recovery skips it.
    save_queue();
    save_accumulator();
}

void TelemetryManager::start_snapshot_timer() {
    if (snapshot_timer_)
        return;

    spdlog::debug("[TelemetryManager] Starting snapshot timer (interval={}ms)",
                  kSnapshotIntervalMs);

    snapshot_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (self && !self->shutting_down_.load()) {
                self->fire_periodic_snapshot();
            }
        },
        kSnapshotIntervalMs, this);
}

void TelemetryManager::stop_snapshot_timer() {
    if (snapshot_timer_) {
        lv_timer_delete(snapshot_timer_);
        snapshot_timer_ = nullptr;
    }
}

void TelemetryManager::start_frame_perf_timer() {
    if (frame_perf_timer_)
        return;

    spdlog::debug("[TelemetryManager] Starting frame perf timer (interval={}ms)",
                  kFramePerfIntervalMs);

    frame_perf_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<TelemetryManager*>(lv_timer_get_user_data(timer));
            if (self && !self->shutting_down_.load()) {
                self->record_performance_snapshot();
            }
        },
        kFramePerfIntervalMs, this);
}

void TelemetryManager::stop_frame_perf_timer() {
    if (frame_perf_timer_) {
        lv_timer_delete(frame_perf_timer_);
        frame_perf_timer_ = nullptr;
    }
}

void TelemetryManager::save_accumulator() const {
    if (config_dir_.empty())
        return;

    const auto now = tracker_now();
    json state;
    state["boot_id"] = boot_id_;
    state["snapshot_seq"] = snapshot_seq_;
    state["app_version"] = HELIX_VERSION;
    state["app_platform"] = helix::platform::current_key();
    state["app_board"] = helix::board::current_info().key;
    state["persisted_at"] = get_timestamp();
    state["panel_usage"] = panel_usage_delta(now);
    state["connection_stability"] = connection_stability_delta(now);
    state["screensaver_usage"] = screensaver_usage_delta(now);

    const std::string path = (fs::path(config_dir_) / kAccumulatorFile).string();
    if (helix::text_io::write_file_atomic(path, helix::json_util::safe_dump(state, 2))) {
        spdlog::debug("[TelemetryManager] Accumulator saved to {} (seq={})", path, snapshot_seq_);
    } else {
        spdlog::warn("[TelemetryManager] Failed to save accumulator to {}: {}", path,
                     strerror(errno));
    }
}

void TelemetryManager::recover_accumulator() {
    const auto path = fs::path(config_dir_) / kAccumulatorFile;
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return;
    }

    json state;
    {
        std::ifstream ifs(path);
        state = json::parse(ifs, nullptr, false);
    }

    const std::string boot =
        state.is_object() ? helix::json_util::safe_string(state, "boot_id") : std::string();
    const int seq = state.is_object() ? helix::json_util::safe_int(state, "snapshot_seq", -1) : -1;
    if (boot.empty() || seq < 0) {
        // Not a delta accumulator (unparseable, or cumulative totals with no
        // boot to attribute them to). Sending it would double count.
        spdlog::info("[TelemetryManager] Discarding unrecoverable accumulator file {}",
                     path.string());
        fs::remove(path, ec);
        return;
    }

    if (!enabled_.load()) {
        spdlog::debug("[TelemetryManager] Accumulator discarded (telemetry disabled)");
        fs::remove(path, ec);
        return;
    }

    int recovered = 0;
    for (const char* kind : kDeltaKinds) {
        const auto* payload = helix::json_util::find_object(state, kind);
        if (payload == nullptr || !delta_has_activity(*payload)) {
            continue;
        }

        bool already_queued = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            already_queued = std::any_of(queue_.begin(), queue_.end(), [&](const json& e) {
                return helix::json_util::safe_string(e, "event") == kind &&
                       helix::json_util::safe_string(e, "boot_id") == boot &&
                       helix::json_util::safe_int(e, "snapshot_seq", -1) == seq;
            });
        }
        if (already_queued) {
            spdlog::debug("[TelemetryManager] Recovered {} seq={} is already queued", kind, seq);
            continue;
        }

        // Stamp, then restore the identity of the boot that accumulated it: its build,
        // platform and board, not the running binary's.
        json recovered_payload = *payload;
        if (std::string_view(kind) == "panel_usage") {
            sanitize_panel_usage(recovered_payload);
        }
        json event = build_delta_event(kind, recovered_payload);
        event["boot_id"] = boot;
        event["snapshot_seq"] = seq;
        event["is_shutdown"] = false;
        // A file written by a build that did not record its platform and board leaves
        // them "unknown": the current binary may be a different build of the device.
        event["app_version"] = helix::json_util::safe_string(state, "app_version", "unknown");
        event["app_platform"] = helix::json_util::safe_string(state, "app_platform", "unknown");
        event["app_board"] = helix::json_util::safe_string(state, "app_board", "unknown");
        event["timestamp"] = helix::json_util::safe_string(state, "persisted_at", get_timestamp());
        enqueue_event(std::move(event));
        ++recovered;
    }

    // The queue must hold the recovered deltas before the file goes, or a
    // second power cut loses them.
    if (recovered > 0) {
        save_queue();
    }
    fs::remove(path, ec);
    spdlog::info("[TelemetryManager] Recovered {} delta(s) from boot {} (seq={})", recovered, boot,
                 seq);
}

// Print Outcome Observer

namespace {

/// Tracks the previous print state to detect transitions to terminal states
// RAW_PRINT_STATE_OK: telemetry classifies the printer's own transitions.
// FIRST-TICK: seeded to STANDBY, so connecting to an already-running printer
// reads as one STANDBY -> PRINTING edge and resets the phase tracker. Harmless -
// nothing has been collected at that point - but do not copy the pattern into a
// site where a false first edge would discard data.
PrintJobState s_telemetry_prev_state = PrintJobState::STANDBY;

/// Guards against false completion on startup (first update may be stale)
bool s_telemetry_first_update = false;

/// Tracks the highest print start phase reached during the current print.
/// PrintStartPhase resets to IDLE after startup completes, so we capture the
/// max value seen to report how many phases were completed.
int s_telemetry_max_phase = 0;

/// Cached filament metadata from file metadata fetch at print start.
/// Written via queue_update (main thread), read on main thread at print end.
std::string s_telemetry_filament_type;
float s_telemetry_filament_used_mm = 0.0f;

/// Highest nozzle and bed targets (decidegrees) set while the job ran. End and
/// cancel gcode turn the heaters off before the printer reports the job over,
/// so the targets read at that moment are usually zero.
int s_telemetry_peak_nozzle_deci = 0;
int s_telemetry_peak_bed_deci = 0;

void sample_target_peaks() {
    auto& temps = get_printer_state().temperature_state();
    s_telemetry_peak_nozzle_deci =
        std::max(s_telemetry_peak_nozzle_deci,
                 lv_subject_get_int(temps.get_active_extruder_target_subject()));
    s_telemetry_peak_bed_deci =
        std::max(s_telemetry_peak_bed_deci, lv_subject_get_int(temps.get_bed_target_subject()));
}

void reset_target_peaks() {
    s_telemetry_peak_nozzle_deci = 0;
    s_telemetry_peak_bed_deci = 0;
}

void on_target_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    if (s_telemetry_first_update && printer_has_job(s_telemetry_prev_state)) {
        sample_target_peaks();
    }
}

/// Highest print progress (0-100) the job reached. A cancel macro can reset
/// the file position before the printer reports the job over.
int s_telemetry_peak_progress = 0;

/// Highest layer the job reported; 0 when the slicer sent no layer info.
int s_telemetry_peak_layer = 0;

/// The loaded filament's material, as the filament database names it, seen
/// while the job ran: the fallback for a file whose metadata names none. End
/// gcode often unloads before the job is reported over.
std::string s_telemetry_lane_material;

/// The active lane's material, else the active spool's, by the name of the
/// shipped filament database row it matches. A material only the user defined
/// (free text they typed), or one no row knows, reads as empty and is never sent.
std::string active_material_type() {
    const auto active = helix::get_active_material();
    if (!active) {
        return {};
    }
    const auto shipped = filament::find_shipped_material(active->material_name);
    return shipped ? shipped->name : std::string();
}

/// cancels_sent() when the job started: a cancel the screen sent while the
/// job ran moves it.
uint32_t s_telemetry_cancels_at_start = 0;

/// Every cancel the screen has sent: through the job API, and as a macro.
uint32_t cancels_sent() {
    auto* api = get_moonraker_api();
    return (api ? api->job().cancels_sent() : 0) +
           TelemetryManager::instance().print_cancels_requested();
}

void sample_lane_material() {
    if (s_telemetry_lane_material.empty()) {
        s_telemetry_lane_material = active_material_type();
    }
}

void on_layer_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* subject) {
    if (s_telemetry_first_update && printer_has_job(s_telemetry_prev_state)) {
        s_telemetry_peak_layer = std::max(s_telemetry_peak_layer, lv_subject_get_int(subject));
    }
}

void on_progress_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* subject) {
    if (s_telemetry_first_update && printer_has_job(s_telemetry_prev_state)) {
        s_telemetry_peak_progress =
            std::max(s_telemetry_peak_progress, lv_subject_get_int(subject));
        sample_lane_material();
    }
}

/// Why the job that just ended as @p outcome stopped, as a failure class name.
std::string print_failure_class(PrintJobState outcome) {
    auto& ps = get_printer_state();
    auto& network = ps.network_state();
    const bool klippy_down = lv_subject_get_int(network.get_klippy_state_subject()) !=
                             static_cast<int>(KlippyState::READY);
    const char* message = lv_subject_get_string(ps.print_state().get_print_message_subject());
    std::string text = message ? message : "";
    if (text.empty() && klippy_down) {
        text = network.get_klippy_state_message();
    }
    if (text.empty()) {
        text = helix::recent_gcode_error(ps.print_state(), helix::wall_now_s());
    }
    auto& ams = AmsState::instance();
    const bool ams_fault =
        ams.are_subjects_initialized() &&
        (lv_subject_get_int(ams.get_ams_action_subject()) == static_cast<int>(AmsAction::ERROR) ||
         !ams.fault_cause().empty());
    helix::telemetry::FailureEvidence evidence;
    evidence.text = text;
    evidence.filament_system_fault = ams_fault;
    evidence.klippy_down = klippy_down;
    evidence.failed = outcome == PrintJobState::ERROR;
    auto* api = get_moonraker_api();
    return helix::telemetry::failure_class_name(
        helix::telemetry::classify_failure(evidence, api ? &api->hardware() : nullptr));
}

void on_print_state_changed_for_telemetry(lv_observer_t* observer, lv_subject_t* subject) {
    (void)observer;
    // PRINT_STATE_CAST_OK: `subject` IS print_state_enum. Telemetry's terminal
    // classification is deliberately on the wire.
    auto current = static_cast<PrintJobState>(lv_subject_get_int(subject));

    // Publish to off-main memory_warning context (relaxed: telemetry only).
    // Stored as the raw PrintJobState int — small integer enum, value space
    // matches what the receiver decodes.
    helix::telemetry_context::print_state_int.store(static_cast<int>(current),
                                                    std::memory_order_relaxed);

    // Skip the first callback -- state may be stale before Moonraker updates arrive
    if (!s_telemetry_first_update) {
        s_telemetry_first_update = true;
        s_telemetry_prev_state = current;
        spdlog::debug("[Telemetry] Print observer armed (initial state={})",
                      static_cast<int>(current));
        return;
    }

    // Track the highest print start phase reached during this print.
    // Read it on every state change so we capture the max before it resets to IDLE.
    auto& ps = get_printer_state();
    int phase = lv_subject_get_int(ps.print_state().get_print_start_phase_subject());
    if (phase > s_telemetry_max_phase) {
        s_telemetry_max_phase = phase;
    }

    // RAW_PRINT_STATE_OK: load-bearing. On the wire this is one reset at the
    // real start (STANDBY -> PRINTING). On the lifecycle it becomes
    // Idle -> Preparing -> Printing, so the reset would fire at
    // Preparing -> Printing and WIPE the pre-print phase data this tracker
    // exists to collect.
    // When a new print starts (transition to PRINTING from non-PAUSED), reset tracking
    if (current == PrintJobState::PRINTING && s_telemetry_prev_state != PrintJobState::PAUSED) {
        s_telemetry_max_phase = 0;
        // Re-read phase in case it's already set
        phase = lv_subject_get_int(ps.print_state().get_print_start_phase_subject());
        if (phase > s_telemetry_max_phase) {
            s_telemetry_max_phase = phase;
        }

        reset_target_peaks();
        sample_target_peaks();
        // The previous job's progress is still published until this frame's
        // virtual_sdcard update, so the new job starts from zero.
        s_telemetry_peak_progress = 0;
        s_telemetry_peak_layer = 0;
        s_telemetry_cancels_at_start = cancels_sent();

        // Reset filament cache (prevent stale data from previous print)
        s_telemetry_filament_type.clear();
        s_telemetry_filament_used_mm = 0.0f;
        s_telemetry_lane_material.clear();
        sample_lane_material();

        // Fetch file metadata to populate filament info for this print.
        // Note: if print ends before the async callback arrives, filament data
        // will be empty — this is acceptable (benign race, telemetry best-effort).
        // A job with no file behind it (a calibration tower) has no metadata.
        const char* filename = lv_subject_get_string(ps.print_state().get_print_filename_subject());
        if (filename && helix::gcode::names_a_print_file(filename)) {
            std::string fname(filename);
            spdlog::debug("[Telemetry] Fetching metadata for filament info: {}", fname);

            auto* api = get_moonraker_api();
            if (api) {
                api->files().get_file_metadata(
                    fname,
                    [](const FileMetadata& metadata) {
                        // Callback runs on background WebSocket thread —
                        // marshal cache write to main thread via queue_update
                        std::string ftype = metadata.filament_type;
                        float ftotal = static_cast<float>(metadata.filament_total);
                        bool has_thumb = !metadata.thumbnails.empty();
                        int64_t fsize = metadata.size;
                        int est_dur = static_cast<int>(metadata.estimated_time);
                        std::string slicer_name = metadata.slicer;
                        helix::ui::queue_update(
                            "telemetry_manager::on_print_state_changed_for_telemetry",
                            [ftype = std::move(ftype), ftotal, has_thumb, fsize, est_dur,
                             slicer_name = std::move(slicer_name)]() {
                                s_telemetry_filament_type = ftype;
                                s_telemetry_filament_used_mm = ftotal;
                                spdlog::debug(
                                    "[Telemetry] Cached filament: type='{}', total={:.1f}mm",
                                    s_telemetry_filament_type, s_telemetry_filament_used_mm);

                                // Determine print source: "in_app" if we started it,
                                // "external" otherwise (Mainsail, Fluidd, Obico, etc.)
                                bool in_app =
                                    TelemetryManager::instance().consume_print_started_in_app();
                                std::string source = in_app ? "in_app" : "external";
                                int tools = ToolState::instance().tool_count();
                                bool ams = lv_subject_get_int(
                                               AmsState::instance().get_ams_type_subject()) !=
                                           static_cast<int>(AmsType::NONE);

                                TelemetryManager::instance().record_print_start_context(
                                    source, has_thumb, fsize, est_dur, slicer_name, tools, ams);
                            });
                    },
                    [](const MoonrakerError& error) {
                        spdlog::warn(
                            "[Telemetry] Failed to fetch file metadata for filament info: {}",
                            error.message);
                    },
                    true // silent: no RPC_ERROR event for a file with no metadata
                );
            }
        }
    }

    // Terminal-outcome classification is about what the PRINTER reported, so the
    // wire question is the right one: a preparing job that never confirms is
    // retired by PrinterPrintState and must not emit an outcome event here.
    bool was_active = printer_has_job(s_telemetry_prev_state);
    bool is_terminal = job_has_ended(current);

    if (was_active && is_terminal) {
        std::string outcome;
        switch (current) {
        case PrintJobState::COMPLETE:
            outcome = "success";
            break;
        case PrintJobState::CANCELLED:
            outcome = "cancelled";
            break;
        case PrintJobState::ERROR:
            outcome = "failure";
            break;
        default:
            outcome = "unknown";
            break;
        }

        int duration_sec = lv_subject_get_int(ps.print_state().get_print_elapsed_subject());
        int phases_completed = s_telemetry_max_phase;

        // The highest targets the job set, in decidegrees.
        sample_target_peaks();
        int nozzle_temp = helix::temperature_rules::deci_to_degrees(s_telemetry_peak_nozzle_deci);
        int bed_temp = helix::temperature_rules::deci_to_degrees(s_telemetry_peak_bed_deci);

        // Use filament data cached at print start from file metadata; a file
        // that names no material falls back to the loaded lane's or spool's.
        float filament_used_mm = s_telemetry_filament_used_mm;
        std::string filament_type = s_telemetry_filament_type;
        if (filament_type.empty()) {
            filament_type = s_telemetry_lane_material;
        }
        if (filament_type.empty()) {
            filament_type = active_material_type();
        }

        helix::PrintOutcomeDetail detail;
        detail.progress_pct =
            std::max(s_telemetry_peak_progress,
                     lv_subject_get_int(ps.print_state().get_print_progress_subject()));
        const bool canceled_in_app = cancels_sent() != s_telemetry_cancels_at_start;
        if (current == PrintJobState::CANCELLED) {
            detail.cancel_origin = canceled_in_app ? "in_app" : "external";
            const int layer =
                std::max(s_telemetry_peak_layer,
                         lv_subject_get_int(ps.print_state().get_print_layer_current_subject()));
            if (layer > 0) {
                detail.cancelled_first_layer = layer <= 1 ? 1 : 0;
            }
        }
        if (current != PrintJobState::COMPLETE) {
            detail.failure_class = print_failure_class(current);
        }

        spdlog::info("[Telemetry] Print {} - duration={}s, phases={}, nozzle={}C, bed={}C, "
                     "filament='{}' {:.0f}mm, progress={}%, cancel_origin='{}', failure='{}'",
                     outcome, duration_sec, phases_completed, nozzle_temp, bed_temp, filament_type,
                     filament_used_mm, detail.progress_pct, detail.cancel_origin,
                     detail.failure_class);

        TelemetryManager::instance().record_print_outcome(outcome, duration_sec, phases_completed,
                                                          filament_used_mm, filament_type,
                                                          nozzle_temp, bed_temp, detail);

        // Reset phase tracking for next print
        s_telemetry_max_phase = 0;
    }

    s_telemetry_prev_state = current;
}

} // anonymous namespace

namespace {

helix::telemetry::FilamentOpTracker s_filament_op_tracker;

/// The filament system's fault, as its classifier reads it: the standing
/// fault's cause, else the backend's operation line. This runs under an
/// observer of the action subject, which can fire before AmsState's own, so
/// the cause is brought up to date first.
std::string filament_fault_text() {
    auto& ams = AmsState::instance();
    ams.refresh_fault_cause();
    if (!ams.fault_cause().empty()) {
        return ams.fault_cause();
    }
    AmsBackend* backend = ams.get_backend();
    return backend ? backend->get_system_info().operation_detail : std::string();
}

void on_ams_action_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* subject) {
    using namespace helix::telemetry;
    const auto action = static_cast<AmsAction>(lv_subject_get_int(subject));
    if (action == AmsAction::IDLE) {
        const AmsBackend* stopped = AmsState::instance().get_backend();
        if (stopped && stopped->get_system_info().operation_stopped) {
            s_filament_op_tracker.discard();
            return;
        }
    }
    // A load during PRINT_START (Preparing) is part of the print too.
    const bool printing =
        job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
    const auto done =
        s_filament_op_tracker.on_action(action, std::chrono::steady_clock::now(), printing);
    if (!done) {
        return;
    }
    const FilamentOpError error = done->outcome == FilamentOpOutcome::Failed
                                      ? classify_filament_op_error(filament_fault_text())
                                      : FilamentOpError::NoError;
    const auto type = AmsState::instance().primary_type();
    const char* backend = ams_type_telemetry_slug(type ? *type : AmsType::NONE);
    spdlog::info("[Telemetry] filament_op {} {} on {} - error={}, {}s, during_print={}",
                 filament_op_name(done->op), filament_op_outcome_name(done->outcome), backend,
                 filament_op_error_name(error), done->duration_sec, done->during_print);
    TelemetryManager::instance().record_filament_op(backend, done->op, done->outcome, error,
                                                    done->duration_sec, done->during_print);
}

} // namespace

std::vector<ObserverGuard> TelemetryManager::init_filament_op_observer() {
    s_filament_op_tracker = {};
    auto& ams = AmsState::instance();
    std::vector<ObserverGuard> guards;
    guards.emplace_back(ams.get_ams_action_subject(), on_ams_action_changed_for_telemetry, nullptr);
    guards.back().set_alive_token(ams.get_subjects_lifetime());
    return guards;
}

void TelemetryManager::notify_filament_op_cancel_requested() {
    s_filament_op_tracker.note_cancel_requested();
}

std::vector<ObserverGuard> TelemetryManager::init_print_outcome_observer() {
    // Reset state tracking on (re)initialization
    s_telemetry_first_update = false;
    // RAW_PRINT_STATE_OK: re-seed on disconnect; see the declaration.
    s_telemetry_prev_state = PrintJobState::STANDBY;
    s_telemetry_max_phase = 0;
    s_telemetry_filament_type.clear();
    s_telemetry_filament_used_mm = 0.0f;
    s_telemetry_peak_progress = 0;
    s_telemetry_peak_layer = 0;
    s_telemetry_lane_material.clear();
    reset_target_peaks();

    spdlog::debug("[Telemetry] Print outcome observer registered");
    auto& ps = get_printer_state();
    std::vector<ObserverGuard> guards;
    // RAW_PRINT_STATE_OK: the outcome record classifies the job by its raw end state.
    guards.emplace_back(ps.print_state().get_print_state_enum_subject(),
                        on_print_state_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.temperature_state().get_active_extruder_target_subject(),
                        on_target_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.temperature_state().get_bed_target_subject(),
                        on_target_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.print_state().get_print_progress_subject(),
                        on_progress_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.print_state().get_print_layer_current_subject(),
                        on_layer_changed_for_telemetry, nullptr);
    return guards;
}
