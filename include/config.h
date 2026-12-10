// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file config.h
 * @brief JSON configuration singleton with RFC 6901 pointer syntax accessors
 *
 * @pattern Singleton with template accessors and default fallbacks
 * @threading Main thread only (not thread-safe)
 *
 * @see Friend test access pattern for unit testing
 */

#pragma once

#include "config_storage.h"
#include "json_fwd.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: Config holds its document by value and its getters are templates

namespace helix {

namespace config::detail {

/// JSON type that Config::get<T>(ptr, default) needs the stored value to hold.
/// Used only to name the expectation in the warning logged when a persisted
/// value has the wrong type; not a conversion rule.
template <typename T> constexpr const char* expected_json_type() {
    if constexpr (std::is_same_v<T, bool>) {
        return "boolean";
    } else if constexpr (std::is_same_v<T, std::string>) {
        return "string";
    } else if constexpr (std::is_arithmetic_v<T>) {
        return "number";
    } else {
        return "value";
    }
}

template <typename> inline constexpr bool always_false_v = false;

/// Whether nlohmann's get<T>() can read @p node without throwing. An int or a
/// float accepts a JSON boolean (nlohmann converts it), but nlohmann's own
/// number types (double, int64_t, uint64_t) do not, and a boolean does not
/// accept a number. A T not listed here fails to compile, so a new
/// instantiation of Config::get<T>(ptr, default) has to say what it can read.
template <typename T> bool converts_to(const nlohmann::json& node) {
    if constexpr (std::is_same_v<T, nlohmann::json>) {
        return true;
    } else if constexpr (std::is_same_v<T, bool>) {
        return node.is_boolean();
    } else if constexpr (std::is_same_v<T, nlohmann::json::number_float_t> ||
                         std::is_same_v<T, nlohmann::json::number_integer_t> ||
                         std::is_same_v<T, nlohmann::json::number_unsigned_t>) {
        return node.is_number();
    } else if constexpr (std::is_arithmetic_v<T>) {
        return node.is_number() || node.is_boolean();
    } else if constexpr (std::is_same_v<T, std::string>) {
        return node.is_string();
    } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
        if (!node.is_array()) {
            return false;
        }
        for (const auto& element : node) {
            if (!element.is_string()) {
                return false;
            }
        }
        return true;
    } else {
        static_assert(always_false_v<T>, "Config::get<T>: add T to config::detail::converts_to");
        return false;
    }
}

} // namespace config::detail

/**
 * @brief Configuration for a user-customizable macro button
 *
 * Stores both the display label (shown on button) and the G-code
 * command to execute. Supports backward compatibility with string-only
 * config entries where the string is used as both label and gcode.
 */
struct MacroConfig {
    std::string label; ///< Human-readable button label
    std::string gcode; ///< G-code macro command to execute
};

/**
 * @brief The default (no-chamber) Cool Down gcode this and every preset ship.
 *
 * Single source of truth for `get_default_macros()`'s seeded "cooldown" text
 * and every preset's own `default_macros.cooldown`. A caller that wants to
 * append dynamically-resolved heater-off commands compares the macro in use
 * against this via `is_default_cooldown_gcode()` to tell an unmodified
 * default from a user's own edit or a single-model preset's own hardcoded
 * chamber line.
 */
extern const char* const kDefaultCooldownGcode;

/**
 * @brief True when `gcode` is exactly the shared default Cool Down text.
 *
 * What `helix::ui::temperature::build_cooldown_gcode()` asks before appending
 * the off commands for the extruders and chamber heater this printer
 * actually has, so a user-customized macro (or a single-model preset's own
 * hardcoded chamber line) always runs exactly as written.
 */
bool is_default_cooldown_gcode(const std::string& gcode);

/**
 * @brief Application configuration manager (singleton)
 *
 * Loads and manages application configuration from JSON file.
 * Uses JSON pointer syntax (RFC 6901) for nested value access.
 *
 * Thread safety: Not thread-safe. Should be initialized once at startup
 * and accessed from main thread only.
 *
 * Example usage:
 * ```cpp
 * Config* cfg = Config::get_instance();
 * cfg->init("/path/to/config.json");
 *
 * // Get with default fallback
 * std::string ip = cfg->get<std::string>(cfg->df() + "moonraker_host", "127.0.0.1");
 *
 * // Set and save
 * cfg->set<int>(cfg->df() + "moonraker_port", 7125);
 * cfg->save();
 * ```
 */
