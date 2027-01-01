// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "config.h"

#include "completion_alert_mode.h"
#include "utils/network_validation.h"

#if !defined(HELIX_SPLASH_ONLY) && !defined(HELIX_WATCHDOG)
#include "system/telemetry_manager.h"
#define CONFIG_RECORD_ERROR(...) TelemetryManager::instance().record_error(__VA_ARGS__)
#else
#define CONFIG_RECORD_ERROR(...) ((void)0)
#endif
#include "app_constants.h"
#include "config_backup.h"
#include "config_migrations.h"
#include "config_testing.h"
#include "core/data_root_resolver.h"
#include "core/error_reporting.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "helix_fs.h"
#include "host_identity.h"
#include "input_defaults.h"
#include "json_utils.h"
#include "printer_detector.h"
#include "runtime_config.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <sys/stat.h>

namespace hfs = helix::fs;

using namespace helix;

namespace tio = helix::text_io;

using namespace helix::config::detail;

using app_constants::update::config_backup_fallback;
using app_constants::update::config_backup_primary;
using app_constants::update::env_backup_fallback;
using app_constants::update::env_backup_primary;
using app_constants::update::legacy_config_backup_fallback;
using app_constants::update::legacy_config_backup_primary;

Config* Config::instance{NULL};

namespace helix {

const char* const kDefaultCooldownGcode = "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0\n"
                                          "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=0";

bool is_default_cooldown_gcode(const std::string& gcode) {
    return gcode == kDefaultCooldownGcode;
}

} // namespace helix

namespace helix::config::detail {

/// The unescaped reference tokens of @p ptr, or nullopt where
/// json::json_pointer's constructor would throw: a non-empty pointer without a
/// leading '/', or a '~' not followed by '0' or '1'.
static std::optional<std::vector<std::string>> pointer_tokens(const std::string& ptr) {
    std::vector<std::string> tokens;
    if (ptr.empty()) {
        return tokens;
    }
    if (ptr[0] != '/') {
        return std::nullopt;
    }
    std::string token;
    for (size_t i = 1; i <= ptr.size(); ++i) {
        if (i == ptr.size() || ptr[i] == '/') {
            tokens.push_back(std::move(token));
            token.clear();
        } else if (ptr[i] == '~') {
            if (i + 1 >= ptr.size() || (ptr[i + 1] != '0' && ptr[i + 1] != '1')) {
                return std::nullopt;
            }
            token += ptr[i + 1] == '0' ? '~' : '/';
            ++i;
        } else {
            token += ptr[i];
        }
    }
    return tokens;
}

/// An array index token as nlohmann accepts one: "0", or digits with no
/// leading zero, fitting size_t. "-" (one past the end) is not an index.
static std::optional<size_t> array_token_index(const std::string& token) {
    if (token.empty() || token[0] < '0' || token[0] > '9' ||
        (token.size() > 1 && token[0] == '0')) {
        return std::nullopt;
    }
    return tio::parse_int<size_t>(token);
}

/// The node @p root[json_pointer(ptr)] would assign to, creating missing
/// objects on the way, or nullptr where nlohmann would throw: a malformed
/// pointer, a path through a scalar, or an array token that is not an index.
/// @p why names the refusal. The whole path is checked before any of it is
/// created, so a refusal leaves @p root untouched.
json* node_for_write(json& root, const std::string& ptr, const char** why) {
    const auto tokens = pointer_tokens(ptr);
    if (!tokens) {
        *why = "malformed JSON pointer";
        return nullptr;
    }
    // Past the first missing component everything is created fresh, and
    // nlohmann can always create that.
    const json* node = &root;
    for (const auto& token : *tokens) {
        if (node->is_null()) {
            break;
        }
        if (node->is_object()) {
            const auto it = node->find(token);
            if (it == node->end()) {
                break;
            }
            node = &*it;
        } else if (node->is_array()) {
            const auto idx = array_token_index(token);
            if (!idx) {
                *why = "not an index into an array";
                return nullptr;
            }
            if (*idx >= node->size()) {
                break;
            }
            node = &(*node)[*idx];
        } else {
            *why = "a path component holds a value, not an object";
            return nullptr;
        }
    }
    return &root[json::json_pointer(ptr)];
}

} // namespace helix::config::detail

namespace {

/// The Moonraker host a new config starts with. A desktop or printer-side screen runs beside
/// Moonraker; the K-Touch runs none, so loopback is never right there and it starts with no host.
#if defined(HELIX_PLATFORM_ESP32)
const char* const kFreshConfigHost = "";
#else
const char* const kFreshConfigHost = "127.0.0.1";
#endif

/// Parses a JSON text compiled into the binary. The tables below are data rather than
/// brace-init constructors: a `json{{...}}` literal inlines its element copies at the use site,
/// while a text and one parse call are a fraction of that on the firmware. A malformed text is
/// logged and becomes an empty object; the [golden] tests that compare each table with == catch it.
json parse_builtin(const char* name, const char* text) {
    json parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        spdlog::critical("[Config] built-in table '{}' is not valid JSON", name);
        return json::object();
    }
    return parsed;
}

/// Default macro configuration - shared between init() and reset_to_defaults()
json get_default_macros() {
    json macros = parse_builtin("default_macros", R"({
        "load_filament": {"label": "Load", "gcode": "LOAD_FILAMENT"},
        "unload_filament": {"label": "Unload", "gcode": "UNLOAD_FILAMENT"},
        "macro_1": {"label": "Clean Nozzle", "gcode": "HELIX_CLEAN_NOZZLE"},
        "macro_2": {"label": "Bed Level", "gcode": "HELIX_BED_MESH_IF_NEEDED"}
    })");
    macros["cooldown"] = kDefaultCooldownGcode;
    return macros;
}

/// default_macros text a shipped preset wrote in an earlier release, keyed by
/// preset name then macro key. apply_preset_file()'s post-wizard migration
/// replaces a stored macro with the preset's current text only when it
/// byte-matches an entry here, so a user's own edit is never touched and an
/// already-migrated printer is a no-op.
const std::map<std::string, std::map<std::string, std::string>>& stale_default_macro_text() {
    static const std::map<std::string, std::map<std::string, std::string>> table = {
        {"k2",
         {{"cooldown", "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0\n"
                       "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=0\n"
                       "SET_HEATER_TEMPERATURE HEATER=chamber_heater TARGET=0"}}},
    };
    return table;
}

/// Default printer configuration - shared between init() and reset_to_defaults()
/// @param moonraker_host Host address (empty string for reset, "127.0.0.1" for new config)
json get_default_printer_config(const std::string& moonraker_host) {
    // fine_inner is 0.1f as a double, the value every existing settings.json holds; readers
    // take it as float.
    json printer = parse_builtin("printer", R"({
        "moonraker_api_key": false,
        "heaters": {"bed": "heater_bed", "hotend": "extruder"},
        "temp_sensors": {"bed": "heater_bed", "hotend": "extruder"},
        "motion": {"jog_speed_xy": 6000, "jog_speed_z": 600, "show_actual_position": false,
                   "bed_map_clearance": 5, "layout": 0,
                   "fine_inner": 0.10000000149011612, "fine_outer": 1.0,
                   "coarse_inner": 1.0, "coarse_outer": 10.0,
                   "turbo_inner": 10.0, "turbo_outer": 50.0},
        "fans": {"part": "fan", "hotend": "heater_fan hotend_fan", "chamber": "", "exhaust": ""},
        "leds": {"strip": "", "selected": []},
        "extra_sensors": {},
        "hardware": {"inventory": {}}
    })");
    printer["moonraker_host"] = moonraker_host;
    printer["moonraker_port"] = helix::kDefaultMoonrakerPort;
    printer["default_macros"] = get_default_macros();
    return printer;
}

/// Default display configuration section
/// Used for both new configs and ensuring display section exists with defaults
json get_default_display_config() {
    json display = parse_builtin("display", R"({
        "dim_sec": 600, "dim_brightness": 30, "drm_device": "",
        "gcode_render_mode": 0, "bed_mesh_render_mode": 0,
        "gpu_3d_blocked": false, "gpu_blur_blocked": false
    })");
    display["sleep_sec"] = helix::app_constants::display::kDefaultSleepSec;
    return display;
}

/// Migrate legacy display settings from root level to /display/ section
/// @param data JSON config data to migrate (modified in place)
/// @return true if migration occurred, false if no migration needed
bool migrate_display_config(json& data) {
    // Check for root-level display_rotate as indicator of old format
    if (!data.contains("display_rotate")) {
        return false; // Already migrated or new config
    }

    spdlog::info("[Config] Migrating display settings to /display/ section");

    if (!data.contains("display")) {
        data["display"] = json::object();
    } else if (!data["display"].is_object()) {
        spdlog::warn("[Config] /display is not an object - leaving display settings unmigrated");
        return false;
    }

    // Migrate root-level display settings (only if target key doesn't already exist)
    if (data.contains("display_rotate")) {
        if (!data["display"].contains("rotate")) {
            data["display"]["rotate"] = data["display_rotate"];
            spdlog::info("[Config] Migrated display_rotate -> /display/rotate");
        }
        data.erase("display_rotate");
    }

    if (data.contains("display_sleep_sec")) {
        if (!data["display"].contains("sleep_sec")) {
            data["display"]["sleep_sec"] = data["display_sleep_sec"];
            spdlog::info("[Config] Migrated display_sleep_sec -> /display/sleep_sec");
        }
        data.erase("display_sleep_sec");
    }

    if (data.contains("display_dim_sec")) {
        if (!data["display"].contains("dim_sec")) {
            data["display"]["dim_sec"] = data["display_dim_sec"];
            spdlog::info("[Config] Migrated display_dim_sec -> /display/dim_sec");
        }
        data.erase("display_dim_sec");
    }

    if (data.contains("display_dim_brightness")) {
        if (!data["display"].contains("dim_brightness")) {
            data["display"]["dim_brightness"] = data["display_dim_brightness"];
            spdlog::info("[Config] Migrated display_dim_brightness -> /display/dim_brightness");
        }
        data.erase("display_dim_brightness");
    }

    // Migrate touch calibration settings (only if target keys don't already exist)
    if (data.contains("touch_calibrated") || data.contains("touch_calibration")) {
        if (!data["display"].contains("calibration")) {
            data["display"]["calibration"] = json::object();
        } else if (!data["display"]["calibration"].is_object()) {
            spdlog::warn("[Config] /display/calibration is not an object - leaving touch "
                         "calibration unmigrated");
            return true;
        }

        if (data.contains("touch_calibrated")) {
            if (!data["display"]["calibration"].contains("valid")) {
                data["display"]["calibration"]["valid"] = data["touch_calibrated"];
                spdlog::info("[Config] Migrated touch_calibrated -> /display/calibration/valid");
            }
            data.erase("touch_calibrated");
        }

        if (data.contains("touch_calibration")) {
            const auto& cal = data["touch_calibration"];
            for (const auto& key : {"a", "b", "c", "d", "e", "f"}) {
                if (cal.contains(key) && !data["display"]["calibration"].contains(key)) {
                    data["display"]["calibration"][key] = cal[key];
                }
            }
            data.erase("touch_calibration");
            spdlog::info(
                "[Config] Migrated touch_calibration/{{a-f}} -> /display/calibration/{{a-f}}");
        }
    }

    spdlog::info("[Config] Display settings migration complete");
    return true;
}

