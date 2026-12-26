// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AmsBackendHappyHare: what configfile and mmu_machine say, and the tunables kept across restarts.

#include "ams_backend_happy_hare.h"
#include "config.h"
#include "core/text_io.h"
#include "happy_hare_status_parse.h"
#include "i_moonraker_api.h"
#include "json_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cmath>

namespace helix {

namespace {

constexpr const char* kBlobifierMargin = "variable_skew_correction";

/// Shared empty object so the resolver can be handed a missing source without
/// every caller minting its own temporary.
const nlohmann::json& hh_empty_object() {
    static const nlohmann::json empty = nlohmann::json::object();
    return empty;
}

} // namespace

namespace {
/// Happy Hare 4.2 reads an empty form_tip_macro as no tip forming; before it,
/// an unload failed looking for a macro named ''.
constexpr double kEmptyTipMacroSkipsSince = 4.2;
} // namespace

void AmsBackendHappyHare::apply_tip_method_config(const nlohmann::json& settings,
                                                  const happy_hare::MachineLayout& layout) {
    // form_tip_macro decides the tip method the way Happy Hare does internally: a macro
    // name containing "cut" (e.g., _MMU_CUT_TIP) is a cutter system, anything else
    // (e.g., _MMU_FORM_TIP) is tip-forming.
    if (!layout.v4 && !json_util::find_object(settings, "mmu")) {
        spdlog::debug("[AMS HappyHare] No mmu section in configfile settings");
        return;
    }

    TipMethod method = TipMethod::NONE;
    const nlohmann::json* macro_value =
        happy_hare::find_config_param(settings, layout, "form_tip_macro");

    if (macro_value && macro_value->is_string()) {
        std::string macro = macro_value->get<std::string>();

        // Convert to lowercase for comparison (same as Happy Hare)
        std::string lower_macro = helix::text_io::to_lower(macro);

        if (lower_macro.empty() && layout.since(kEmptyTipMacroSkipsSince)) {
            method = TipMethod::NONE;
        } else if (lower_macro.find("cut") != std::string::npos) {
            method = TipMethod::CUT;
        } else {
            method = TipMethod::TIP_FORM;
        }

        spdlog::info("[AMS HappyHare] Tip method from config: {} (form_tip_macro={})",
                     tip_method_to_string(method), macro);
    } else {
        // No form_tip_macro configured — default to tip-forming
        // (Happy Hare default macro is _MMU_FORM_TIP, not a cutter)
        method = TipMethod::TIP_FORM;
        spdlog::info("[AMS HappyHare] No form_tip_macro in config, defaulting "
                     "to TIP_FORM");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.tip_method = method;
    }

    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendHappyHare::apply_selector_type_config(const nlohmann::json& settings,
                                                     const nlohmann::json& live_mmu_machine) {
    // VirtualSelector = Type B (hub topology: 3MS, Box Turtle, Night Owl, Angry Beaver)
    // LinearSelector/RotarySelector/ServoSelector = Type A (linear: ERCF, Tradrack)
    // Each unit names its own, so a mixed rig gets one topology per unit.
    auto units = happy_hare::read_machine_units(settings, live_mmu_machine);
    if (units.empty()) {
        spdlog::debug("[AMS HappyHare] No mmu_machine fields for selector type");
        return;
    }
    for (size_t u = 0; u < units.size(); ++u) {
        spdlog::info("[AMS HappyHare] Unit {}: selector {}, gates {}+{} '{}'", u,
                     units[u].selector_type, units[u].first_gate, units[u].num_gates,
                     units[u].display_name);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!units[0].selector_type.empty()) {
            selector_type_ = units[0].selector_type;
        }
        machine_units_ = std::move(units);
#if HELIX_HAS_PATH_SENSORS
        // A unit-prefixed sensor object read before the unit list placed nowhere, and
        // Moonraker resends it only when it changes.
        for (const auto& [name, raw] : sensor_object_raw_) {
            apply_sensor_object_locked(name, raw);
        }
#endif
        if (slots_.is_initialized()) {
            // The first gate_status frame usually lands before this answer, and
            // the machine's own split is the one to show.
            initialize_slots(slots_.slot_count());
        } else {
            update_unit_topologies();
        }
    }

    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendHappyHare::apply_config_defaults(const nlohmann::json& settings,
                                                const happy_hare::MachineLayout& layout) {
    // Initial values of speeds and distances. These serve as defaults until the
    // user overrides them via the UI.
    if (!layout.v4 && !json_util::find_object(settings, "mmu")) {
        spdlog::debug("[AMS HappyHare] No mmu section in configfile for defaults");
        return;
    }

    auto parse_float = [&](const char* key, float& out) {
        if (const auto v = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, key))) {
            out = *v;
        }
    };