/// Current config schema version — bump when adding new migrations
static constexpr int kCurrentConfigVersion = 37;
/// Oldest config_version still migrated. Config::init() sets a document stamped
/// 1 .. kMinMigratableConfigVersion-1 aside and starts from defaults; version 0
/// is a shipped preset and is still migrated.
static constexpr int kMinMigratableConfigVersion = 9;

class Config {
  private:
    static Config* instance;
    std::string path;
    std::string active_printer_id_;     ///< Currently active printer slug ID
    bool read_only_mode_ = false;       ///< Config directory is on a read-only filesystem
    bool writes_shared_backups_ = true; ///< See set_writes_shared_backups()
    /// Whether this run writes or removes the rolling backups: never in test mode,
    /// nor in a copy that is not the printer's install.
    bool writes_backups() const;
    /// Set by a kReadOnly load: save() then writes only a document that was
    /// already at kCurrentConfigVersion when init() loaded it.
    bool reader_load_ = false;
    bool loaded_document_is_current_ = false;
    std::unique_ptr<ConfigStorage> storage_; ///< Document-level persistence backend
    /// True when storage_ was auto-created from `path` rather than injected by
    /// set_storage(). Only an auto-created backend may be rebuilt when `path`
    /// moves — an injected one is the caller's, and its target is not `path`.
    bool storage_is_default_ = false;

    /// Point storage_ at `path`, rebuilding a stale auto-created backend.
    /// `path` moves whenever init() runs against a different file (printer
    /// switch, and every test that re-points the singleton); without this the
    /// first backend keeps writing to the original file forever.
    void ensure_storage();

    /**
     * @brief Point active_printer_id_ at a printer that actually exists
     *
     * Reads /active_printer_id and falls back to the first entry of /printers
     * that is an object (the map also holds plain settings keys). Leaves
     * /active_printer_id untouched when no printer object exists at all.
     *
     * @return true if /active_printer_id was rewritten (config needs saving)
     */
    bool refresh_active_printer_id();

    /// Epoch-seconds stamp for a new /removed_printers entry, forced strictly
    /// newer than every existing stamp so ordering survives a coarse or
    /// backwards-stepping clock.
    int64_t next_archive_stamp() const;

    /// Drop the oldest /removed_printers entries beyond kMaxArchivedPrinters
    void prune_archived_printers();

    /// Warn that the value at @p json_ptr could not be read as the requested
    /// type and the caller's default was substituted. Out-of-line so this
    /// very widely included header does not pull in spdlog.
    static void log_type_mismatch(const std::string& json_ptr, const char* stored_type,
                                  const char* expected_type);

    /// Warn that a set() could not store its value, so the setting will not
    /// persist. Out-of-line for the same reason as log_type_mismatch().
    static void log_set_failed(const std::string& json_ptr, const char* detail);

    /// The node set() will write at @p json_ptr, creating missing objects on
    /// the way, or nullptr (logged) when the path is malformed or passes
    /// through a scalar or an unusable array index.
    json* create_path(const std::string& json_ptr);

  protected:
    json data;
    /// Target of a get_json() whose path cannot be created; never saved.
    json discarded_write_;

    /// Allow test-only accessor to reach protected/private members
    friend class ConfigTestAccess;

  public:
    /**
     * @brief Construct configuration manager
     *
     * Use get_instance() to obtain singleton instance.
     */
    Config();

    Config(Config& o) = delete;
    void operator=(const Config&) = delete;

    /// How init() treats the document it loads. kMigrate runs the versioned
    /// migrations and saves the result. kReadOnly runs no versioned migration
    /// and saves nothing: the watchdog's crash dialog only reads the config, so
    /// a migration step compiled out of the watchdog is never stamped as done.
    /// The backup restores and the directory creation at the start of init()
    /// still run. After a kReadOnly load, save() writes only a document that
    /// was already at kCurrentConfigVersion.
    enum class LoadPolicy { kMigrate, kReadOnly };