/// Erase a value at a JSON pointer path without triggering deprecated
/// json_pointer implicit string conversion (nlohmann json 3.11+ deprecation)
void erase_at_pointer(json& data, const json::json_pointer& ptr) {
    // Navigate to parent, then erase the leaf key
    auto ptr_str = ptr.to_string();
    auto last_slash = ptr_str.rfind('/');
    if (last_slash == 0) {
        // Top-level key like "/foo"
        data.erase(ptr_str.substr(1));
    } else if (last_slash != std::string::npos) {
        // Nested key like "/foo/bar" — get parent, erase leaf
        json::json_pointer parent_ptr(ptr_str.substr(0, last_slash));
        data[parent_ptr].erase(ptr_str.substr(last_slash + 1));
    }
}

/// True when @p data has a non-null value at @p ptr. Both contains() and at()
/// are non-vivifying, so this probes without creating nodes.
///
/// The distinction matters because nlohmann's contains() answers TRUE for a key
/// whose value is null, and null keys are exactly what the pre-#1129
/// Config::get_json() probes wrote all over user configs. Treating one of those
/// as "a value is already here" makes a migration erase the real legacy source
/// and keep the garbage.
bool has_value_at(const json& data, const json::json_pointer& ptr) {
    return data.contains(ptr) && !data.at(ptr).is_null();
}

} // namespace

namespace helix::config::detail {

/// Migrate config keys from old paths to new paths
///
/// A null at either end counts as ABSENT, never as a value:
///   - null TARGET  → the move proceeds and overwrites the null (a null target
///                    is probe pollution, not a user setting).
///   - null SOURCE  → nothing worth moving; the source is dropped and the
///                    target is left alone rather than being overwritten with null.
///
/// @param data JSON config data to migrate (modified in place)
/// @param migrations Vector of {from_path, to_path} pairs (JSON pointer format)
/// @return true if any migration occurred, false if no migration needed
bool migrate_config_keys(json& data,
                         const std::vector<std::pair<std::string, std::string>>& migrations) {
    bool any_migrated = false;

    for (const auto& [from_path, to_path] : migrations) {
        // A target built from a printer id carries whatever the id holds.
        if (!pointer_tokens(from_path) || !pointer_tokens(to_path)) {
            spdlog::warn("[Config] Migration of {} -> {} skipped: malformed path", from_path,
                         to_path);
            continue;
        }
        json::json_pointer from_ptr(from_path);
        json::json_pointer to_ptr(to_path);

        if (!data.contains(from_ptr)) {
            continue;
        }

        // A null source carries nothing. Drop it rather than writing null over
        // whatever the target holds.
        if (data.at(from_ptr).is_null()) {
            spdlog::debug("[Config] Migration dropped null source: {}", from_path);
            erase_at_pointer(data, from_ptr);
            any_migrated = true;
            continue;
        }

        // Skip if the target already holds a real value (don't overwrite)
        if (has_value_at(data, to_ptr)) {
            spdlog::debug("[Config] Migration skipped: {} already exists", to_path);
            erase_at_pointer(data, from_ptr);
            any_migrated = true;
            continue;
        }

        // Copy value to new location (creating its parents) and remove from old
        json value = data.at(from_ptr);
        const char* why = nullptr;
        json* target = node_for_write(data, to_path, &why);
        if (target == nullptr) {
            spdlog::warn("[Config] Migration of {} -> {} skipped: {}", from_path, to_path, why);
            continue;
        }
        *target = std::move(value);
        erase_at_pointer(data, from_ptr);
        spdlog::info("[Config] Migrated {} -> {}", from_path, to_path);
        any_migrated = true;
    }

    return any_migrated;
}

} // namespace helix::config::detail

namespace {

/// Config::init()'s display-migration step, as one callable unit.
///
/// Both halves always run: an already-/display/-shaped config still needs its
/// touch keys moved to /input/, so the second migration must NOT be gated on the
/// first one having found anything.
///
/// @param data JSON config data to migrate (modified in place)
/// @return true if either migration changed @p data
bool run_display_migrations(json& data) {
    bool changed = migrate_display_config(data);
    if (migrate_config_keys(data, {{"/display/calibration", "/input/calibration"},
                                   {"/display/touch_device", "/input/touch_device"}})) {
        changed = true;
    }
    return changed;
}

} // namespace

namespace helix::config_testing {
bool run_display_migrations_for_test(nlohmann::json& data) {
    return ::run_display_migrations(data);
}
} // namespace helix::config_testing

namespace helix::config::detail {

/// Resolve which entry of /printers the config's /active_printer_id refers to,
/// applying the "empty or dangling → first printer object" fallback.
///
/// The printers map is MIXED: alongside the printer objects it holds plain
/// settings keys (`show_printer_switcher` is a bool, and the shipped template
/// adds a `_show_printer_switcher_comment` string), so an entry only counts as
/// a printer when it is an object. Every resolution site must apply that test,
/// which is why it lives here rather than being open-coded per caller.
///
/// @param preferred id to consider when /active_printer_id is absent or is not
///        a string — callers that already hold a resolved id keep it rather
///        than sliding to whichever printer happens to sort first.
/// @return the resolved printer id, or "" when the map holds no printer object.
std::string find_active_printer_key(const json& config, const std::string& preferred) {
    const json* printers_ptr = helix::json_util::find_object(config, "printers");
    if (!printers_ptr) {
        return "";
    }
    const json& printers = *printers_ptr;

    std::string active =
        helix::json_util::read_field<std::string>(config, "active_printer_id").value_or(preferred);
    if (!active.empty() && helix::json_util::find_object(printers, active.c_str())) {
        return active;
    }

    for (const auto& [key, val] : printers.items()) {
        if (val.is_object()) {
            return key;
        }
    }
    return "";
}

} // namespace helix::config::detail

namespace {

/// Lift a legacy root-level "preset" marker into the active printer's node.
///
/// The preset is a per-printer setting under /printers/<id>/; a marker at the
/// root names one preset for the whole install, so with two printers configured
/// the second one's marker overwrites the first one's, and consumers of
/// Config::get_preset() (the panel-widget seed loader, the wizard's step
/// collapsing) read a marker belonging to the wrong machine (#1162).
///
/// Deliberately NOT part of the versioned chain. scripts/lib/installer/
/// printer_seed.sh (seed_full_preset_for_printer) writes the root key with
/// setdefault() on a fresh install, including one that first restored the user's
/// settings.json from a rolling backup, i.e. into a config whose config_version
/// is already stamped at kCurrentConfigVersion, so a `version < N` gate would
/// never see it. This runs on every boot instead; the contains() checks make it
/// a no-op once lifted.
///
/// Ordering: init() calls this AFTER run_versioned_migrations(), so
/// migrate_v12_to_v13() and migrate_v14_to_v15() still read the root key raw for
/// their AD5X detection before it is moved away.
///
/// @return true if the config was modified
static bool lift_root_preset(json& config, const std::string& active_printer_id) {
    if (!config.contains("preset")) {
        return false;
    }
    // Only ever erase a node we have finished with (cf. migrate_v19_to_v20). With
    // no printer to lift into, leave the root key so a later boot that can resolve
    // one gets another chance.
    const json* printers = helix::json_util::find_object(config, "printers");
    if (active_printer_id.empty() || printers == nullptr ||
        helix::json_util::find_object(*printers, active_printer_id) == nullptr) {
        return false;
    }

    const json& root = config["preset"];
    const std::string name = root.is_string() ? root.get<std::string>() : "";
    if (name.empty()) {
        config.erase("preset");
        spdlog::debug("[Config] Dropped empty root-level preset marker");
        return true;
    }

    json& printer = config["printers"][active_printer_id];
    const auto preset = helix::json_util::read_field<std::string>(printer, "preset");
    const bool already_set = preset && !preset->empty();
    if (already_set) {
        spdlog::debug("[Config] Printer '{}' already has preset '{}'; discarding root-level '{}'",
                      active_printer_id, *preset, name);
    } else {
        printer["preset"] = name;
        spdlog::info("[Config] Lifted root-level preset '{}' into printer '{}'", name,
                     active_printer_id);
    }
    config.erase("preset");
    return true;
}

/// The input keys Config::init() tops up in a stored section that lacks them.
json get_default_input_config() {
    return {{"scroll_throw", helix::input_defaults::kScrollThrow},
            {"scroll_limit", 10},
            {"touch_device", ""},
            {"calibration",
             {{"valid", false},
              {"a", 1.0},
              {"b", 0.0},
              {"c", 0.0},
              {"d", 0.0},
              {"e", 1.0},
              {"f", 0.0}}}};
}

/// What an input section starts as when one is written whole.
json get_new_input_section() {
    json input = get_default_input_config();
    input["long_press_time"] = 500;
    return input;
}

/// Copy each of @p defaults' keys that @p target lacks. True if any was added.
bool fill_missing_keys(json& target, const json& defaults) {
    bool added = false;
    for (const auto& [key, value] : defaults.items()) {
        if (!target.contains(key)) {
            target[key] = value;
            added = true;
        }
    }
    return added;
}

/// Default root-level config - shared between init() and reset_to_defaults()
/// @param moonraker_host Host address for printer
/// @param include_user_prefs Include user preference fields (brightness, sounds, etc.)
json get_default_config(const std::string& moonraker_host, bool include_user_prefs) {
    // log_level intentionally absent - resolve_log_level() supplies the default
    std::string printer_id = "default";
    json printer_data = get_default_printer_config(moonraker_host);

    json config = parse_builtin("root", R"({
        "log_path": "/tmp/helixscreen.log",
        "dark_mode": true,
        "theme": {"preset": 0},
        "gcode_viewer": {"tube_sides": 4},
        "printers": {"show_printer_switcher": false}
    })");
    config["config_version"] = kCurrentConfigVersion;
    config["active_printer_id"] = printer_id;
    config["display"] = get_default_display_config();
    config["printers"][printer_id] = std::move(printer_data);