    auto parse_int = [&](const char* key, int& out) {
        if (const auto v = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, key))) {
            out = static_cast<int>(*v);
        }
    };

    {
        std::lock_guard<std::mutex> lock(mutex_);

        parse_float("gear_from_buffer_speed", config_defaults_.gear_from_buffer_speed);
        parse_float("gear_from_spool_speed", config_defaults_.gear_from_spool_speed);
        parse_float("gear_unload_speed", config_defaults_.gear_unload_speed);
        parse_float("selector_move_speed", config_defaults_.selector_move_speed);
        parse_float("extruder_load_speed", config_defaults_.extruder_load_speed);
        parse_float("extruder_unload_speed", config_defaults_.extruder_unload_speed);
        parse_float("toolhead_sensor_to_nozzle", config_defaults_.toolhead_sensor_to_nozzle);
        parse_float("toolhead_extruder_to_nozzle", config_defaults_.toolhead_extruder_to_nozzle);
        parse_float("toolhead_entry_to_extruder", config_defaults_.toolhead_entry_to_extruder);
        parse_float("toolhead_ooze_reduction", config_defaults_.toolhead_ooze_reduction);
        parse_int("sync_to_extruder", config_defaults_.sync_to_extruder);
        parse_int("clog_detection", config_defaults_.clog_detection);
        config_defaults_.detection_length = happy_hare::read_config_number(
            happy_hare::find_config_param(settings, layout, "detection_length"));
        if (const auto temp = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, "default_extruder_temp"));
            temp && *temp > 0) {
            config_defaults_.default_extruder_temp = static_cast<int>(std::lround(*temp));
        }
        if (const auto v = happy_hare::read_config_number(
                happy_hare::find_config_param(settings, layout, "autotune_rotation_distance"))) {
            config_defaults_.autotune_rotation_distance = *v != 0.0f;
        }

        config_defaults_.loaded = true;

        spdlog::info("[AMS HappyHare] Config defaults loaded: "
                     "gear_buf={}, gear_spool={}, gear_unload={}, "
                     "ext_load={}, ext_unload={}, "
                     "sensor_to_nozzle={}, extruder_to_nozzle={}",
                     config_defaults_.gear_from_buffer_speed,
                     config_defaults_.gear_from_spool_speed, config_defaults_.gear_unload_speed,
                     config_defaults_.extruder_load_speed, config_defaults_.extruder_unload_speed,
                     config_defaults_.toolhead_sensor_to_nozzle,
                     config_defaults_.toolhead_extruder_to_nozzle);
    }

    load_persisted_overrides();
}

void AmsBackendHappyHare::apply_blobifier_config(const nlohmann::json& settings) {
    const nlohmann::json* vars = json_util::find_object(settings, "gcode_macro _blobifier_vars");
    const bool margin = vars && vars->contains(kBlobifierMargin) &&
                        json_util::find_object(settings, "gcode_macro blobifier");
    std::lock_guard<std::mutex> lock(mutex_);
    blobifier_skew_margin_ = margin;
}

helix::ams::SkewSupport AmsBackendHappyHare::skew_support() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A toolhead cutter drives to its pin with plain moves, which skew would put off target.
    if (!blobifier_skew_margin_ || system_info_.tip_method == TipMethod::CUT)
        return {};
    return {helix::ams::SkewSupport::Kind::NeedsMargin, "gcode_macro _blobifier_vars",
            kBlobifierMargin};
}