    /**
     * @brief Initialize configuration from file
     *
     * Loads JSON configuration file and sets up default printer path.
     * Creates config file with defaults if it doesn't exist (a kReadOnly load
     * does not).
     *
     * @param config_path Path to the JSON configuration file (the shipped
     *                    callers pass the relative "config/settings.json")
     * @param policy      What to do with an outdated document: the app and the
     *                    firmware migrate; the watchdog passes kReadOnly
     */
    void init(const std::string& config_path, LoadPolicy policy = LoadPolicy::kMigrate);

    /**
     * @brief The settings path init() will actually use for @p config_path
     *
     * Applies the HELIX_CONFIG_DIR override — the directory comes from the
     * env var, the filename from @p config_path, so the
     * settings.json / settings-test.json distinction survives. Pure: creates
     * nothing and touches no state, so callers that only want to *report* the
     * effective path (the --test banner) resolve it the same way init() does
     * instead of printing the unresolved compile-time constant.
     *
     * @param config_path Default path, e.g. RuntimeConfig::kTestConfigPath
     * @return @p config_path when HELIX_CONFIG_DIR is unset or empty
     */
    static std::string resolve_path(const std::string& config_path);

    /**
     * @brief Reset state set by init() for test isolation
     *
     * Empties the persistence path and the active-printer slug so
     * subsequent tests aren't surprised by lingering state. Used by
     * test fixtures that init() the singleton with a temp directory
     * and then delete that directory — without this, a later save()
     * in another test would fail (parent dir gone), trigger
     * CONFIG_RECORD_ERROR, and enqueue a phantom telemetry event in
     * tests that expect a clean queue. Clearing active_printer_id_
     * also keeps is_wizard_required() reading the root-level key
     * rather than a stale per-printer one (FirstRunTour gate tests).
     */
    void clear_path() {
        path.clear();
        active_printer_id_.clear();
        storage_.reset();
        storage_is_default_ = false;
    }

    /**
     * @brief Inject a persistence backend (call BEFORE init()).
     *
     * Default when unset: make_file_config_storage(resolved path). Embedded
     * targets substitute NVS/LittleFS; tests substitute an in-memory mock.
     */
    void set_storage(std::unique_ptr<ConfigStorage> storage) {
        storage_ = std::move(storage);
        storage_is_default_ = false;
    }

#if defined(__cpp_exceptions)
    /**
     * @brief Get configuration value at JSON pointer path
     *
     * Throws nlohmann::json::exception if path doesn't exist.
     * Use the overload with default_value for safer access. Desktop only: the
     * ESP32 build has no exceptions, so firmware code reads with a default.
     *
     * Non-vivifying: uses at() rather than operator[], so a missing path
     * throws instead of silently inserting nulls along the way (#1129).
     *
     * @tparam T Value type to retrieve
     * @param json_ptr JSON pointer path (e.g., "/printer/moonraker_host")
     * @return Configuration value of type T
     * @throws nlohmann::json::exception if path not found
     */
    template <typename T> T get(const std::string& json_ptr) const {
        return data.at(json::json_pointer(json_ptr)).template get<T>();
    };
#endif

    /**
     * @brief Get configuration value with default fallback
     *
     * Safe accessor that returns default_value if the path doesn't exist, holds
     * null, or holds a value of a JSON type that cannot convert to T.
     *
     * The type check matters because settings.json is user-editable: a value
     * like `"home_edit_mode_enabled": "true"` (string where a boolean belongs)
     * makes nlohmann's get<T>() throw type_error.302. That exception used to
     * escape into whatever was reading config at the time, typically a
     * manager's init_subjects() partway through registering its subjects, so a
     * single mistyped key took the whole app down instead of one setting.
     *
     * @tparam T Value type to retrieve
     * @param json_ptr JSON pointer path (e.g., "/printer/moonraker_host")
     * @param default_value Fallback value if path not found or wrongly typed
     * @return Configuration value or default_value
     */
    template <typename T> T get(const std::string& json_ptr, const T& default_value) const {
        const json* node = try_get_json(json_ptr);
        if (node == nullptr || node->is_null()) {
            return default_value;
        }
        if (!config::detail::converts_to<T>(*node)) {
            log_type_mismatch(json_ptr, node->type_name(), config::detail::expected_json_type<T>());
            return default_value;
        }
        return node->template get<T>();
    };