    // The evdev ABS range and axis swap a three-point calibration solved for (#1259,
    // #1276). valid=false means "use whatever range the kernel declared", the same
    // as a stored section without this key.
    config["input"] = get_new_input_section();
    config["input"]["touch_range"] =
        parse_builtin("touch_range", R"({"valid": false, "swap_axes": false,
        "min_x": 0, "max_x": 0, "min_y": 0, "max_y": 0})");

    if (include_user_prefs) {
        config["brightness"] = 100;
        config["sounds_enabled"] = false;
        config["completion_alert"] = static_cast<int>(helix::CompletionAlertMode::ALERT);
        config["wizard_completed"] = false;
        config["wifi_expected"] = false;
        config["language"] = "en";
    }

    return config;
}

/// Whether a document holds only keys the installer seeded: no config_version,
/// no single /printer, and no printer object under /printers. That is a fresh
/// install, not a config to migrate - the chain would treat the seeded keys as
/// old data and leave the defaults they lack (log_path, gcode_viewer) unset.
static bool is_installer_seed_document(const json& config) {
    if (helix::json_util::safe_int(config, "config_version", 0) != 0) {
        return false;
    }
    if (helix::json_util::find_object(config, "printer")) {
        return false;
    }
    auto* printers = helix::json_util::find_object(config, "printers");
    if (printers != nullptr) {
        for (const auto& [key, value] : printers->items()) {
            if (value.is_object()) {
                return false;
            }
        }
    }
    return true;
}

using helix::config_backup::find_backup;
using helix::config_backup::remove_backups;
using helix::config_backup::restore_from_backup;
using helix::config_backup::write_backup_file;
using helix::config_backup::write_rolling_backup;

/// Whether the rolling-backup tiers apply to this run.
///
/// The backup tiers (/var/lib/helixscreen/, $HOME/.helixscreen/) belong to the
/// REAL printer config.  Test mode declares its own config — config/settings-test.json
/// — and must stay there, so the production tiers are off-limits in both
/// directions: reading them would restore a stale real config over a missing
/// test config, and writing them would clobber the user's rolling backup with
/// test data.  A missing test config falls back to normal defaults instead.
static bool backups_enabled() {
#if !defined(HELIX_SPLASH_ONLY) && !defined(HELIX_WATCHDOG)
    auto* rt = get_runtime_config();
    if (rt && rt->is_test_mode())
        return false;
#endif
    return true;
}

/// Backup search paths in priority order (primary, fallback, legacy primary, legacy fallback).
/// Used by restore_from_backup() and find_backup() calls throughout init().
/// Empty in test mode — see backups_enabled().
static std::vector<std::string> config_backup_search_paths() {
    if (!backups_enabled())
        return {};
    return {config_backup_primary(), config_backup_fallback(), legacy_config_backup_primary(),
            legacy_config_backup_fallback()};
}

/// Env-file backup search paths in priority order (primary, fallback).
/// Empty in test mode — see backups_enabled().
static std::vector<std::string> env_backup_search_paths() {
    if (!backups_enabled())
        return {};
    return {env_backup_primary(), env_backup_fallback()};
}

/// Shared recovery for a document Config::init() could not use as-is (either
/// a JSON parse failure or a present-but-unreadable file): preserve it for
/// diagnosis, try the backup chain, and fall back to defaults if nothing
/// usable is found. Callers are expected to have already logged the
/// specific cause (parse error vs. read error) before calling this, since
/// that distinction matters for telemetry but not for the recovery itself.
static void recover_config_from_backup_or_defaults(json& data, ConfigStorage& storage,
                                                   bool set_aside) {
    // Preserve the corrupt document for diagnosis
    if (set_aside) {
        storage.preserve_corrupt();
    }

    // Try restoring from backup before falling back to defaults
    std::string backup_src = find_backup(config_backup_search_paths());

    bool restored = false;
    if (!backup_src.empty()) {
        json backup = json::parse(tio::read_file(backup_src).value_or(""), nullptr, false);
        if (backup.is_object()) {
            data = std::move(backup);
            restored = true;
            spdlog::info("[Config] Restored from backup: {}", backup_src);
            NOTIFY_WARNING("Settings were corrupted — restored from backup");
        } else {
            spdlog::warn("[Config] Backup also corrupt: {}", backup_src);
        }
    }

    if (!restored) {
        spdlog::warn("[Config] No valid backup — resetting to defaults");
        data = get_default_config(kFreshConfigHost, false);
        NOTIFY_ERROR("Settings were corrupted and could not be recovered — reset to defaults");
    }
}

} // namespace

Config::Config() {}

Config* Config::get_instance() {
    if (instance == nullptr) {
        instance = new Config();
    }
    return instance;
}

// HELIX_CONFIG_DIR override: redirect settings into a caller-chosen
// directory. Lets a read-only baseline install (e.g., the cosmos .ipk
// under /usr/share/helixscreen) persist user settings into a writable
// path — typically ~/printer_data/config/helixscreen — without first
// requiring the in-app updater to relocate the install itself. The env
// var supplies the DIRECTORY; we keep the caller's filename so the
// settings.json / settings-test.json distinction is preserved.
std::string Config::resolve_path(const std::string& config_path) {
    const char* env_dir = std::getenv("HELIX_CONFIG_DIR");
    if (env_dir == nullptr || env_dir[0] == '\0')
        return config_path;
    return hfs::join_path(env_dir, hfs::filename(config_path));
}

/// Copy what must survive @p old_doc being replaced by defaults into @p fresh:
/// the active printer's Moonraker connection, so an install whose printer is on
/// another host still reaches it, and /update/channel, so an install the
/// installer put on beta does not fall back to stable.
static void carry_across_migration_floor(const json& old_doc, json& fresh) {
    if (const auto* update = helix::json_util::find_object(old_doc, "update")) {
        const auto channel = update->find("channel");
        if (channel != update->end() && channel->is_number_integer()) {
            fresh["update"]["channel"] = *channel;
        }
    }

    const json* printer = nullptr;
    if (const auto* printers = helix::json_util::find_object(old_doc, "printers")) {
        const auto it = printers->find(find_active_printer_key(old_doc));
        if (it != printers->end()) {
            printer = &*it;
        }
    } else if (const auto* single = helix::json_util::find_object(old_doc, "printer")) {
        printer = single;
    }
    if (printer == nullptr) {
        return;
    }
    json& target =
        fresh["printers"][helix::json_util::safe_string(fresh, "active_printer_id", "default")];
    for (const char* key : {"moonraker_host", "moonraker_port", "moonraker_api_key"}) {
        const auto it = printer->find(key);
        if (it != printer->end() && !it->is_null()) {
            target[key] = *it;
        }
    }
}