void AmsBackendHappyHare::query_config_from_printer() {
    if (!client_) {
        return;
    }

    // One query feeds every connect-time config reader. The live mmu_machine object comes
    // along because v4 keeps selector_type, filament_heater and environment_sensor there,
    // per unit, and leaves configfile carrying only the version.
    nlohmann::json objects = json_util::null_object({"mmu_machine"});
    objects["configfile"] = json_util::string_array({"settings"});
    // Happy Hare keeps its calibrated bowden lengths there.
    objects["save_variables"] = json_util::string_array({"variables"});
    nlohmann::json params = json_util::objects_params(std::move(objects));

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token](nlohmann::json response) {
            // L081 Mechanism C: defer member access (system_info_, selector_type_,
            // dryer_info_, config_defaults_, emit_event) to main thread.
            token.defer("AmsBackendHappyHare::config_apply", [this,
                                                              response = std::move(response)]() {
                const auto* status = json_util::find_path(response, "result", "status");
                if (!status) {
                    spdlog::warn("[AMS HappyHare] configfile query returned no status");
                    return;
                }
                const auto* settings_obj = json_util::find_path(*status, "configfile", "settings");
                if (!settings_obj || !settings_obj->is_object()) {
                    spdlog::warn("[AMS HappyHare] configfile settings unavailable");
                    return;
                }

                const auto& settings = *settings_obj;
                const nlohmann::json* live_mm = &hh_empty_object();
                if (const auto* mmu_machine = json_util::find_member(*status, "mmu_machine")) {
                    live_mm = mmu_machine;
                }

                const happy_hare::MachineLayout layout =
                    happy_hare::read_machine_layout(settings, *live_mm);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    machine_layout_ = layout;
                    endless_spool_auto_groups_ =
                        happy_hare::read_config_number(
                            happy_hare::find_config_param(settings, layout,
                                                          "endless_spool_auto_groups"))
                            .value_or(0.0F) != 0.0F;
#if HELIX_HAS_TOOL_MAP_EDITOR
                    config_default_ttg_map_ = happy_hare::read_config_int_list(
                        happy_hare::find_config_param(settings, layout, "default_ttg_map"));
                    config_default_es_groups_ =
                        happy_hare::read_config_int_list(happy_hare::find_config_param(
                            settings, layout, "default_endless_spool_groups"));
#endif // HELIX_HAS_TOOL_MAP_EDITOR
                    system_info_.version = layout.version;
                    apply_bypass_support_locked();
                    sync_extras_fields_locked();
                    migrate_record_weights_locked();
                }
                spdlog::info("[AMS HappyHare] Happy Hare {} ({} layout)",
                             layout.version.empty() ? "version unknown" : layout.version,
                             layout.v4 ? "v4" : "v3");

                apply_tip_method_config(settings, layout);
                apply_selector_type_config(settings, *live_mm);
                apply_bowden_lengths(*status);
                apply_heater_config(settings, *live_mm, layout);
                apply_blobifier_config(settings);
                emit_event(EVENT_STATE_CHANGED);
                apply_config_defaults(settings, layout);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[AMS HappyHare] Failed to query configfile: {}", err.message);
        });
}

void AmsBackendHappyHare::load_persisted_overrides() {
    if (!api_) {
        adopt_hh_tuning(nlohmann::json::object(), /*writable=*/false);
        return;
    }
    hh_tuning_reading_ = true;
    auto token = lifetime_.token();
    api_->database_get_item(
        kHhTuningNamespace, kHhTuningKey,
        [this, token](const nlohmann::json& value) {
            token.defer("AmsBackendHappyHare::hh_tuning_read", [this, value]() {
                adopt_hh_tuning(value.is_object() ? value : nlohmann::json::object(), true);
            });
        },
        [this, token](const MoonrakerError& err) {
            // Nothing stored yet reads as an empty document; any other
            // failure keeps what is stored there untouched.
            const bool absent = err.is_not_found();
            if (!absent) {
                spdlog::warn("[AMS HappyHare] Couldn't read the tuning values: {}", err.message);
            }
            token.defer("AmsBackendHappyHare::hh_tuning_unread",
                        [this, absent]() { adopt_hh_tuning(nlohmann::json::object(), absent); });
        });
}