    /**
     * @brief Check if a configuration key exists
     *
     * @param json_ptr JSON pointer path (e.g., "/display/rotate")
     * @return true if the key exists in the configuration
     */
    bool exists(const std::string& json_ptr) const {
        return try_get_json(json_ptr) != nullptr;
    }

    /**
     * @brief Set configuration value at JSON pointer path
     *
     * Creates intermediate paths if they don't exist.
     * Changes are in-memory only until save() is called.
     *
     * A path cannot be created through a component that a corrupted config
     * stores as a scalar (`"input": "oops"` blocks /input/scroll_guard), which
     * nlohmann reports by throwing. That path is refused, logged, and the value
     * dropped: the setting fails to persist, but toggling it does not take the
     * app down.
     *
     * @tparam T Value type to store
     * @param json_ptr JSON pointer path (e.g., "/printer/moonraker_port")
     * @param v Value to set
     * @return The value that was set
     */
    template <typename T> T set(const std::string& json_ptr, T v) {
        if (json* node = create_path(json_ptr)) {
            *node = v;
        }
        return v;
    };

    /**
     * @brief Get a mutable JSON sub-object at path, CREATING it if absent
     *
     * @warning This vivifies. nlohmann's non-const `operator[](json_pointer)`
     * calls get_and_create(), inserting a `null` at every missing component of
     * the path — and Config::save() writes those nulls to settings.json
     * verbatim (it does no pruning). A config full of authoritative-looking
     * `"led": {"selected_strips": null}` garbage is exactly how #1129 cost a
     * reporter hours of debugging.
     *
     * Use this ONLY when you are about to assign through the returned
     * reference. For read-only access use try_get_json(), get_string_array(),
     * get<T>(path, default) or exists() — all non-vivifying.
     *
     * A path set() would refuse (see create_path()) returns a scratch node
     * instead, so writes through it are dropped as set() drops them.
     *
     * @param json_path JSON pointer path
     * @return Mutable reference to the JSON node at path (created if missing)
     */
    json& get_json(const std::string& json_path);

    /**
     * @brief Non-vivifying read-only lookup of a JSON sub-object
     *
     * The safe counterpart to get_json(): returns nullptr when the path is
     * absent and never mutates the config (#1129).
     *
     * @param json_path JSON pointer path
     * @return Pointer to the node at path, or nullptr if it doesn't exist
     */
    const json* try_get_json(const std::string& json_path) const;

    /**
     * @brief Read an array of strings at a JSON pointer path
     *
     * Non-vivifying. Returns an empty vector when the path is absent, is not
     * an array, or holds no string elements; non-string elements are skipped.
     *
     * @param json_path JSON pointer path
     * @return String elements of the array at path (empty if absent/not an array)
     */
    std::vector<std::string> get_string_array(const std::string& json_path) const;

    /**
     * @brief Get macro configuration with label and G-code command
     *
     * Retrieves a macro definition from the default_macros config section.
     * Handles two formats for backward compatibility:
     * - String: "MACRO_NAME" → used as both label and gcode
     * - Object: {"label": "Display Name", "gcode": "MACRO_NAME"}
     *
     * @param key Macro key name (e.g., "macro_1", "load_filament")
     * @param default_val Fallback if key not found or parse error
     * @return MacroConfig with label and gcode fields populated
     */
    MacroConfig get_macro(const std::string& key, const MacroConfig& default_val);

    /**
     * @brief Save current configuration to file
     *
     * Writes the in-memory config through the storage backend and refreshes
     * the rolling backup. Nothing is validated here.
     *
     * @return true if save succeeded, false on error
     */
    bool save();