void Config::init(const std::string& config_path, LoadPolicy policy) {
    // A read-only load runs no versioned migration and saves nothing, so a
    // step compiled out of a binary that only reads is never stamped as done.
    const bool read_only_load = policy == LoadPolicy::kReadOnly;
    reader_load_ = read_only_load;
    loaded_document_is_current_ = false;
    std::string resolved_path = resolve_path(config_path);
    // Keyed off the env var, not off resolved_path != config_path: pointing
    // HELIX_CONFIG_DIR at the default "config" resolves to the same string and
    // must still get the directory created.
    if (const char* env_dir = std::getenv("HELIX_CONFIG_DIR");
        env_dir != nullptr && env_dir[0] != '\0') {
        if (hfs::create_directories(env_dir)) {
            spdlog::info("[Config] HELIX_CONFIG_DIR override: using {}", resolved_path);
        } else {
            spdlog::warn("[Config] HELIX_CONFIG_DIR={} unusable ({}); falling back to {}", env_dir,
                         std::strerror(errno), config_path);
            resolved_path = config_path;
        }
    }
    path = resolved_path;
    struct stat buffer;

    // A Pi/SonicPad install may still reach its config through a
    // helixconfig.json symlink into printer_data. Use it directly; the
    // installer renames it on the next update.
    const std::string old_config = hfs::join_path(hfs::parent_path(path), "helixconfig.json");
    if (stat(path.c_str(), &buffer) != 0 && hfs::is_symlink(old_config)) {
        if (stat(old_config.c_str(), &buffer) == 0) {
            path = old_config;
            spdlog::info("[Config] {} is a symlink — using it directly, "
                         "installer will migrate on next update",
                         old_config);
        } else {
            spdlog::warn("[Config] {} is a dangling symlink", old_config);
        }
    }

    if (stat(path.c_str(), &buffer) != 0) {
        // Recovery: restore config from rolling backups if missing.
        // Backups are maintained by Config::save() and survive Moonraker's
        // shutil.rmtree() wipe of the install directory.
        restore_from_backup(path, "Config", config_backup_search_paths());
    }

    // Restore helixscreen.env independently — it can be lost even if config survived
    {
        std::string env_path = hfs::join_path(hfs::parent_path(path), "helixscreen.env");
        restore_from_backup(env_path, "helixscreen.env", env_backup_search_paths());
    }

    ensure_storage();
    bool config_modified = false;

    // Probe for read-only storage before attempting any writes.
    read_only_mode_ = storage_->read_only();
    if (read_only_mode_) {
        spdlog::warn("[Config] Read-only storage ({}): config changes will not be persisted",
                     storage_->describe());
    }

    // A read error means the document is present but unreadable (e.g.
    // permission denied), distinct from "absent" (nullopt, no error). Both
    // route into the "load existing config" branch below so a
    // present-but-unreadable config gets the same corrupt-preserve +
    // backup-restore recovery as a parse failure, instead of being silently
    // treated as first-boot and reset to defaults.
    std::optional<std::string> loaded_doc;
    // True while `data` is the document parsed from `path`, whatever put it
    // there (a backup restored onto a missing file counts).
    bool data_is_on_disk_doc = false;
    std::string load_read_error;
    loaded_doc = storage_->load(load_read_error);
    const bool load_read_failed = !loaded_doc && !load_read_error.empty();

    if (loaded_doc || load_read_failed) {
        // Load existing config
        spdlog::debug("[Config] Loading config from {}", path);

        if (load_read_failed) {
            spdlog::error("[Config] Failed to read {}: {}", path, load_read_error);
            CONFIG_RECORD_ERROR("file_io", "config_read_failed",
                                fmt::format("read error: {}", load_read_error));
            recover_config_from_backup_or_defaults(data, *storage_, !read_only_load);
            config_modified = true;
        } else if (json parsed = json::parse(*loaded_doc, nullptr, false); !parsed.is_object()) {
            // Everything downstream indexes the document by key, so a
            // well-formed array or scalar is as unusable as a syntax error.
            const char* problem = parsed.is_discarded() ? "not valid JSON" : "not a JSON object";
            spdlog::error("[Config] Failed to parse {}: {}", path, problem);
            CONFIG_RECORD_ERROR("file_io", "config_read_failed",
                                fmt::format("parse error: {}", problem));
            data_is_on_disk_doc = false;
            recover_config_from_backup_or_defaults(data, *storage_, !read_only_load);
            config_modified = true;
        } else {
            data = std::move(parsed);
            data_is_on_disk_doc = true;
            // save() of a read-only load writes only a document that was current.
            loaded_document_is_current_ =
                helix::json_util::safe_int(data, "config_version", 0) == kCurrentConfigVersion;

            // Detect tarball default that replaced user config during a Moonraker
            // web update.  Moonraker type:web does rmtree() on the install dir and
            // extracts the release tarball fresh — the tarball includes a preset-based
            // settings.json with wizard_completed=false and no config_version.  If a
            // rolling backup with real user data exists, prefer it.
            // safe_int, not .value(): a hand-edited "config_version": null has
            // to read as 0 here, not fail the whole document over one field.
            //
            // The packaged document alone cannot say which of the two
            // happened: a fresh install ships the identical bytes, and
            // neither the backup's age (the archive's stored mtime is the
            // release build date, newer than the backup in both cases) nor
            // its richness differs between them.  The installer settles it.
            // It leaves kFreshInstallMarker beside settings.json whenever
            // it kept the packaged config because no user config existed to
            // restore; Moonraker's rmtree() removes the marker and the
            // re-extract does not bring it back, since it is not in the
            // archive.  Consumed here so it only ever answers for the
            // config it shipped beside.
            if (helix::json_util::safe_int(data, "config_version", 0) == 0) {
                const std::string fresh_marker = hfs::join_path(
                    hfs::parent_path(path), app_constants::update::kFreshInstallMarker);
                const bool installer_kept_it = hfs::exists(fresh_marker);
                if (installer_kept_it) {
                    spdlog::info("[Config] Packaged config kept - installer marked a fresh "
                                 "install ({})",
                                 fresh_marker);
                    // A read-only load leaves the marker for the app.
                    if (!read_only_load) {
                        hfs::remove(fresh_marker);
                    }
                }

                std::string backup_src =
                    installer_kept_it ? std::string{} : find_backup(config_backup_search_paths());
                if (!backup_src.empty()) {
                    auto backup_data =
                        json::parse(tio::read_file(backup_src).value_or(""), nullptr, false);
                    if (!backup_data.is_object()) {
                        spdlog::warn("[Config] Backup parse failed during tarball detection: {}",
                                     backup_src);
                    } else if (helix::json_util::safe_int(backup_data, "config_version", 0) > 0) {
                        spdlog::warn("[Config] Loaded config is a tarball default "
                                     "(no config_version) — restoring from backup: {}",
                                     backup_src);
                        data = std::move(backup_data);
                        data_is_on_disk_doc = false;
                        config_modified = true;
                        NOTIFY_WARNING("Settings restored after update");
                    }
                }
            }
        }

        // A document holding only installer-seeded keys starts from the fresh
        // defaults, with the seeded keys laid over them. Its legacy display keys
        // move first: once the defaults fill /input/calibration, a calibration
        // still under /display/ has nowhere to go. Runs after the tarball
        // detection above, so a rolling backup still replaces such a document.
        if (is_installer_seed_document(data)) {
            spdlog::info("[Config] Config holds no printer and no version: starting from "
                         "defaults under its {} seeded key(s)",
                         data.size());
            run_display_migrations(data);
            json fresh = get_default_config(kFreshConfigHost, false);
            fresh.merge_patch(data);
            fresh["config_version"] = kCurrentConfigVersion;
            data = std::move(fresh);
            config_modified = true;
        }

        // With exceptions, the migrations run under their own catch-all,
        // separate from the parse recovery above: that one renames
        // settings.json to .corrupt and resets to factory defaults, far too
        // destructive a response to a migration bug. A failed migration leaves
        // the config un-migrated and logged, with config_version unstamped so
        // it is retried on the next boot. Without exceptions (ESP32) there is
        // nothing to catch, so every step has to be non-throwing by itself.
#if defined(__cpp_exceptions)
        try {
#endif
            // Moves root-level display_* to /display/, then the touch keys from
            // /display/ to /input/. Shared with the config_testing seam so tests
            // drive this exact sequence instead of restating it.
            if (run_display_migrations(data)) {
                config_modified = true;
            }

            // A read-only load runs no versioned migration: the pre-migration
            // copy, the ladder and the stamp are the app's to do.
            if (!read_only_load) {
                // Run versioned migrations.
                // Pass path so v13→v14 can find the legacy telemetry_config.json sidecar.
                int version_before = helix::json_util::safe_int(data, "config_version", 0);
                // The save() after migrating also refreshes the rolling backup, so
                // without this copy nothing keeps the pre-upgrade document. It is a
                // fixed sibling of settings.json that no restore path searches, and
                // a file copy, so it applies only when the storage is that file.
                // A snapshot already at version_before is kept: the file on disk
                // may be a partly migrated document that still carries that
                // version, and the first copy is the original.
                // One generation only - the next migrating boot from a
                // different version overwrites it; keep a versioned name per
                // migration if older ones are wanted.
                //
                // A document below the migration floor is replaced by defaults, and
                // it may have come from a rolling backup rather than from path (a
                // corrupt settings.json, or a tarball default after a Moonraker web
                // update). The snapshot is then its only copy, so it is written
                // from memory whatever the source.
                const std::string snapshot = path + ".pre-migration";
                const bool below_floor =
                    version_before > 0 && version_before < kMinMigratableConfigVersion;
                const bool copy_from_file = data_is_on_disk_doc && storage_->describe() == path;
                // A small partition cannot spare a second copy of settings.json for
                // a manual recovery nobody can perform there. A below-floor document
                // still gets one: it is about to be replaced and has no other copy.
                const bool small = storage_->small_footprint();
                if (small && !below_floor) {
                    std::remove(snapshot.c_str());
                }
                bool snapshot_kept = false;
                if (version_before > 0 && version_before < kCurrentConfigVersion &&
                    ((copy_from_file && !small) || below_floor) && !read_only_mode_) {
                    // Absent or unreadable parses as discarded, which reads as 0:
                    // nothing worth keeping.
                    const int snapshot_version = helix::json_util::safe_int(
                        json::parse(tio::read_file(snapshot).value_or(""), nullptr, false),
                        "config_version", 0);
                    if (snapshot_version == version_before) {
                        spdlog::debug("[Config] Keeping existing v{} pre-migration copy: {}",
                                      version_before, snapshot);
                        snapshot_kept = true;
                    } else if (copy_from_file
                                   ? write_backup_file(path, snapshot)
                                   : tio::write_file_atomic(snapshot, helix::json_util::safe_dump(
                                                                          data, small ? -1 : 2))) {
                        spdlog::info("[Config] Saved v{} config before migrating: {}",
                                     version_before, snapshot);
                        snapshot_kept = true;
                    } else {
                        spdlog::warn("[Config] Could not save pre-migration copy to {}", snapshot);
                    }
                }
                if (below_floor && !snapshot_kept && !read_only_mode_) {
                    // Replacing it now would leave no copy anywhere. Left unmigrated
                    // and unstamped, it is retried on the next boot.
                    spdlog::error(
                        "[Config] config_version {} is older than this build migrates "
                        "(oldest: {}) and could not be copied to {}; leaving it unmigrated",
                        version_before, kMinMigratableConfigVersion, snapshot);
                } else if (below_floor) {
                    spdlog::warn("[Config] config_version {} is older than this build migrates "
                                 "(oldest: {}); starting from defaults, previous config kept at {}",
                                 version_before, kMinMigratableConfigVersion, snapshot);
                    json fresh = get_default_config(kFreshConfigHost, false);
                    carry_across_migration_floor(data, fresh);
                    data = std::move(fresh);
                    config_modified = true;
                } else {
                    helix::config::detail::run_versioned_migrations(data, path);
                }
                // safe_int, not data["config_version"] — operator[] on the non-const
                // `data` VIVIFIES a null if a migration failed to stamp the version,
                // and .get<int>() then throws on it (#1129 is the same hazard).
                if (helix::json_util::safe_int(data, "config_version", 0) != version_before) {
                    config_modified = true;
                }
            }
#if defined(__cpp_exceptions)
        } catch (const std::exception& e) {
            spdlog::error("[Config] Migration failed, continuing with un-migrated config: {}",
                          e.what());
            CONFIG_RECORD_ERROR("migration", "config_migration_failed",
                                fmt::format("migration error: {}", e.what()));
        }
#endif
    } else {
        spdlog::info("[Config] Creating default config at {}", path);
        data = get_default_config(kFreshConfigHost, false);
        config_modified = true;
    }

    // Ensure the printers map holds a printer. A versionless document naming none
    // still reaches here with a printers object: normalize_versionless_document()
    // gives it /printers/show_printer_switcher, which is not a printer. A config
    // from a newer build is exempt: its printers may be in a shape this build
    // does not read, and it is left as written (see run_versioned_migrations).
    const bool from_newer_build =
        helix::json_util::safe_int(data, "config_version", 0) > kCurrentConfigVersion;
    if (!from_newer_build) {
        if (!helix::json_util::find_object(data, "printers")) {
            data["printers"] = json::object();
        }
        if (get_printer_ids().empty()) {
            data["printers"]["default"] = get_default_printer_config(kFreshConfigHost);
            data["active_printer_id"] = "default";
            config_modified = true;
        }
    }

    // Load the active printer ID from config (must happen before df() is used),
    // falling back to the first real printer when the stored id is empty or
    // dangling.
    if (refresh_active_printer_id()) {
        config_modified = true;
    }

    // Ensure active printer has required fields with defaults. Addressed by key,
    // not through a df() pointer: the id is a key of the printers object (made
    // an object above), whatever characters it holds.
    if (!active_printer_id_.empty()) {
        json& printer = data["printers"][active_printer_id_];
        if (printer.is_null()) {
            printer = get_default_printer_config(kFreshConfigHost);
            config_modified = true;
        } else if (printer.is_object()) {
            auto ensure = [&](const char* key, json value) {
                if (!printer.contains(key) || printer[key].is_null()) {
                    printer[key] = std::move(value);
                    config_modified = true;
                }
            };
            ensure("heaters", {{"bed", "heater_bed"}, {"hotend", "extruder"}});
            ensure("temp_sensors", {{"bed", "heater_bed"}, {"hotend", "extruder"}});
            ensure("fans", {{"part", "fan"}, {"hotend", "heater_fan hotend_fan"}});
            // A strip name the machine lacks raises "Configured LED strip not found"
            ensure("leds", {{"strip", ""}, {"selected", json::array()}});

            // Ensure leds/selected array exists (for multi-LED support)
            json& leds = printer["leds"];
            if (leds.is_object() && (!leds.contains("selected") || leds["selected"].is_null())) {
                // Seed it from a legacy strip value when there is one.
                std::string led =
                    helix::json_util::read_field<std::string>(leds, "strip").value_or("");
                leds["selected"] = led.empty() ? json::array() : json::array({led});
                config_modified = true;
            }

            ensure("extra_sensors", json::object());
            ensure("hardware", {{"inventory", json::object()}});
            ensure("default_macros", get_default_macros());
        }
    }

    // Move a legacy root-level preset marker under the active printer. Must run
    // after the active printer has been resolved and its node ensured, and after
    // run_versioned_migrations() — see lift_root_preset().
    if (lift_root_preset(data, active_printer_id_)) {
        config_modified = true;
    }

    // log_level intentionally NOT migrated - absence means the default level

    // Ensure display section exists with defaults
    if (json* display = helix::json_util::find_object(data, "display")) {
        config_modified |= fill_missing_keys(*display, get_default_display_config());
    } else {
        data["display"] = get_default_display_config();
        config_modified = true;
    }

    // Ensure input section exists with defaults (scroll settings + touch calibration)
    if (json* input_obj = helix::json_util::find_object(data, "input")) {
        auto& input = *input_obj;
        const json defaults = get_default_input_config();
        config_modified |= fill_missing_keys(input, defaults);
        if (!input["calibration"].is_object()) {
            input["calibration"] = defaults["calibration"];
            config_modified = true;
        } else {
            config_modified |= fill_missing_keys(input["calibration"], defaults["calibration"]);
        }
    } else {
        data["input"] = get_new_input_section();
        config_modified = true;
    }

    // Save updated config with any new defaults or migrations.
    // Goes through save() for the temp-file + fsync + rename path: this runs on
    // first boot and on the first boot after any upgrade that adds a migration,
    // so a power cut here would otherwise truncate the live settings.json.
    if (config_modified && !read_only_mode_ && !read_only_load) {
        if (save()) {
            spdlog::debug("[Config] Saved updated config to {}", path);
        } else {
            spdlog::error("[Config] Failed to persist migrated config to {}", path);
        }
    }

    // Maintain a rolling backup on startup — ensures backup freshness even if
    // the user never explicitly saves settings.  Skip when the loaded config is
    // a tarball default (wizard not yet completed, no real user data) to avoid
    // poisoning the backup with preset defaults that would break future recovery.
    if (writes_backups() && !is_wizard_required() && !read_only_load) {
        write_rolling_backup(path, config_backup_primary(), config_backup_fallback());
    }

    // Back up helixscreen.env outside install dir (env only changes at startup via launcher)
    if (writes_backups() && !read_only_load) {
        std::string env_path = hfs::join_path(hfs::parent_path(path), "helixscreen.env");
        write_rolling_backup(env_path, env_backup_primary(), env_backup_fallback());
    }

    spdlog::debug("[Config] initialized: moonraker={}:{}",
                  get<std::string>(df() + "moonraker_host", "127.0.0.1"),
                  get<int>(df() + "moonraker_port", helix::kDefaultMoonrakerPort));
}