void AmsBackendHappyHare::adopt_hh_tuning(nlohmann::json doc, bool writable) {
    bool changed = false;
    hh_tuning_reading_ = false;
    // Tuning kept in the local config before it lived in Moonraker belongs to
    // the printer this screen drives: it moves there, once.
    auto* config = helix::Config::get_instance();
    if (const nlohmann::json* local = config->try_get_json("/hh_overrides");
        writable && doc.empty() && local && local->is_object()) {
        doc = *local;
        config->get_json("").erase("hh_overrides");
        config->save();
        changed = true;
    }
    // A change made before the read lands on what the read found.
    json_util::for_each_member(hh_tuning_unsaved_,
                               [&](const std::string& key, const nlohmann::json& entry) {
                                   doc[key] = entry;
                                   changed = true;
                               });
    if (writable) {
        hh_tuning_read_ = true;
        hh_tuning_unsaved_ = nlohmann::json::object();
    }
    // An override saved against the built-in default, not the printer's own,
    // still applies: the built-ins stood in whenever the printer's config
    // could not be read. Its record is re-pointed at the real default.
    const ConfigDefaults builtin;
    UserOverrides loaded;
    auto load = [&](const std::string& key, auto& field, auto current_default,
                    auto builtin_default) {
        using T = decltype(current_default);
        std::string name = key;
        // Records saved under the action id selector_speed load too.
        if (!json_util::has_member(doc, name) && key == "selector_move_speed") {
            name = "selector_speed";
        }
        auto* entry = helix::json_util::find_object(doc, name);
        if (entry == nullptr) {
            return;
        }
        const T saved_default =
            static_cast<T>(helix::json_util::safe_double(*entry, "config_default", -999.0));
        auto same = [](T a, T b) { return std::abs(static_cast<float>(a - b)) < 0.01f; };
        if (!same(saved_default, current_default)) {
            if (!same(saved_default, builtin_default)) {
                spdlog::info("[AMS HappyHare] Dropping stale override {} "
                             "(config changed: {} -> {})",
                             key, saved_default, current_default);
                return;
            }
            spdlog::info("[AMS HappyHare] Keeping override {} saved against the built-in "
                         "default {} (printer's default {})",
                         key, saved_default, current_default);
            (*entry)["config_default"] = current_default;
            changed = true;
        }
        const auto value = entry->find("value");
        if (value == entry->end() || !(value->is_number() || value->is_boolean())) {
            spdlog::warn("[AMS HappyHare] Failed to load override {}", key);
            return;
        }
        field = value->get<T>();
        spdlog::debug("[AMS HappyHare] Loaded override {}: {}", key, *field);
    };

    // clang-format off
    load("gear_from_buffer_speed", loaded.gear_from_buffer_speed, config_defaults_.gear_from_buffer_speed, builtin.gear_from_buffer_speed);
    load("gear_from_spool_speed", loaded.gear_from_spool_speed, config_defaults_.gear_from_spool_speed, builtin.gear_from_spool_speed);
    load("gear_unload_speed", loaded.gear_unload_speed, config_defaults_.gear_unload_speed, builtin.gear_unload_speed);
    load("selector_move_speed", loaded.selector_move_speed, config_defaults_.selector_move_speed, builtin.selector_move_speed);
    load("extruder_load_speed", loaded.extruder_load_speed, config_defaults_.extruder_load_speed, builtin.extruder_load_speed);
    load("extruder_unload_speed", loaded.extruder_unload_speed, config_defaults_.extruder_unload_speed, builtin.extruder_unload_speed);
    load("toolhead_sensor_to_nozzle", loaded.toolhead_sensor_to_nozzle, config_defaults_.toolhead_sensor_to_nozzle, builtin.toolhead_sensor_to_nozzle);
    load("toolhead_extruder_to_nozzle", loaded.toolhead_extruder_to_nozzle, config_defaults_.toolhead_extruder_to_nozzle, builtin.toolhead_extruder_to_nozzle);
    load("toolhead_entry_to_extruder", loaded.toolhead_entry_to_extruder, config_defaults_.toolhead_entry_to_extruder, builtin.toolhead_entry_to_extruder);
    load("toolhead_ooze_reduction", loaded.toolhead_ooze_reduction, config_defaults_.toolhead_ooze_reduction, builtin.toolhead_ooze_reduction);
    load("sync_to_extruder", loaded.sync_to_extruder, config_defaults_.sync_to_extruder, builtin.sync_to_extruder);
    // clang-format on

    {
        std::lock_guard<std::mutex> lock(mutex_);
        user_overrides_ = loaded;
        accepted_overrides_ = loaded;
    }
    hh_tuning_ = std::move(doc);
    if (changed && writable) {
        write_hh_tuning();
    }
    reapply_overrides();
}