    /**
     * @brief Get printer config path prefix
     *
     * Returns JSON pointer prefix for the printer configuration.
     * Useful for constructing full paths to printer settings.
     *
     * @return JSON pointer prefix ("/printers/<id>/", or "/printers/default/"
     *         with no active printer)
     */
    std::string df() const;

    /**
     * @brief Get configuration file path
     *
     * @return Absolute path to the loaded configuration file
     */
    std::string get_path();

    /**
     * @brief Check if the config directory is on a read-only filesystem
     *
     * Detected during init() by probing a test file write.
     * When true, save() will skip writes and return false.
     * UI code can use this to show a persistent notification.
     *
     * @return true if filesystem is read-only
     */
    bool is_read_only() const;

    /**
     * @brief Whether init(), save() and a factory reset write the rolling backups
     *
     * The backups in the state dir and $HOME/.helixscreen belong to the printer's
     * installed HelixScreen. Application turns writing them off for any other copy
     * (helix::install_provenance::is_printers_install), so a copy run beside the
     * install never replaces or removes them. init() still restores a missing
     * config from them either way. On until this is called.
     */
    void set_writes_shared_backups(bool writes);

    /// Check if the ACTIVE PRINTER was configured from a platform preset
    bool has_preset() const;

    /// Get the active printer's preset name (e.g., "ad5m"), or empty if none.
    /// Stored at df() + "preset"; a legacy root-level marker is lifted here by
    /// init() and is never read directly, so each printer keeps its own value.
    std::string get_preset() const;

    /// Set the active printer's preset name (written during auto-detection from
    /// printer database)
    void set_preset(const std::string& preset_name);

    /// Erase the active printer's preset marker, plus any legacy root-level one
    /// (set_preset("") is a no-op and cannot clear it)
    void clear_preset();

    /// Whether presets/<preset_name>.json resolves in the writable dir or the
    /// shipped seed bundle
    static bool preset_file_exists(const std::string& preset_name);

    /**
     * @brief Load a preset file and merge hardware config into active printer
     *
     * Loads presets/<preset_name>.json, from the writable directory or the
     * shipped seed bundle. Merges the preset's "printer" section (fans, heaters,
     * temp_sensors, leds, hardware, filament_sensors, default_macros) into the
     * active printer config. The full merge runs only for a printer that is not
     * provisioned (its wizard has not completed and this preset was never merged
     * into it); a provisioned printer still gets the filament_sensors,
     * default_macros and role entries it lacks.
     *
     * @param preset_name Name of the preset (without .json extension)
     * @return true if preset was loaded and merged, false if skipped or error
     */
    bool apply_preset_file(const std::string& preset_name);

    /// True when @p preset_name is the preset recorded as merged into the active printer.
    bool preset_already_applied(const std::string& preset_name) const;

    /**
     * @brief Check if first-run wizard is required
     *
     * True while wizard_completed is false or absent: the active printer's
     * own flag first, then the root-level one.
     *
     * @return true if wizard should run, false otherwise
     */
    bool is_wizard_required();

    /**
     * @brief Check if WiFi connectivity is expected for this device
     *
     * When true, the UI will show WiFi status and settings even if
     * no WiFi hardware is currently detected (e.g., USB adapter unplugged).
     *
     * @return true if WiFi is expected, false otherwise
     */
    bool is_wifi_expected();

    /**
     * @brief Set whether WiFi connectivity is expected
     *
     * Call save() after this to persist the setting.
     *
     * @param expected true if WiFi should be expected
     */
    void set_wifi_expected(bool expected);

    /**
     * @brief Get the current language code
     *
     * @return Language code (e.g., "en", "de", "fr", "es", "ru")
     */
    std::string get_language();

    /**
     * @brief Set the current language
     *
     * Call save() after this to persist the setting.
     *
     * @param lang Language code (e.g., "en", "de", "fr", "es", "ru")
     */
    void set_language(const std::string& lang);

    /**
     * @brief Check if beta features are enabled
     *
     * Beta features are gated behind this flag to allow testing
     * before public release. Reads the "beta_features" config key: true when it
     * is true, false when it is false, and when it is absent true in --test mode
     * (RuntimeConfig) and false otherwise.
     *
     * @return true if beta features should be available
     */
    bool is_beta_features_enabled();