std::string Config::df() const {
    if (active_printer_id_.empty()) {
        spdlog::debug("[Config] df() called with no active printer, using 'default'");
        return "/printers/default/";
    }
    return "/printers/" + active_printer_id_ + "/";
}

// Multi-printer support

std::string Config::get_active_printer_id() const {
    return active_printer_id_;
}

bool Config::refresh_active_printer_id() {
    const std::string resolved = find_active_printer_key(data, active_printer_id_);
    active_printer_id_ = resolved;

    if (resolved.empty()) {
        // No printer object anywhere in the map — leave /active_printer_id as
        // it stands rather than persisting a value df() cannot route to.
        return false;
    }
    if (helix::json_util::read_field<std::string>(data, "active_printer_id") == resolved) {
        return false;
    }

    data["active_printer_id"] = resolved;
    spdlog::info("[Config] Auto-selected active printer: {}", resolved);
    return true;
}

bool Config::set_active_printer(const std::string& printer_id) {
    const json* printers = helix::json_util::find_object(data, "printers");
    if (printers == nullptr ||
        helix::json_util::find_object(*printers, printer_id.c_str()) == nullptr) {
        spdlog::error("[Config] Cannot switch to unknown printer '{}'", printer_id);
        return false;
    }
    active_printer_id_ = printer_id;
    data["active_printer_id"] = printer_id;
    spdlog::info("[Config] Switched active printer to '{}'", printer_id);
    return true;
}

std::vector<std::string> Config::get_printer_ids() const {
    std::vector<std::string> ids;
    if (const json* printers = helix::json_util::find_object(data, "printers")) {
        for (auto& [key, val] : printers->items()) {
            if (!val.is_object())
                continue;
            ids.push_back(key);
        }
    }
    return ids;
}

std::string Config::next_printer_id() const {
    const auto existing = get_printer_ids();
    int counter = static_cast<int>(existing.size()) + 1;
    std::string id;
    do {
        id = "printer-" + std::to_string(counter++);
    } while (std::find(existing.begin(), existing.end(), id) != existing.end());
    return id;
}

std::string Config::find_printer_by_host(const std::string& host, int port) const {
    for (const auto& id : get_printer_ids()) {
        const std::string base = "/printers/" + id + "/";
        if (get<std::string>(base + "moonraker_host", "") == host &&
            get<int>(base + "moonraker_port", helix::kDefaultMoonrakerPort) == port) {
            return id;
        }
    }
    return {};
}

std::string Config::get_printer_display_name(const std::string& printer_id,
                                             const std::string& fallback) const {
    const std::string base = "/printers/" + printer_id + "/";
    for (const char* key : {"printer_name", "type", "moonraker_host"}) {
        std::string value = get<std::string>(base + key, "");
        if (!value.empty()) {
            return value;
        }
    }
    return fallback;
}

std::string Config::get_active_printer_name() const {
    return get_printer_display_name(active_printer_id_, active_printer_id_);
}

void Config::add_printer(const std::string& printer_id, const json& printer_data) {
    if (!data.contains("printers")) {
        data["printers"] = json::object();
    } else if (!data["printers"].is_object()) {
        spdlog::error("[Config] Cannot add printer '{}': /printers is not an object", printer_id);
        return;
    }
    data["printers"][printer_id] = printer_data;
    spdlog::info("[Config] Added printer '{}'", printer_id);
}

void Config::remove_printer(const std::string& printer_id) {
    // is_object(), not just contains(): the printers map also holds plain
    // settings keys (show_printer_switcher, _show_printer_switcher_comment),
    // and erasing one of those on a mistyped id would silently drop a setting.
    const json* printers = helix::json_util::find_object(data, "printers");
    if (printers == nullptr ||
        helix::json_util::find_object(*printers, printer_id.c_str()) == nullptr) {
        spdlog::warn("[Config] Cannot remove non-existent printer '{}'", printer_id);
        return;
    }

    // Prevent removing the last printer. Count printer objects rather than
    // map entries — with a single printer plus show_printer_switcher, size()
    // reports 2 and this guard would wave the last printer through.
    size_t printer_count = 0;
    for (const auto& [key, val] : data["printers"].items()) {
        if (val.is_object()) {
            printer_count++;
        }
    }
    if (printer_count <= 1) {
        spdlog::error("[Config] Cannot remove last printer '{}' — at least one printer must exist",
                      printer_id);
        return;
    }

    data["printers"].erase(printer_id);
    spdlog::info("[Config] Removed printer '{}'", printer_id);

    // If we just removed the active printer, switch to the first remaining one.
    // find_active_printer_key() skips the non-printer keys; taking
    // data["printers"].begin() instead would hand back "show_printer_switcher"
    // for any printer id sorting after it, and df() would then index a bool.
    if (active_printer_id_ == printer_id) {
        const std::string remaining_id = find_active_printer_key(data);
        if (remaining_id.empty()) {
            // Unreachable while the count guard above holds; keep the stale id
            // rather than persisting an empty one if it ever is reached.
            spdlog::error("[Config] Removed active printer '{}' with no printer left to switch to",
                          printer_id);
            return;
        }
        active_printer_id_ = remaining_id;
        data["active_printer_id"] = remaining_id;
        spdlog::info("[Config] Auto-switched to printer '{}' after removing '{}'", remaining_id,
                     printer_id);
    }
}