void AmsBackendHappyHare::store_hh_tuning_entry(const std::string& key, nlohmann::json entry) {
    if (hh_tuning_read_) {
        hh_tuning_[key] = std::move(entry);
        write_hh_tuning();
        return;
    }
    hh_tuning_unsaved_[key] = std::move(entry);
    if (api_ && !hh_tuning_reading_) {
        load_persisted_overrides();
    }
}

void AmsBackendHappyHare::write_hh_tuning() {
    if (!api_ || !hh_tuning_read_) {
        return;
    }
    api_->database_post_item(
        kHhTuningNamespace, kHhTuningKey, hh_tuning_, nullptr, [](const MoonrakerError& err) {
            spdlog::warn("[AMS HappyHare] Couldn't save the tuning values: {}", err.message);
        });
}

/// Helper to get the config default float for a given action key
float AmsBackendHappyHare::get_config_default_float(const std::string& key) const {
    if (key == "gear_from_buffer_speed")
        return config_defaults_.gear_from_buffer_speed;
    if (key == "gear_from_spool_speed")
        return config_defaults_.gear_from_spool_speed;
    if (key == "gear_unload_speed")
        return config_defaults_.gear_unload_speed;
    if (key == "selector_move_speed" || key == "selector_speed")
        return config_defaults_.selector_move_speed;
    if (key == "extruder_load_speed")
        return config_defaults_.extruder_load_speed;
    if (key == "extruder_unload_speed")
        return config_defaults_.extruder_unload_speed;
    if (key == "toolhead_sensor_to_nozzle")
        return config_defaults_.toolhead_sensor_to_nozzle;
    if (key == "toolhead_extruder_to_nozzle")
        return config_defaults_.toolhead_extruder_to_nozzle;
    if (key == "toolhead_entry_to_extruder")
        return config_defaults_.toolhead_entry_to_extruder;
    if (key == "toolhead_ooze_reduction")
        return config_defaults_.toolhead_ooze_reduction;
    return 0.0f;
}

/// Helper to get the config default int for a given action key
int AmsBackendHappyHare::get_config_default_int(const std::string& key) const {
    if (key == "sync_to_extruder")
        return config_defaults_.sync_to_extruder;
    return 0;
}

std::optional<float>* AmsBackendHappyHare::float_override(UserOverrides& o, std::string_view key) {
    const std::pair<std::string_view, std::optional<float>*> held[] = {
        {"gear_from_buffer_speed", &o.gear_from_buffer_speed},
        {"gear_from_spool_speed", &o.gear_from_spool_speed},
        {"gear_unload_speed", &o.gear_unload_speed},
        {"selector_move_speed", &o.selector_move_speed},
        {"extruder_load_speed", &o.extruder_load_speed},
        {"extruder_unload_speed", &o.extruder_unload_speed},
        {"toolhead_sensor_to_nozzle", &o.toolhead_sensor_to_nozzle},
        {"toolhead_extruder_to_nozzle", &o.toolhead_extruder_to_nozzle},
        {"toolhead_entry_to_extruder", &o.toolhead_entry_to_extruder},
        {"toolhead_ooze_reduction", &o.toolhead_ooze_reduction},
    };
    for (const auto& [name, value] : held) {
        if (name == key) {
            return value;
        }
    }
    return nullptr;
}