    /**
     * @brief Reset configuration to factory defaults
     *
     * Clears all user settings and restores the config to initial state.
     * This will require the setup wizard to run again.
     * Call save() after this to persist the reset.
     */
    void reset_to_defaults();

    // ========================================================================
    // Multi-printer support
    // ========================================================================

    /**
     * @brief Get the active printer's slug ID
     *
     * @return Active printer ID (e.g., "voronv2", "ender3-pro")
     */
    std::string get_active_printer_id() const;

    /**
     * @brief Switch to a different printer configuration
     *
     * Updates active_printer_id and persists to config.
     * df() will route to the new printer's config section.
     *
     * @param printer_id Slug ID of the printer to activate
     * @return true if printer was found and activated, false otherwise
     */
    bool set_active_printer(const std::string& printer_id);

    /**
     * @brief Get list of all configured printer IDs
     *
     * @return Vector of printer slug IDs (keys of /printers object)
     */
    std::vector<std::string> get_printer_ids() const;

    /**
     * @brief An unused "printer-N" id for a new printer entry
     *
     * N starts one past the printer count and climbs past any id still in use, so ids left
     * behind by a delete never collide.
     */
    std::string next_printer_id() const;

    /// The id of the printer whose Moonraker is at @p host : @p port (7125 when unset); empty
    /// when no printer is.
    std::string find_printer_by_host(const std::string& host, int port) const;

    /// What to call printer @p printer_id: its name, else its detected type, else its host
    /// (a printer added by address has neither until it connects), else @p fallback.
    std::string get_printer_display_name(const std::string& printer_id,
                                         const std::string& fallback) const;

    /// The active printer's display name; its id only when it has none.
    std::string get_active_printer_name() const;

    /**
     * @brief Add a new printer configuration
     *
     * @param printer_id Slug ID for the new printer
     * @param printer_data JSON object with printer configuration
     */
    void add_printer(const std::string& printer_id, const json& printer_data);

    /**
     * @brief Remove a printer configuration
     *
     * The last printer cannot be removed. When the removed printer is the active
     * one, the first printer object left becomes active.
     *
     * @param printer_id Slug ID of the printer to remove
     */
    void remove_printer(const std::string& printer_id);

    /**
     * @brief Move a printer configuration out of the active list, preserving it
     *
     * Used by automatic recovery paths, which remove printers the user never
     * asked to delete. The node is copied to /removed_printers/<id> before it is
     * erased, so a mistaken recovery costs the user a support round-trip rather
     * than their heaters, fans, sensors, macros and Moonraker host.
     *
     * Prefer this over remove_printer() anywhere the removal is not an explicit
     * user action.
     *
     * Each snapshot is stamped with kArchivedAtKey and the archive is trimmed
     * to the kMaxArchivedPrinters most recent entries.
     *
     * @param printer_id Slug ID of the printer to archive
     */
    void archive_printer(const std::string& printer_id);

    /// How many archived printers /removed_printers keeps. Nothing reads the
    /// archive back yet, so it is pure insurance — an unbounded one would grow
    /// settings.json (and every rolling backup of it) without limit.
    static constexpr size_t kMaxArchivedPrinters = 5;

    /// Epoch-seconds field stamped into each /removed_printers entry, used to
    /// decide which entries are the oldest when pruning.
    static constexpr const char* kArchivedAtKey = "archived_at";

    /**
     * @brief Get singleton instance
     *
     * @return Pointer to global Config instance, created on first call; never null
     */
    static Config* get_instance();

    /**
     * @brief Generate a URL-safe slug ID from a printer name
     *
     * Converts to lowercase, replaces spaces/special chars with hyphens,
     * strips leading/trailing hyphens, collapses consecutive hyphens.
     *
     * @param name Human-readable printer name
     * @return Slug ID (e.g., "Voron 2.4" → "voron-2-4")
     */
    static std::string slugify(const std::string& name);
};

} // namespace helix