void Config::archive_printer(const std::string& printer_id) {
    const json* printers = helix::json_util::find_object(data, "printers");
    if (printers == nullptr ||
        helix::json_util::find_object(*printers, printer_id.c_str()) == nullptr) {
        spdlog::warn("[Config] Cannot archive non-existent printer '{}'", printer_id);
        return;
    }

    // Snapshot before remove_printer() erases it. remove_printer() may decline
    // (last printer standing), so only keep the archive if the erase happened.
    json snapshot = data["printers"][printer_id];
    remove_printer(printer_id);

    if (data["printers"].contains(printer_id)) {
        return;
    }

    snapshot[kArchivedAtKey] = next_archive_stamp();
    // The printer is already gone from /printers, so a malformed archive is
    // replaced rather than losing the snapshot too.
    if (!helix::json_util::find_object(data, "removed_printers")) {
        data["removed_printers"] = json::object();
    }
    data["removed_printers"][printer_id] = std::move(snapshot);
    spdlog::info("[Config] Archived printer '{}' to /removed_printers", printer_id);
    prune_archived_printers();
}

int64_t Config::next_archive_stamp() const {
    int64_t stamp = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());

    // Force the stamp strictly past every existing one. Wall-clock seconds are
    // too coarse to order two archives in the same second, and a device whose
    // clock steps backwards (no RTC until NTP lands — common on these boards)
    // would otherwise stamp a new entry older than the ones it must outlive.
    if (const json* removed = helix::json_util::find_object(data, "removed_printers")) {
        for (const auto& [key, val] : removed->items()) {
            const int64_t existing = helix::json_util::safe_int64(val, kArchivedAtKey, 0);
            if (existing >= stamp) {
                stamp = existing + 1;
            }
        }
    }
    return stamp;
}

void Config::prune_archived_printers() {
    if (!helix::json_util::find_object(data, "removed_printers")) {
        return;
    }
    json& archive = data["removed_printers"];
    if (archive.size() <= kMaxArchivedPrinters) {
        return;
    }

    // Oldest first. Entries written before the stamp existed read as 0 and so
    // are pruned ahead of any stamped entry; the key breaks ties between them
    // so the order is deterministic rather than dependent on map layout.
    std::vector<std::pair<int64_t, std::string>> by_age;
    by_age.reserve(archive.size());
    for (const auto& [key, val] : archive.items()) {
        by_age.emplace_back(helix::json_util::safe_int64(val, kArchivedAtKey, 0), key);
    }
    std::sort(by_age.begin(), by_age.end());

    const size_t drop_count = by_age.size() - kMaxArchivedPrinters;
    for (size_t i = 0; i < drop_count; i++) {
        spdlog::info("[Config] Pruned archived printer '{}' (keeping {} most recent)",
                     by_age[i].second, kMaxArchivedPrinters);
        archive.erase(by_age[i].second);
    }
}

std::string Config::slugify(const std::string& name) {
    std::string result;
    result.reserve(name.size());

    for (char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            result += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else {
            // Replace non-alphanumeric with hyphen
            if (!result.empty() && result.back() != '-') {
                result += '-';
            }
        }
    }

    while (!result.empty() && result.back() == '-') {
        result.pop_back();
    }

    size_t start = 0;
    while (start < result.size() && result[start] == '-') {
        ++start;
    }
    if (start > 0) {
        result = result.substr(start);
    }

    return result.empty() ? "default" : result;
}

std::string Config::get_path() {
    return path;
}

void Config::log_type_mismatch(const std::string& json_ptr, const char* stored_type,
                               const char* expected_type) {
    // warn, not debug: the user's setting was silently discarded, and the only
    // way they can act on it is by seeing which key and which type to correct.
    spdlog::warn("[Config] '{}' is stored as {} but must be a {} - ignoring it and using the "
                 "built-in default",
                 json_ptr, stored_type, expected_type);
}

void Config::log_set_failed(const std::string& json_ptr, const char* detail) {
    spdlog::warn("[Config] Could not store '{}' - the setting will not persist ({})", json_ptr,
                 detail);
}

json* Config::create_path(const std::string& json_ptr) {
    const char* why = nullptr;
    json* node = node_for_write(data, json_ptr, &why);
    if (node == nullptr) {
        log_set_failed(json_ptr, why);
    }
    return node;
}

json& Config::get_json(const std::string& json_path) {
    if (json* node = create_path(json_path)) {
        return *node;
    }
    discarded_write_ = nullptr;
    return discarded_write_;
}

const json* Config::try_get_json(const std::string& json_path) const {
    const auto tokens = pointer_tokens(json_path);
    if (!tokens) {
        return nullptr;
    }
    const json* node = &data;
    for (const auto& token : *tokens) {
        if (node->is_object()) {
            const auto it = node->find(token);
            if (it == node->end()) {
                return nullptr;
            }
            node = &*it;
        } else if (node->is_array()) {
            const auto idx = array_token_index(token);
            if (!idx || *idx >= node->size()) {
                return nullptr;
            }
            node = &(*node)[*idx];
        } else {
            return nullptr;
        }
    }
    return node;
}

std::vector<std::string> Config::get_string_array(const std::string& json_path) const {
    std::vector<std::string> out;
    const json* node = try_get_json(json_path);
    if (node == nullptr || !node->is_array()) {
        return out;
    }
    out.reserve(node->size());
    for (const auto& element : *node) {
        if (element.is_string()) {
            out.push_back(element.get<std::string>());
        }
    }
    return out;
}

void Config::ensure_storage() {
    // An injected backend (set_storage) is the caller's and is never rebuilt.
    // An auto-created one is a FileConfigStorage over `path`, so describe() is
    // that path — when they diverge, `path` has moved and the old backend would
    // keep writing to the file it was built for.
    if (storage_ && !(storage_is_default_ && storage_->describe() != path)) {
        return;
    }
    storage_ = make_file_config_storage(path);
    storage_is_default_ = true;
}

bool Config::save() {
    if (path.empty()) {
        spdlog::trace("[Config] Skipping save (no config path set)");
        return true;
    }

    if (read_only_mode_) {
        spdlog::warn("[Config] Skipping save — filesystem is read-only");
        return false;
    }

    if (reader_load_ && !loaded_document_is_current_) {
        spdlog::warn("[Config] Skipping save: the config was loaded to be read and is not "
                     "at version {}; the app migrates and saves it",
                     kCurrentConfigVersion);
        return false;
    }

    spdlog::trace("[Config] Saving config to {}", storage_ ? storage_->describe() : path);

    ensure_storage();

    // safe_dump() replaces invalid UTF-8 rather than throwing on it, so a stray
    // byte in a printer name or SSID costs those bytes and not the user's whole
    // save. With exceptions, the try catches what serialization can still throw
    // (bad_alloc on a RAM-constrained target), because save() has well over a
    // hundred call sites, many inside LVGL event callbacks, where an escaping
    // exception unwinds through a C frame.
#if defined(__cpp_exceptions)
    try {
#endif
        if (!storage_->store(
                helix::json_util::safe_dump(data, storage_->small_footprint() ? -1 : 2) + "\n")) {
            // FileConfigStorage (the default backend) already reports the failure
            // via NOTIFY_ERROR + CONFIG_RECORD_ERROR with the errno text, so do
            // not double-toast here. Non-file backends get at least this log line.
            spdlog::error("[Config] Failed to save via {}", storage_->describe());
            return false;
        }
#if defined(__cpp_exceptions)
    } catch (const std::exception& e) {
        NOTIFY_ERROR("Failed to save configuration: {}", e.what());
        LOG_ERROR_INTERNAL("Exception while saving config to {}: {}", path, e.what());
        CONFIG_RECORD_ERROR("file_io", "config_write_failed",
                            fmt::format("exception: {}", e.what()));
        return false;
    }
#endif
    spdlog::trace("[Config] saved successfully to {}", storage_->describe());

    // Rolling backup outside the install dir (survives Moonraker wipes). Kept
    // here rather than inside the storage backend: which tiers are writable and
    // whether this document is worth preserving are Config-level policy, and
    // the backend's contract is only to move bytes durably. Same guard as the
    // startup backup in init() — a wizard-incomplete config holds preset
    // defaults, not user data, and must never overwrite the one good recovery
    // copy.
    if (writes_backups() && !is_wizard_required()) {
        write_rolling_backup(path, config_backup_primary(), config_backup_fallback());
    }
    return true;
}

bool Config::is_read_only() const {
    return read_only_mode_;
}

void Config::set_writes_shared_backups(bool writes) {
    writes_shared_backups_ = writes;
}

bool Config::writes_backups() const {
    return backups_enabled() && writes_shared_backups_;
}

bool Config::has_preset() const {
    return !get_preset().empty();
}

std::string Config::get_preset() const {
    // Per-printer, alongside every other piece of printer configuration. There is
    // deliberately no root-level fallback: a printer with no preset of its own
    // must read empty, not inherit whichever marker another printer left at the
    // root. init() lifts legacy root-level markers into the active printer, so
    // by the time anything calls this the value is where it belongs.
    const json* node = try_get_json(df() + "preset");
    if (node != nullptr && node->is_string()) {
        return node->get<std::string>();
    }
    return "";
}

void Config::set_preset(const std::string& preset_name) {
    if (preset_name.empty()) {
        return;
    }
    set(df() + "preset", preset_name);
    spdlog::info("[Config] Preset set to '{}' for printer '{}'", preset_name, active_printer_id_);
}

void Config::clear_preset() {
    bool cleared = false;
    const std::string id = active_printer_id_.empty() ? "default" : active_printer_id_;
    if (json* printers = helix::json_util::find_object(data, "printers")) {
        json* printer = helix::json_util::find_object(*printers, id.c_str());
        if (printer != nullptr && printer->erase("preset") > 0) {
            cleared = true;
        }
        // A wizard re-run blanks the preset's roles, so the next pick has to merge it
        // whole again rather than take the provisioned path.
        if (printer != nullptr && printer->erase(helix::wizard::kPresetApplied) > 0) {
            cleared = true;
        }
    }
    // Drop any legacy root-level marker too. Leaving it would let lift_root_preset()
    // put the preset straight back on the next boot, silently undoing the wizard
    // re-run path in application_startup.cpp that calls this to restore the full
    // wizard.
    if (data.contains("preset")) {
        data.erase("preset");
        cleared = true;
    }
    if (cleared) {
        spdlog::info("[Config] Preset marker cleared for printer '{}'", active_printer_id_);
    }
}