AmsError AmsBackendHappyHare::send_override(const std::string& key, float value,
                                            const std::string& spelled) {
    return send_override_impl(
        key, value, spelled, [key](UserOverrides& o) { return float_override(o, key); },
        [this, key]() { return get_config_default_float(key); });
}

AmsError AmsBackendHappyHare::send_override(const std::string& key, int value) {
    return send_override_impl(
        key, value, std::to_string(value), [](UserOverrides& o) { return &o.sync_to_extruder; },
        [this, key]() { return get_config_default_int(key); });
}

template <typename T, typename Held, typename Default>
AmsError AmsBackendHappyHare::send_override_impl(const std::string& key, T value,
                                                 const std::string& spelled, Held held,
                                                 Default config_default) {
    std::optional<std::string> cmd;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cmd = test_config_command_locked(key, spelled);
        if (!cmd) {
            return AmsErrorHelper::not_supported("Happy Hare parameter " + key);
        }
        *held(user_overrides_) = value;
    }
    // Shown at once, stored only when Happy Hare took it: a stored value is sent at every connect.
    const auto take_back = [this, held, value]() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (*held(user_overrides_) == value) {
                *held(user_overrides_) = *held(accepted_overrides_);
            }
        }
        emit_event(EVENT_STATE_CHANGED);
    };
    AmsError sent = execute_gcode(
        *cmd,
        [this, key, value, held, config_default]() {
            {
                // A read of the stored values that landed meanwhile knew nothing of this one.
                std::lock_guard<std::mutex> lock(mutex_);
                *held(accepted_overrides_) = value;
                if (!*held(user_overrides_)) {
                    *held(user_overrides_) = value;
                }
            }
            store_hh_tuning_entry(key, {{"value", value}, {"config_default", config_default()}});
        },
        [take_back](const MoonrakerError& err) {
            // A timed-out command may still run.
            if (err.type != MoonrakerErrorType::TIMEOUT) {
                take_back();
            }
        });
    if (!sent.success()) {
        take_back();
    }
    return sent;
}

std::string AmsBackendHappyHare::test_config_param_locked(std::string_view key) const {
    return helix::text_io::to_upper(happy_hare::param_name(key, machine_layout_));
}

void AmsBackendHappyHare::reapply_overrides() {
    // Every active override with its value as MMU_TEST_CONFIG spells it.
    std::vector<std::pair<const char*, std::string>> values;
    auto add_float = [&](const char* key, const std::optional<float>& val, bool integer_fmt) {
        if (val) {
            values.emplace_back(key, integer_fmt ? fmt::format("{:.0f}", *val)
                                                 : fmt::format("{:.1f}", *val));
        }
    };
    auto add_int = [&](const char* key, const std::optional<int>& val) {
        if (val) {
            values.emplace_back(key, std::to_string(*val));
        }
    };

    std::vector<std::string> commands;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Speed sliders (integer format)
        add_float("gear_from_buffer_speed", user_overrides_.gear_from_buffer_speed, true);
        add_float("gear_from_spool_speed", user_overrides_.gear_from_spool_speed, true);
        add_float("gear_unload_speed", user_overrides_.gear_unload_speed, true);
        add_float("selector_move_speed", user_overrides_.selector_move_speed, true);
        add_float("extruder_load_speed", user_overrides_.extruder_load_speed, true);
        add_float("extruder_unload_speed", user_overrides_.extruder_unload_speed, true);
        // Toolhead distances (one decimal)
        add_float("toolhead_sensor_to_nozzle", user_overrides_.toolhead_sensor_to_nozzle, false);
        add_float("toolhead_extruder_to_nozzle", user_overrides_.toolhead_extruder_to_nozzle,
                  false);
        add_float("toolhead_entry_to_extruder", user_overrides_.toolhead_entry_to_extruder, false);
        add_float("toolhead_ooze_reduction", user_overrides_.toolhead_ooze_reduction, false);
        // Int toggles
        add_int("sync_to_extruder", user_overrides_.sync_to_extruder);

        // Each override goes alone, to the unit that takes it: v3 refuses a
        // whole MMU_TEST_CONFIG over one name it does not know, and v4 applies
        // the rest but answers with an error. One no unit takes is left out.
        for (const auto& [key, value] : values) {
            if (auto cmd = test_config_command_locked(key, value)) {
                commands.push_back(std::move(*cmd));
            } else {
                spdlog::info("[AMS HappyHare] Not re-applying {}: no unit takes it", key);
            }
        }
    }

    for (const auto& cmd : commands) {
        spdlog::info("[AMS HappyHare] Re-applying override: {}", cmd);
        execute_gcode(cmd);
    }
}