namespace {

/// True when HelixScreen is running on the same machine as the Moonraker at
/// `host` — i.e. this really is the printer's own embedded screen.
///
/// An absent/empty host reads as on-device, and that is deliberate: no preset
/// file carries `moonraker_host`, so a factory tarball whose baked settings.json
/// IS a preset can reach the merge with the key missing. An unset host means
/// "nobody has pointed us at a remote printer yet", not "we are remote".
bool preset_targets_this_device(const std::string& moonraker_host) {
#if defined(HELIX_SPLASH_ONLY) || defined(HELIX_WATCHDOG)
    // Neither binary can reach this: PrinterDetector is the only caller of
    // apply_preset_file() and is excluded from both object lists, and
    // host_identity.o is not linked into either. Keep the symbol out rather
    // than grow two size-sensitive embedded binaries for dead weight.
    (void)moonraker_host;
    return false;
#else
    return helix::is_moonraker_on_same_host(moonraker_host);
#endif
}

/// Where presets/<name>.json resolves. find_readable lets the writable user dir
/// win, then falls back to the shipped read-only seed bundle at
/// $HELIX_DATA_DIR/assets/config/presets/, which is where install tarballs land
/// presets: the writable dir alone misses every preset on a fresh install.
std::string preset_file_path(const std::string& preset_name) {
    return helix::find_readable(std::string("presets/") + preset_name + ".json");
}

/// The parsed preset @p preset_name, or nullopt when it is missing or unreadable.
std::optional<json> load_preset(const std::string& preset_name, bool report_failure) {
    const std::string preset_path = preset_file_path(preset_name);
    if (!hfs::exists(preset_path)) {
        if (report_failure) {
            spdlog::warn("[Config] Preset file not found: {} (looked in writable + seed bundle)",
                         preset_path);
        }
        return std::nullopt;
    }
    json preset = json::parse(tio::read_file(preset_path).value_or(""), nullptr, false);
    if (preset.is_discarded()) {
        if (report_failure) {
            spdlog::error("[Config] Failed to parse preset '{}': unreadable or not valid JSON",
                          preset_path);
        }
        return std::nullopt;
    }
    return preset;
}

} // namespace

bool Config::preset_file_exists(const std::string& preset_name) {
    return !preset_name.empty() && hfs::exists(preset_file_path(preset_name));
}

bool Config::preset_already_applied(const std::string& preset_name) const {
    const std::string applied = get<std::string>(df() + helix::wizard::kPresetApplied, "");
    if (applied == preset_name) {
        return true;
    }
#if !defined(HELIX_SPLASH_ONLY) && !defined(HELIX_WATCHDOG)
    // The type recorded with the mark, not the current one: a type picked since then
    // is a different printer, and its preset merges whole.
    const std::string prefix = helix::wizard::kPresetAppliedForType;
    if (applied.compare(0, prefix.size(), prefix) == 0) {
        const std::string type = applied.substr(prefix.size());
        return !type.empty() && PrinterDetector::is_preset_or_variant(
                                    preset_name, PrinterDetector::get_preset_for_name(type));
    }
#endif
    return false;
}

bool Config::apply_preset_file(const std::string& preset_name) {
    // Guard: only full-apply to a printer not yet provisioned, meaning its wizard has
    // not completed and this preset was never merged into it. A provisioned printer
    // still gets narrow migrations:
    // filament_sensors, default_macros, role keys the stored config never held
    // (fans/*, heaters/*, temp_sensors/*, seeded only when absent). Without this,
    // fixing a preset only helps fresh installs: existing users stay broken even
    // after an update.
    const bool wizard_done = get<bool>(df() + "wizard_completed", false);
    const bool provisioned = wizard_done || preset_already_applied(preset_name);
    if (provisioned) {
        // The merge addresses the printer both through df() pointers and as
        // /printers/<id>, so both have to be usable.
        if (active_printer_id_.empty() || !pointer_tokens(df()) ||
            (data.contains("printers") && !data["printers"].is_object())) {
            spdlog::info("[Config] Printer provisioned, skipping preset '{}' merge", preset_name);
            return false;
        }
        const std::optional<json> preset_json = load_preset(preset_name, false);
        const json* preset_printer_ptr =
            preset_json ? helix::json_util::find_object(*preset_json, "printer") : nullptr;
        if (!preset_printer_ptr) {
            spdlog::info("[Config] Printer provisioned, skipping preset '{}' merge", preset_name);
            return false;
        }
        const auto& preset_printer = *preset_printer_ptr;
        bool changed = false;
        // A mark that matched through the recorded type takes the real name, so a later
        // type change compares against it.
        const std::string marker_path = df() + helix::wizard::kPresetApplied;
        const std::string type_prefix = helix::wizard::kPresetAppliedForType;
        if (!wizard_done &&
            get<std::string>(marker_path, "").compare(0, type_prefix.size(), type_prefix) == 0) {
            set<std::string>(marker_path, preset_name);
            changed = true;
        }

        // Migration 1: filament_sensors. Two cases:
        //  A) filament_sensors.sensors is empty/missing → seed from preset
        //     (original installs whose old preset didn't write the block).
        //  B) Block exists but the preset has been updated to assign RUNOUT
        //     to sensors that the user's stored copy still has at "none" —
        //     stale role=none from a prior preset version. Upgrade those
        //     specific sensors. A role the user chose (kSensorRoleUserSet),
        //     "none" included, is never changed; role=none entries the preset
        //     also wants at none are left alone.
        if (const json* preset_fs_ptr =
                helix::json_util::find_member(preset_printer, "filament_sensors")) {
            const auto& preset_fs = *preset_fs_ptr;
            json::json_pointer sensors_ptr(df() + "filament_sensors/sensors");

            if (!data.contains(sensors_ptr) ||
                (data.at(sensors_ptr).is_array() && data.at(sensors_ptr).empty())) {
                auto& printer_node = data["printers"][active_printer_id_];
                if (!printer_node.is_object()) {
                    printer_node = json::object();
                }
                printer_node["filament_sensors"] = preset_fs;
                spdlog::info("[Config] Migrated filament_sensors from preset '{}' "
                             "(existing block was empty)",
                             preset_name);
                changed = true;
            } else if (const json* preset_sensors =
                           helix::json_util::find_array(preset_fs, "sensors");
                       preset_sensors && data.at(sensors_ptr).is_array()) {
                auto& user_sensors = data.at(sensors_ptr);
                for (const auto& preset_sensor : *preset_sensors) {
                    if (!preset_sensor.is_object())
                        continue;
                    std::string preset_klipper =
                        helix::json_util::safe_string(preset_sensor, "klipper_name");
                    std::string preset_role =
                        helix::json_util::safe_string(preset_sensor, "role", "none");
                    if (preset_klipper.empty() || preset_role == "none")
                        continue;
                    bool found = false;
                    for (auto& user_sensor : user_sensors) {
                        if (!user_sensor.is_object())
                            continue;
                        if (helix::json_util::safe_string(user_sensor, "klipper_name") !=
                            preset_klipper)
                            continue;
                        found = true;
                        std::string user_role =
                            helix::json_util::safe_string(user_sensor, "role", "none");
                        // Only upgrade a role=none the user did not choose: never
                        // overwrite an explicit user assignment, "none" included.
                        if (user_role == "none" &&
                            !helix::json_util::read_field<bool>(user_sensor,
                                                                helix::wizard::kSensorRoleUserSet)
                                 .value_or(false)) {
                            user_sensor["role"] = preset_role;
                            changed = true;
                            spdlog::info(
                                "[Config] Upgraded sensor '{}' role: none -> {} (preset '{}')",
                                preset_klipper, preset_role, preset_name);
                        }
                        break;
                    }
                    // Sensor in preset but missing entirely from user settings → append.
                    if (!found) {
                        user_sensors.push_back(preset_sensor);
                        changed = true;
                        spdlog::info("[Config] Added missing sensor '{}' from preset '{}'",
                                     preset_klipper, preset_name);
                    }
                }
            }
        }

        // Migration 2: default_macros. A stored macro is replaced with the
        // preset's CURRENT text only when it byte-matches an EARLIER release's
        // text for that (preset, key) pair (stale_default_macro_text()): a
        // user's own edit, or an already-migrated macro, never matches and is
        // left untouched. Idempotent: once migrated the stored text equals the
        // current text, not the stale one, so a second run finds nothing to do.
        if (const json* preset_macros_ptr =
                helix::json_util::find_object(preset_printer, "default_macros")) {
            auto stale_it = stale_default_macro_text().find(preset_name);
            json::json_pointer macros_ptr(df() + "default_macros");
            if (stale_it != stale_default_macro_text().end() && data.contains(macros_ptr) &&
                data.at(macros_ptr).is_object()) {
                auto& user_macros = data.at(macros_ptr);
                const auto& preset_macros = *preset_macros_ptr;
                for (const auto& [macro_key, stale_text] : stale_it->second) {
                    if (helix::json_util::read_field<std::string>(user_macros, macro_key) !=
                        stale_text) {
                        continue;
                    }
                    auto preset_text =
                        helix::json_util::read_field<std::string>(preset_macros, macro_key.c_str());
                    if (!preset_text) {
                        continue;
                    }
                    user_macros[macro_key] = *preset_text;
                    changed = true;
                    spdlog::info(
                        "[Config] Migrated default_macros.{} from preset '{}' (stale text)",
                        macro_key, preset_name);
                }
            }
        }

        // Migration 3: role keys. Seed the hardware mappings the preset defines onto a
        // machine provisioned before the preset landed, writing only absent keys. A present
        // value is the user's or the auto-heal path's call; an empty one is a declined
        // role, and reseeding it reopens the Fans wizard every boot (#2040).
        // leds/strip is deliberately excluded — a preset LED name the machine lacks
        // raises "Configured LED strip not found", which notify_user reports ahead of
        // the toast this migration exists to silence.
        {
            auto& printer_node = data["printers"][active_printer_id_];
            if (!printer_node.is_object()) {
                printer_node = json::object();
            }
            for (const char* group : {"fans", "heaters", "temp_sensors"}) {
                const json* preset_group = helix::json_util::find_object(preset_printer, group);
                if (!preset_group ||
                    (printer_node.contains(group) && !printer_node[group].is_object())) {
                    continue;
                }
                for (const auto& [key, val] : preset_group->items()) {
                    if (!val.is_string() || val.get<std::string>().empty()) {
                        continue;
                    }
                    const std::string rel = std::string(group) + "/" + key;
                    const json* stored = try_get_json(df() + rel);
                    const bool held = stored != nullptr && stored->is_string();
                    if (!held) {
                        printer_node[group][key] = val;
                        changed = true;
                        spdlog::info("[Config] Seeded '{}' from preset '{}'", rel, preset_name);
                    }
                }
            }
        }

        if (changed) {
            save();
            return true;
        }
        spdlog::info("[Config] Printer provisioned, preset '{}' already applied (no upgrades)",
                     preset_name);
        return false;
    }

    const std::optional<json> loaded_preset = load_preset(preset_name, true);
    if (!loaded_preset) {
        return false;
    }
    const json& preset_json = *loaded_preset;

    // Deep-merge the "printer" section (hardware, fans, heaters, input, etc.) into
    // the active printer subtree. Guarded by the provisioned check above, so this
    // only runs on fresh-install / pre-wizard state, which makes it safe to seed
    // scaffolded hardware defaults from the preset without a hardcoded allowlist.
    //
    // EXCEPTION: connection settings are deployment-specific and are owned by the
    // Connection wizard step, which runs BEFORE this preset is applied and saves the
    // user's real Moonraker host/port. No shipped preset carries them
    // (assets/config/presets/README.md); stripping the keys here is what keeps a
    // preset that did from overwriting the user's entered IP and pointing
    // HelixScreen at localhost on the next restart.
    const json* preset_printer = helix::json_util::find_object(preset_json, "printer");
    if (preset_printer && !active_printer_id_.empty() &&
        (!data.contains("printers") || data["printers"].is_object())) {
        json patch = *preset_printer;
        patch.erase("moonraker_host");
        patch.erase("moonraker_port");
        patch.erase("moonraker_api_key");
        auto& printer_node = data["printers"][active_printer_id_];
        if (!printer_node.is_object()) {
            printer_node = json::object();
        }
        printer_node.merge_patch(patch);
    }

    // The device-level "display" and "input" blocks below describe the PRINTER'S
    // OWN PANEL — rotation and white balance in one, the touch calibration matrix
    // in the other. Seeding them is correct only when
    // HelixScreen is the thing driving that panel. A separate host that merely
    // talks to the printer over the network (a Pi with its own touchscreen that
    // detected a Centauri Carbon during the wizard, say) would otherwise come up
    // rotated with a foreign touch matrix — and `display.rotation_probed: true`
    // then suppresses the first-boot rotation probe that would have corrected it.
    //
    // The per-printer "printer" merge above stays unconditional: that block is
    // about the printer, which is equally true from across the network.
    //
    // Both call paths have the host by this point. The wizard persists it in the
    // Connection step, which runs before PrinterIdentify applies the preset;
    // auto-detection can only run once a connection using that same key succeeded.
    const std::string moonraker_host = get<std::string>(df() + "moonraker_host", "");
    const bool on_this_device = preset_targets_this_device(moonraker_host);

    if (!on_this_device) {
        spdlog::info("[Config] Preset '{}': Moonraker host '{}' is not this machine — "
                     "leaving device display/input settings alone",
                     preset_name, moonraker_host);
    }

    // Deep-merge device-level display settings (preserves keys not in preset)
    const json* preset_display =
        on_this_device ? helix::json_util::find_object(preset_json, "display") : nullptr;
    if (preset_display) {
        if (!helix::json_util::find_object(data, "display")) {
            data["display"] = json::object();
        }
        data["display"].merge_patch(*preset_display);
    }

    // Deep-merge device-level input settings (preserves keys not in preset).
    // This seeds top-level /input/* — e.g. touch calibration (read from
    // /input/calibration/*) — which is distinct from the
    // per-printer "printer.input" block above. Pre-wizard only (guarded by
    // wizard_completed), so it's safe to seed scaffolded defaults.
    const json* preset_input =
        on_this_device ? helix::json_util::find_object(preset_json, "input") : nullptr;
    if (preset_input) {
        if (!helix::json_util::find_object(data, "input")) {
            data["input"] = json::object();
        }
        data["input"].merge_patch(*preset_input);
    }

    // A printer whose only speaker is its own beeper sounds through M300, which waits in
    // the same G-code queue as the print, so its preset can ship sound off. The host case
    // keeps its own audio. Pre-wizard only, like the blocks above: a user's choice stands.
    const auto preset_sounds =
        on_this_device ? helix::json_util::read_field<bool>(preset_json, "sounds_enabled")
                       : std::nullopt;
    if (preset_sounds) {
        data["sounds_enabled"] = *preset_sounds;
    }

#if !defined(HELIX_SPLASH_ONLY) && !defined(HELIX_WATCHDOG)
    // Populate per-printer `type` from the database entry whose `preset` field matches.
    // Without this, the home panel's image widget has no printer_type to look up and
    // falls back to the generic CoreXY image. Only the main app applies presets at
    // runtime — splash/watchdog just read existing config — so PrinterDetector (which
    // pulls in the full printer database) is excluded from those binaries.
    std::string type_key = df() + helix::wizard::PRINTER_TYPE;
    if (get<std::string>(type_key, "").empty()) {
        std::string type_name = PrinterDetector::get_name_for_preset(preset_name);
        if (!type_name.empty()) {
            set<std::string>(type_key, type_name);
            spdlog::info("[Config] Preset '{}' resolved to printer type '{}'", preset_name,
                         type_name);
        } else {
            spdlog::warn("[Config] No database entry matches preset '{}' — printer type unset",
                         preset_name);
        }
    }
#endif

    set<std::string>(df() + helix::wizard::kPresetApplied, preset_name);
    spdlog::info("[Config] Applied preset '{}' to active printer", preset_name);
    save();
    return true;
}