std::string AmsBackendHappyHare::unit_suffix_locked(int unit) const {
    if (!machine_layout_.v4 || machine_layout_.num_units <= 1) {
        return "";
    }
    return unit == kAllUnits ? std::string(" UNIT=ALL") : " UNIT=" + std::to_string(unit);
}

int AmsBackendHappyHare::active_unit_locked() const {
    return active_unit_ >= 0 ? active_unit_ : 0;
}

bool AmsBackendHappyHare::unit_supports_locked(int unit, happy_hare::UnitFeature feature) const {
    if (unit >= 0 && unit < static_cast<int>(machine_units_.size())) {
        return happy_hare::unit_supports(machine_units_[unit], feature, is_v4_locked());
    }
    happy_hare::MachineUnit fallback;
    fallback.selector_type = selector_type_;
    return happy_hare::unit_supports(fallback, feature, is_v4_locked());
}

std::optional<int> AmsBackendHappyHare::unit_with_locked(happy_hare::UnitFeature feature) const {
    const int active = active_unit_locked();
    if (unit_supports_locked(active, feature)) {
        return active;
    }
    for (int u = 0; u < static_cast<int>(machine_units_.size()); ++u) {
        if (unit_supports_locked(u, feature)) {
            return u;
        }
    }
    return std::nullopt;
}

namespace {
/// The unit capability v4 checks before accepting MMU_TEST_CONFIG @p key.
std::optional<happy_hare::UnitFeature> feature_for_param(std::string_view key) {
    using happy_hare::UnitFeature;
    if (key == "gear_from_buffer_speed")
        return UnitFeature::FilamentBuffer;
    if (key == "selector_move_speed")
        return UnitFeature::SelectorSpeed;
    if (key == "sync_to_extruder")
        return UnitFeature::SyncToExtruder;
    if (key == "clog_detection" || key == "detection_length")
        return UnitFeature::Encoder;
    return std::nullopt;
}

} // namespace

std::optional<int> AmsBackendHappyHare::test_config_unit_locked(std::string_view key) const {
    const int active = active_unit_locked();
    if (happy_hare::param_name(key, machine_layout_).empty()) {
        return std::nullopt;
    }
    // v3 checks only that a parameter names one of its own attributes, which
    // a selector without a moving carriage has no selector_move_speed for.
    if (!is_v4_locked()) {
        return key == "selector_move_speed"
                   ? unit_with_locked(happy_hare::UnitFeature::SelectorSpeed)
                   : std::optional<int>(active);
    }
    // v4 guards these on a fitted sensor, machine-wide.
    if ((key == "toolhead_sensor_to_nozzle" && toolhead_sensor_fitted_ == false) ||
        (key == "toolhead_entry_to_extruder" && extruder_sensor_fitted_ == false)) {
        return std::nullopt;
    }
    if (const auto feature = feature_for_param(key)) {
        return unit_with_locked(*feature);
    }
    return active;
}

std::optional<std::string>
AmsBackendHappyHare::test_config_command_locked(std::string_view key,
                                                const std::string& value) const {
    const auto unit = test_config_unit_locked(key);
    const std::string param = test_config_param_locked(key);
    if (!unit || param.empty()) {
        return std::nullopt;
    }
    return fmt::format("MMU_TEST_CONFIG {}={}{}", param, value,
                       happy_hare::param_is_per_unit(key) ? unit_suffix_locked(*unit)
                                                          : std::string{});
}

} // namespace helix