bool Config::is_wizard_required() {
    // Check per-printer wizard_completed first
    if (!active_printer_id_.empty()) {
        const json* wc = try_get_json(df() + "wizard_completed");
        if (wc != nullptr && wc->is_boolean()) {
            bool is_completed = wc->get<bool>();
            spdlog::trace("[Config] Per-printer wizard_completed = {}", is_completed);
            return !is_completed;
        }
    }

    // Fall back to root-level wizard_completed (backward compat)
    if (const json* wizard_completed = try_get_json("/wizard_completed")) {
        if (wizard_completed->is_boolean()) {
            bool is_completed = wizard_completed->get<bool>();
            spdlog::trace("[Config] Root wizard_completed flag = {}", is_completed);
            return !is_completed;
        }
        spdlog::warn("[Config] wizard_completed has invalid type, treating as unset");
    }

    // No flag set - wizard has never been run
    spdlog::debug("[Config] No wizard_completed flag found, wizard required");
    return true;
}

bool Config::is_wifi_expected() {
    return get<bool>("/wifi_expected", false);
}

void Config::set_wifi_expected(bool expected) {
    set("/wifi_expected", expected);
}

std::string Config::get_language() {
    return get<std::string>("/language", "en");
}

void Config::set_language(const std::string& lang) {
    set("/language", lang);
}

bool Config::is_beta_features_enabled() {
#if !defined(HELIX_SPLASH_ONLY) && !defined(HELIX_WATCHDOG)
    // In test mode, default to true unless explicitly set to false
    auto* rt = get_runtime_config();
    if (rt && rt->is_test_mode()) {
        return get<bool>("/beta_features", true);
    }
#endif

    return get<bool>("/beta_features", false);
}

void Config::reset_to_defaults() {
    spdlog::info("[Config] Resetting configuration to factory defaults");

    // Reset to default configuration with empty moonraker_host (requires reconfiguration)
    // and include user preferences (brightness, sounds, etc.) with wizard_completed=false
    data = get_default_config("", true);

    // The defaults carry their own printer map (keyed "default"), so any
    // previously active id is now dangling — df() would route at a node that
    // does not exist and vivify it on the next set(). Callers that schedule a
    // restart never notice; the ones that stay live would.
    refresh_active_printer_id();

    // The restore chain reads these tiers whenever settings.json goes missing,
    // so a surviving backup would resurrect this pre-reset document on any
    // later loss of the file. No settings backup is written afterwards: init()
    // and save() both refuse to back up a wizard-incomplete document, which the
    // defaults are. The env backup comes back on the next start from the
    // unchanged helixscreen.env, which a factory reset does not touch. A copy
    // that is not the printer's install leaves the install's backups alone.
    if (writes_backups()) {
        remove_backups(config_backup_search_paths());
        remove_backups(env_backup_search_paths());
    }

    spdlog::info("[Config] Configuration reset to defaults. Wizard will run on next startup.");
}

MacroConfig Config::get_macro(const std::string& key, const MacroConfig& default_val) {
    const json* val = try_get_json(df() + "default_macros/" + key);
    if (val == nullptr) {
        spdlog::trace("[Config] Macro '{}' not found, using default", key);
        return default_val;
    }

    // Handle string format (backward compatibility): use as both label and gcode
    if (val->is_string()) {
        std::string macro = val->get<std::string>();
        spdlog::trace("[Config] Macro '{}' is string format: '{}'", key, macro);
        return {macro, macro};
    }

    // Handle object format: {label, gcode}. A field of the wrong type makes the
    // whole entry unusable rather than half of it.
    if (val->is_object()) {
        const auto label = val->find("label");
        const auto gcode = val->find("gcode");
        if ((label != val->end() && !label->is_string()) ||
            (gcode != val->end() && !gcode->is_string())) {
            spdlog::warn("[Config] Error reading macro '{}': label and gcode must be strings", key);
            return default_val;
        }
        MacroConfig result;
        result.label = label != val->end() ? label->get<std::string>() : default_val.label;
        result.gcode = gcode != val->end() ? gcode->get<std::string>() : default_val.gcode;
        spdlog::trace("[Config] Macro '{}': label='{}', gcode='{}'", key, result.label,
                      result.gcode);
        return result;
    }

    spdlog::warn("[Config] Macro '{}' has unexpected type, using default", key);
    return default_val;
}
