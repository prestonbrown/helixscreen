// src/printer/happy_hare_status_parse.cpp
// SPDX-License-Identifier: GPL-3.0-or-later

#include "happy_hare_status_parse.h"

#include "ams_status_json.h"
#include "core/text_io.h"
#include "gcode_response_lines.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <string_view>

namespace helix::happy_hare {
namespace {

namespace tio = ::helix::text_io;

std::optional<int> read_number_as_int(const nlohmann::json& v) {
    if (v.is_number()) {
        return v.get<int>();
    }
    return std::nullopt;
}

/// gate_color_rgb entry: a 0xRRGGBB integer (traditional), or [r, g, b] floats
/// in 0..1 (EMU).
std::optional<uint32_t> read_gate_rgb(const nlohmann::json& v) {
    if (v.is_number_integer()) {
        return static_cast<uint32_t>(v.get<int>());
    }
    if (v.is_array() && v.size() >= 3 && v[0].is_number() && v[1].is_number() && v[2].is_number()) {
        const auto channel = [&](size_t i) {
            return static_cast<uint8_t>(std::clamp(v[i].get<double>(), 0.0, 1.0) * 255.0 + 0.5);
        };
        return (static_cast<uint32_t>(channel(0)) << 16) |
               (static_cast<uint32_t>(channel(1)) << 8) | static_cast<uint32_t>(channel(2));
    }
    return std::nullopt;
}

std::optional<ams::ColorReading> read_gate_color(const nlohmann::json& v) {
    if (!v.is_string()) {
        return std::nullopt;
    }
    return ams::read_lane_color(v.get<std::string>());
}

/// Per-unit gate counts from `num_gates`: a "6,4" string (dissimilar
/// multi-unit), a plain integer (EMU, one unit) or an array ([8] or [6, 4]).
/// Empty when it names none.
std::vector<int> read_num_gates(const nlohmann::json& ng) {
    std::vector<int> counts;
    if (ng.is_string()) {
        const std::string text = ng.get<std::string>();
        for (std::string_view sv : tio::lines(text, ',')) {
            const std::string token(sv);
            const auto count = tio::parse_leading<int>(token);
            if (!count) {
                spdlog::warn("[AMS HappyHare] Ignoring invalid token in num_gates string");
            } else if (*count > 0) {
                counts.push_back(*count);
            } else {
                spdlog::warn("[AMS HappyHare] Ignoring non-positive gate count {} in "
                             "num_gates string",
                             *count);
            }
        }
    } else if (ng.is_number_integer()) {
        if (ng.get<int>() > 0) {
            counts.push_back(ng.get<int>());
        }
    } else if (ng.is_array()) {
        for (const auto& c : ng) {
            if (c.is_number_integer() && c.get<int>() > 0) {
                counts.push_back(c.get<int>());
            }
        }
    }
    return counts;
}

EncoderDelta read_encoder(const nlohmann::json& encoder) {
    EncoderDelta d;
    d.flow_rate = ams::read_field<int>(encoder, "flow_rate");
    d.desired_headroom = ams::read_field<float>(encoder, "desired_headroom");
    d.detection_length = ams::read_field<float>(encoder, "detection_length");
    d.headroom = ams::read_field<float>(encoder, "headroom");
    d.min_headroom = ams::read_field<float>(encoder, "min_headroom");
    return d;
}

FlowguardDelta read_flowguard(const nlohmann::json& fg) {
    FlowguardDelta d;
    d.enabled = ams::read_field<bool>(fg, "enabled");
    d.active = ams::read_field<bool>(fg, "active");
    d.trigger = ams::read_field<std::string>(fg, "trigger");
    d.level = ams::read_field<float>(fg, "level");
    d.max_clog = ams::read_field<float>(fg, "max_clog");
    d.max_tangle = ams::read_field<float>(fg, "max_tangle");
    d.reason = ams::read_field<std::string>(fg, "reason");
    d.encoder_mode = ams::read_field<int>(fg, "encoder_mode");
    d.buffer_data = json_util::has_member(fg, "level") || json_util::has_member(fg, "trigger") ||
                    json_util::has_member(fg, "max_clog");
    return d;
}

MmuSensorsDelta read_sensors(const nlohmann::json& sensors) {
    MmuSensorsDelta d;
    json_util::for_each_member(sensors, [&](const std::string& key, const nlohmann::json& value) {
        for (const std::string_view prefix : {"mmu_pre_gate_", "mmu_entry_"}) {
            if (key.rfind(prefix, 0) != 0) {
                continue;
            }
            const auto gate = tio::parse_leading<int>(key.substr(prefix.size()));
            if (gate && *gate >= 0) {
                d.pre_gate.emplace_back(*gate, value.is_boolean() && value.get<bool>());
            }
        }
    });
    // v4 publishes a disabled sensor as null, and its parameter guards treat
    // a disabled sensor as not fitted.
    auto fitted = [&sensors](const char* key) {
        const auto* it = json_util::find_member(sensors, key);
        return it != nullptr && !it->is_null();
    };
    d.has_toolhead_sensor = fitted("toolhead");
    d.has_extruder_sensor = fitted("extruder");
    if (const auto* pre_gate = json_util::find_member(sensors, "mmu_pre_gate")) {
        d.aggregate_pre_gate = pre_gate->is_boolean() && pre_gate->get<bool>();
    }
#if HELIX_HAS_PATH_SENSORS
    json_util::for_each_member(sensors, [&](const std::string& key, const nlohmann::json& value) {
        d.readings.emplace_back(key, value.is_boolean() ? std::optional<bool>(value.get<bool>())
                                                        : std::nullopt);
    });
#endif
    return d;
}

#if HELIX_HAS_PATH_SENSORS
std::optional<HomingDelta> read_homing(const nlohmann::json& homing) {
    HomingDelta d;
    if (!homing.is_object()) {
        return d; // null: no homing move runs
    }
    if (const auto* endstops = json_util::find_array(homing, "endstops")) {
        for (const auto& e : *endstops) {
            if (e.is_string()) {
                d.endstops.push_back(e.get<std::string>());
            }
        }
    }
    d.triggered = ams::read_field<bool>(homing, "triggered").value_or(true);
    return d;
}
#endif // HELIX_HAS_PATH_SENSORS

DryingObjectDelta read_drying_object(const nlohmann::json& drying) {
    DryingObjectDelta d;
    d.active = ams::read_field<bool>(drying, "active");
    d.current_temp_c = ams::read_field<float>(drying, "current_temp");
    d.target_temp_c = ams::read_field<float>(drying, "target_temp");
    d.remaining_min = ams::read_integer_field(drying, "remaining_min");
    d.duration_min = ams::read_integer_field(drying, "duration_min");
    d.fan_pct = ams::read_integer_field(drying, "fan_pct");
    return d;
}

/// Which v4 section holds a tunable.
enum class ParamScope { Machine, Unit, Toolhead };

struct ParamRow {
    std::string_view key;  ///< HelixScreen's name
    std::string_view v3;   ///< before 3.42
    std::string_view v342; ///< 3.42 to 3.x
    std::string_view v4;
    ParamScope scope;
    double since = 0; ///< the first v3 version accepting it, 0 for all
};

// Every tunable the backend reads from configfile or sends through
// MMU_TEST_CONFIG, checked against each release's MMU_TEST_CONFIG and config
// readers. v3 refuses a parameter that is not one of its own attributes
// (cmd_MMU_TEST_CONFIG illegal_params). v4 sources: mmu_machine_parameters.py
// (Machine), unit/mmu_unit_parameters.py and the selector parameter classes,
// which read [mmu_unit_parameters] too (Unit), unit/mmu_toolhead_wrapper.py
// (Toolhead).
constexpr ParamRow kParams[] = {
    {"form_tip_macro", "form_tip_macro", "form_tip_macro", "form_tip_macro", ParamScope::Machine},
    {"default_extruder_temp", "default_extruder_temp", "default_extruder_temp",
     "default_extruder_temp", ParamScope::Machine},
    {"extruder_load_speed", "extruder_load_speed", "extruder_load_speed", "extruder_load_speed",
     ParamScope::Machine},
    {"extruder_unload_speed", "extruder_unload_speed", "extruder_unload_speed",
     "extruder_unload_speed", ParamScope::Machine},
    {"gear_from_spool_speed", "gear_from_spool_speed", "gear_from_spool_speed", "gear_load_speed",
     ParamScope::Unit},
    {"gear_from_buffer_speed", "gear_from_buffer_speed", "gear_from_buffer_speed",
     "gear_from_filament_buffer_speed", ParamScope::Unit},
    {"gear_unload_speed", "gear_unload_speed", "gear_unload_speed", "gear_unload_speed",
     ParamScope::Unit, 3.10},
    {"selector_move_speed", "selector_move_speed", "selector_move_speed", "selector_move_speed",
     ParamScope::Unit},
    {"sync_to_extruder", "sync_to_extruder", "sync_to_extruder", "sync_to_extruder",
     ParamScope::Unit},
    // Endless spool groups built from the gate map's material and color. Happy
    // Hare development builds only; MMU_ENDLESS_SPOOL then ignores GROUPS=.
    {"endless_spool_auto_groups", "", "", "endless_spool_auto_groups", ParamScope::Machine},
#if HELIX_HAS_TOOL_MAP_EDITOR
    // The TTG map and endless-spool groups MMU_TTG_MAP RESET=1 and
    // MMU_ENDLESS_SPOOL RESET=1 restore. v3 names them as its config file does.
    {"default_ttg_map", "tool_to_gate_map", "tool_to_gate_map", "default_ttg_map",
     ParamScope::Machine},
    {"default_endless_spool_groups", "endless_spool_groups", "endless_spool_groups",
     "default_endless_spool_groups", ParamScope::Machine},
#endif // HELIX_HAS_TOOL_MAP_EDITOR
    {"heater_max_temp", "heater_max_temp", "heater_max_temp", "heater_max_temp", ParamScope::Unit},
    // The HUMIDITY= target MMU_HEATER applies when a start names none. v4 only.
    {"heater_default_dry_humidity", "", "", "heater_default_dry_humidity", ParamScope::Unit},
    // Whether a sync-feedback (or encoder) autotuned rotation distance is saved. v4 only;
    // MMU_SYNC_FEEDBACK AUTOTUNE= changes it until Klipper restarts.
    {"autotune_rotation_distance", "", "", "autotune_rotation_distance", ParamScope::Unit},
    // Clog detection mode, 0 off, 1 static (manual), 2 automatic, in every
    // version. In static mode the length is the calibrated clog length before
    // 3.42 and the encoder's maximum motion from 3.42 on.
    {"clog_detection", "enable_clog_detection", "flowguard_encoder_mode", "flowguard_encoder_mode",
     ParamScope::Unit},
    {"detection_length", "mmu_calibration_clog_length", "flowguard_encoder_max_motion",
     "flowguard_encoder_max_motion", ParamScope::Unit},
    {"toolhead_sensor_to_nozzle", "toolhead_sensor_to_nozzle", "toolhead_sensor_to_nozzle",
     "toolhead_sensor_to_nozzle", ParamScope::Toolhead},
    {"toolhead_extruder_to_nozzle", "toolhead_extruder_to_nozzle", "toolhead_extruder_to_nozzle",
     "toolhead_extruder_to_nozzle", ParamScope::Toolhead},
    {"toolhead_entry_to_extruder", "toolhead_entry_to_extruder", "toolhead_entry_to_extruder",
     "toolhead_entry_to_extruder", ParamScope::Toolhead},
    {"toolhead_ooze_reduction", "toolhead_ooze_reduction", "toolhead_ooze_reduction",
     "toolhead_ooze_reduction", ParamScope::Toolhead},
};

const ParamRow* find_param_row(std::string_view key) {
    for (const auto& row : kParams) {
        if (row.key == key) {
            return &row;
        }
    }
    return nullptr;
}

using json_util::find_member;

std::string read_string_member(const nlohmann::json& obj, const std::string& key) {
    return json_util::read_field<std::string>(obj, key).value_or(std::string{});
}

/// A Happy Hare config list (e.g. environment_sensors) as trimmed names.
/// Moonraker may return it as a JSON array or as a comma-separated string.
std::vector<std::string> read_config_list(const nlohmann::json* v) {
    std::vector<std::string> out;
    if (!v) {
        return out;
    }
    auto push = [&](std::string_view item) {
        const auto trimmed = tio::trim(item);
        if (!trimmed.empty()) {
            out.emplace_back(trimmed);
        }
    };
    if (v->is_array()) {
        for (const auto& e : *v) {
            if (e.is_string()) {
                push(e.get<std::string>());
            }
        }
    } else if (v->is_string()) {
        const std::string text = v->get<std::string>();
        for (std::string_view item : tio::lines(text, ',')) {
            push(item);
        }
    }
    return out;
}

MachineUnit read_machine_unit(const nlohmann::json& settings, const nlohmann::json& fields) {
    MachineUnit u;
    u.display_name = read_string_member(fields, "display_name");
    // Live unit_N fields say `vendor`; an old [mmu_machine] section says `mmu_vendor`.
    u.vendor = read_string_member(fields, "vendor");
    if (u.vendor.empty())
        u.vendor = read_string_member(fields, "mmu_vendor");
    u.selector_type = read_string_member(fields, "selector_type");
    if (const auto* first = find_member(fields, "first_gate")) {
        u.first_gate = ams::read_integer(*first).value_or(-1);
    }
    if (const auto* count = find_member(fields, "num_gates")) {
        u.num_gates = std::max(ams::read_integer(*count).value_or(0), 0);
    }
    u.filament_heater = read_string_member(fields, "filament_heater");
    u.environment_sensor = read_string_member(fields, "environment_sensor");
    u.filament_heaters = read_config_list(find_member(fields, "filament_heaters"));
    u.environment_sensors = read_config_list(find_member(fields, "environment_sensors"));
    if (const auto* v = find_member(fields, "has_bypass"); v && v->is_boolean()) {
        u.has_bypass = v->get<bool>();
    }
    if (const auto* v = find_member(fields, "filament_always_gripped"); v && v->is_boolean()) {
        u.filament_always_gripped = v->get<bool>();
    }
    if (const auto* v = find_member(fields, "filament_buffer"); v && v->is_boolean()) {
        u.filament_buffer = v->get<bool>();
    }
    // v4 names the unit's encoder on its own [mmu_unit <name>] section; Klipper
    // lowercases section names in configfile.settings, and nowhere else.
    u.name = read_string_member(fields, "name");
    const std::string name = tio::to_lower(u.name);
    const nlohmann::json* cfg = name.empty() ? nullptr : find_member(settings, "mmu_unit " + name);
    if (cfg) {
        u.has_encoder = !read_string_member(*cfg, "encoder").empty();
        const std::string buffer = tio::to_lower(read_string_member(*cfg, "buffer"));
        if (const auto* buf =
                buffer.empty() ? nullptr : find_member(settings, "mmu_buffer " + buffer)) {
            const std::string spring =
                tio::to_lower(read_string_member(*buf, "buffer_spring_state"));
            u.buffer_can_release = !read_string_member(*buf, "analog_pin").empty() &&
                                   !spring.empty() && spring != "none";
        }
    }
    const nlohmann::json* gear_turns = cfg ? find_member(*cfg, "gear_rotates_spool") : nullptr;
    if (gear_turns && gear_turns->is_boolean()) {
        u.gear_rotates_spool = gear_turns->get<bool>();
    } else if (const auto n = read_config_number(gear_turns)) {
        u.gear_rotates_spool = *n != 0.0F;
    } else {
        // mmu_unit.py's vendor profiles: VVD and QIDI default it on.
        const std::string vendor = tio::to_upper(u.vendor);
        u.gear_rotates_spool = vendor == "VVD" || vendor == "QIDI";
    }
    return u;
}

} // namespace

std::string other_unit_family(const nlohmann::json& settings) {
    struct Row {
        const char* section; ///< a config section that only this hardware's install defines
        const char* family;  ///< the vendor string Happy Hare gives the hardware
    };
    static constexpr Row kRows[] = {
        // Bunny Box (a QIDI Box run by Happy Hare): a red and a white LED per slot.
        {"led qidi_slot_0", "QIDI"},
    };
    if (!settings.is_object())
        return {};
    for (const Row& row : kRows) {
        if (json_util::has_member(settings, row.section))
            return row.family;
    }
    return {};
}

std::vector<MachineUnit> read_machine_units(const nlohmann::json& settings,
                                            const nlohmann::json& live_mmu_machine) {
    std::vector<MachineUnit> units;
    for (int u = 0;; ++u) {
        const auto* fields = find_member(live_mmu_machine, "unit_" + std::to_string(u));
        if (!fields || !fields->is_object()) {
            break;
        }
        units.push_back(read_machine_unit(settings, *fields));
    }
    if (units.empty()) {
        if (const auto* config = find_member(settings, "mmu_machine");
            config && config->is_object() && !config->empty()) {
            units.push_back(read_machine_unit(settings, *config));
        }
    }
    for (MachineUnit& unit : units) {
        if (tio::to_upper(unit.vendor) == "OTHER")
            unit.family = other_unit_family(settings);
    }
    return units;
}

std::string save_variables_unit_prefix(const MachineUnit& unit) {
    return unit.name.empty() ? std::string("mmu_") : "mmu_" + tio::to_lower(unit.name) + "_";
}

std::vector<float> read_bowden_lengths(const nlohmann::json& variables,
                                       const std::vector<MachineUnit>& units) {
    const auto lengths_of = [&](const std::string& key) {
        std::vector<float> out;
        if (const auto* list = find_member(variables, key); list && list->is_array()) {
            for (const auto& v : *list) {
                const auto mm = read_config_number(&v);
                out.push_back(mm && *mm >= 0.0F ? *mm : -1.0F);
            }
        }
        return out;
    };
    std::vector<float> out;
    for (const MachineUnit& unit : units) {
        if (unit.name.empty() || unit.first_gate < 0) {
            continue;
        }
        const std::vector<float> own =
            lengths_of(save_variables_unit_prefix(unit) + "bowden_lengths");
        for (size_t g = 0; g < own.size() && static_cast<int>(g) < unit.num_gates; ++g) {
            const size_t global = static_cast<size_t>(unit.first_gate) + g;
            if (out.size() <= global) {
                out.resize(global + 1, -1.0F);
            }
            out[global] = own[g];
        }
    }
    return out.empty() ? lengths_of("mmu_calibration_bowden_lengths") : out;
}

bool unit_supports(const MachineUnit& unit, UnitFeature feature, bool v4) {
    const std::string& sel = unit.selector_type;
    const bool type_b = sel == "VirtualSelector";
    if (!v4) {
        switch (feature) {
        case UnitFeature::Servo:
        case UnitFeature::SelectorSpeed:
        case UnitFeature::Encoder:
            return !type_b;
        case UnitFeature::SyncToExtruder:
        case UnitFeature::FilamentBuffer:
            return true;
        }
        return true;
    }
    switch (feature) {
    case UnitFeature::Servo:
        // MMU_SERVO is registered by LinearServoSelector and its multi-gear subclass.
        return sel.empty() || sel == "LinearServoSelector" || sel == "LinearMultiGearServoSelector";
    case UnitFeature::SelectorSpeed:
        // selector_move_speed is a parameter of the linear, rotary and indexed selectors.
        return sel.empty() || sel.rfind("Linear", 0) == 0 || sel == "RotarySelector" ||
               sel == "IndexedSelector";
    case UnitFeature::Encoder:
        return unit.has_encoder.value_or(!type_b);
    case UnitFeature::SyncToExtruder:
        return !unit.filament_always_gripped;
    case UnitFeature::FilamentBuffer:
        return unit.filament_buffer.value_or(true);
    }
    return true;
}

UnitObjects collect_unit_objects(const std::vector<MachineUnit>& units, UnitObjectKind kind) {
    const bool heater = kind == UnitObjectKind::Heater;
    auto scalar = [heater](const MachineUnit& u) -> const std::string& {
        return heater ? u.filament_heater : u.environment_sensor;
    };
    auto list = [heater](const MachineUnit& u) -> const std::vector<std::string>& {
        return heater ? u.filament_heaters : u.environment_sensors;
    };

    UnitObjects out;
    // A unit's list laid over its own gates: one entry per gate once the unit
    // publishes num_gates, so a short or long list cannot shift a later unit's gates.
    auto slice = [&list](const MachineUnit& u) {
        std::vector<std::string> gates = list(u);
        if (u.num_gates > 0) {
            gates.resize(static_cast<size_t>(u.num_gates));
        }
        return gates;
    };
    for (const auto& u : units) {
        std::vector<std::string> gates =
            list(u).empty()
                ? std::vector<std::string>(static_cast<size_t>(std::max(u.num_gates, 0)))
                : slice(u);
        // An object named on several gates is one box around them, not each gate's own.
        std::vector<std::string> own = gates;
        for (std::string& name : own) {
            if (!name.empty() && std::count(gates.begin(), gates.end(), name) > 1) {
                name.clear();
            }
        }
        out.own_per_gate.insert(out.own_per_gate.end(), own.begin(), own.end());
    }
    if (units.size() == 1) {
        out.shared = scalar(units[0]);
        out.per_gate = list(units[0]);
        return out;
    }
    const bool one_shared =
        !units.empty() && std::all_of(units.begin(), units.end(), [&](const MachineUnit& u) {
            return list(u).empty() && scalar(u) == scalar(units[0]);
        });
    if (one_shared) {
        out.shared = scalar(units[0]);
        return out;
    }
    bool any = false;
    for (const auto& u : units) {
        if (!list(u).empty()) {
            const std::vector<std::string> gates = slice(u);
            out.per_gate.insert(out.per_gate.end(), gates.begin(), gates.end());
        } else {
            out.per_gate.insert(out.per_gate.end(), static_cast<size_t>(u.num_gates), scalar(u));
        }
        any = any || !scalar(u).empty() || !list(u).empty();
    }
    if (!any) {
        out.per_gate.clear();
    }
    return out;
}

MachineLayout read_machine_layout(const nlohmann::json& settings,
                                  const nlohmann::json& live_mmu_machine) {
    MachineLayout layout;
    static const nlohmann::json empty = nlohmann::json::object();
    const auto* config_machine = find_member(settings, "mmu_machine");
    const nlohmann::json& config_mm = config_machine ? *config_machine : empty;

    layout.version = read_string_member(live_mmu_machine, "happy_hare_version");
    if (layout.version.empty()) {
        layout.version = read_string_member(config_mm, "happy_hare_version");
    }
    if (layout.version.empty()) {
        // v3 keeps its version on [mmu], as a number such as 3.42.
        if (const auto* mmu = find_member(settings, "mmu")) {
            if (const auto* v = find_member(*mmu, "happy_hare_version"); v && v->is_number()) {
                char text[32];
                std::snprintf(text, sizeof(text), "%g", v->get<double>());
                layout.version = text;
            } else if (v && v->is_string()) {
                layout.version = v->get<std::string>();
            }
        }
    }
    layout.version_number = tio::parse_leading<double>(layout.version).value_or(0.0);
    layout.v4 = layout.version_number >= 4;
    if (!layout.v4) {
        return layout;
    }

    if (const auto* units = find_member(live_mmu_machine, "num_units")) {
        if (const auto n = ams::read_integer(*units)) {
            layout.num_units = std::max(*n, 1);
        }
    }
    for (const auto& unit : read_machine_units(settings, live_mmu_machine)) {
        if (unit.has_bypass) {
            layout.has_bypass = layout.has_bypass.value_or(false) || *unit.has_bypass;
        }
    }

    // Klipper lowercases section names in configfile.settings; unit and
    // toolhead names keep the case they were configured with.
    std::string unit;
    if (const auto* unit0 = find_member(live_mmu_machine, "unit_0")) {
        unit = read_string_member(*unit0, "name");
    }
    if (unit.empty()) {
        if (const auto* units = find_member(config_mm, "units");
            units && units->is_array() && !units->empty() && (*units)[0].is_string()) {
            unit = (*units)[0].get<std::string>();
        }
    }
    unit = tio::to_lower(unit);
    if (!unit.empty()) {
        layout.unit_params_section = "mmu_unit_parameters " + unit;
        std::string toolhead;
        if (const auto* unit_cfg = find_member(settings, "mmu_unit " + unit)) {
            toolhead = read_string_member(*unit_cfg, "toolhead");
        }
        layout.toolhead_section =
            "mmu_toolhead " + tio::to_lower(toolhead.empty() ? "default" : toolhead);
    }
    return layout;
}

std::string_view param_name(std::string_view key, const MachineLayout& layout) {
    const ParamRow* row = find_param_row(key);
    if (!row) {
        return key;
    }
    if (layout.v4) {
        return row->v4;
    }
    // An unknown version is not refused anything.
    if (layout.version_number > 0 && layout.version_number < row->since) {
        return {};
    }
    return layout.version_number >= 3.42 ? row->v342 : row->v3;
}

bool param_is_per_unit(std::string_view key) {
    const ParamRow* row = find_param_row(key);
    return row && row->scope != ParamScope::Machine;
}

const nlohmann::json* find_config_param(const nlohmann::json& settings, const MachineLayout& layout,
                                        std::string_view key) {
    const std::string name(param_name(key, layout));
    if (name.empty()) {
        return nullptr;
    }
    if (!layout.v4) {
        const auto* mmu = find_member(settings, "mmu");
        return mmu ? find_member(*mmu, name) : nullptr;
    }
    const ParamRow* row = find_param_row(key);
    if (!row) {
        return nullptr;
    }
    std::string section;
    switch (row->scope) {
    case ParamScope::Machine:
        section = "mmu_parameters";
        break;
    case ParamScope::Unit:
        section = layout.unit_params_section;
        break;
    case ParamScope::Toolhead:
        section = layout.toolhead_section;
        break;
    }
    const auto* params = find_member(settings, section);
    return params ? find_member(*params, name) : nullptr;
}

std::optional<float> read_config_number(const nlohmann::json* v) {
    if (!v) {
        return std::nullopt;
    }
    if (v->is_number()) {
        return v->get<float>();
    }
    if (v->is_string()) {
        return tio::parse_leading<float>(v->get<std::string>());
    }
    return std::nullopt;
}

#if HELIX_HAS_TOOL_MAP_EDITOR
std::vector<int> read_config_int_list(const nlohmann::json* v) {
    std::vector<int> out;
    if (!v) {
        return out;
    }
    if (v->is_array()) {
        for (const auto& item : *v) {
            const auto n = read_config_number(&item);
            if (!n) {
                return {};
            }
            out.push_back(static_cast<int>(*n));
        }
        return out;
    }
    if (!v->is_string()) {
        return out;
    }
    const std::string text = v->get<std::string>();
    size_t start = 0;
    while (start <= text.size()) {
        const size_t comma = std::min(text.find(',', start), text.size());
        const std::string item = text.substr(start, comma - start);
        if (item.find_first_not_of(" \t\n") != std::string::npos) {
            const auto n = tio::parse_leading<int>(item);
            if (!n) {
                return {};
            }
            out.push_back(*n);
        }
        start = comma + 1;
    }
    return out;
}
#endif // HELIX_HAS_TOOL_MAP_EDITOR

#if HELIX_HAS_PATH_SENSORS
std::optional<PathSensorName> classify_sensor_name(std::string_view name) {
    PathSensorName out;
    if (const auto colon = name.find(':'); colon != std::string_view::npos) {
        out.prefix = std::string(name.substr(0, colon));
        name.remove_prefix(colon + 1);
    }
    struct Base {
        std::string_view name;
        PathSensorPlace place;
        bool per_gate;
    };
    // v4 names first; v3's mmu_pre_gate / mmu_gear / mmu_gate are the same sensors.
    static constexpr Base kBases[] = {
        {"mmu_entry", PathSensorPlace::LaneEntry, true},
        {"mmu_pre_gate", PathSensorPlace::LaneEntry, true},
        {"mmu_exit", PathSensorPlace::LaneExit, true},
        {"mmu_gear", PathSensorPlace::LaneExit, true},
        {"mmu_shared_exit", PathSensorPlace::HubOutput, false},
        {"mmu_gate", PathSensorPlace::HubOutput, false},
        {"extruder", PathSensorPlace::ExtruderEntry, false},
        {"toolhead", PathSensorPlace::Toolhead, false},
    };
    for (const Base& base : kBases) {
        if (name == base.name) {
            out.place = base.place;
            return out;
        }
        if (!base.per_gate || name.size() <= base.name.size() + 1 ||
            name.substr(0, base.name.size()) != base.name || name[base.name.size()] != '_') {
            continue;
        }
        const std::string_view suffix = name.substr(base.name.size() + 1);
        if (!std::all_of(suffix.begin(), suffix.end(),
                         [](char c) { return c >= '0' && c <= '9'; })) {
            continue;
        }
        const auto gate = tio::parse_leading<int>(std::string(suffix));
        if (!gate || *gate < 0) {
            return std::nullopt;
        }
        out.place = base.place;
        out.gate = *gate;
        return out;
    }
    return std::nullopt;
}

std::vector<SensorObjectReading> parse_path_sensor_objects(const nlohmann::json& params) {
    std::vector<SensorObjectReading> readings;
    if (!params.is_object()) {
        return readings;
    }
    constexpr std::string_view prefix = "filament_switch_sensor ";
    json_util::for_each_member(params, [&](const std::string& key, const nlohmann::json& value) {
        if (key.rfind(prefix, 0) != 0 || !value.is_object()) {
            return;
        }
        const std::string name = key.substr(prefix.size());
        if (!classify_sensor_name(name)) {
            return;
        }
        SensorObjectReading r;
        r.name = name;
        r.detected = ams::read_field<bool>(value, "filament_detected");
        r.enabled = ams::read_field<bool>(value, "enabled");
        if (r.detected || r.enabled) {
            readings.push_back(std::move(r));
        }
    });
    return readings;
}
#endif // HELIX_HAS_PATH_SENSORS

std::vector<EntrySensorReading> parse_entry_sensor_objects(const nlohmann::json& params) {
    std::vector<EntrySensorReading> readings;
    if (!params.is_object()) {
        return readings;
    }
    constexpr std::string_view prefix = "filament_switch_sensor mmu_entry_";
    json_util::for_each_member(params, [&](const std::string& key, const nlohmann::json& value) {
        if (key.rfind(prefix, 0) != 0 || !value.is_object()) {
            return;
        }
        const auto gate = tio::parse_leading<int>(key.substr(prefix.size()));
        if (!gate || *gate < 0) {
            return;
        }
        EntrySensorReading r;
        r.gate = *gate;
        r.detected = ams::read_field<bool>(value, "filament_detected");
        r.enabled = ams::read_field<bool>(value, "enabled");
        if (r.detected || r.enabled) {
            readings.push_back(r);
        }
    });
    return readings;
}

MmuCoreDelta parse_core(const nlohmann::json& mmu) {
    MmuCoreDelta d;
    d.gate = ams::read_integer_field(mmu, "gate");
    d.tool = ams::read_integer_field(mmu, "tool");
    if (const auto filament = ams::read_field<std::string>(mmu, "filament")) {
        d.filament_loaded = (*filament == "Loaded");
    }
    d.reason_for_pause = ams::read_field<std::string>(mmu, "reason_for_pause");
    d.pause_hint = ams::read_field<std::string>(mmu, "pause_hint");
    d.action = ams::read_field<std::string>(mmu, "action");
    d.filament_pos = ams::read_integer_field(mmu, "filament_pos");
    if (const auto progress = ams::read_integer_field(mmu, "bowden_progress")) {
        d.bowden_progress = std::clamp(*progress, -1, 100);
    }
    d.has_bypass = ams::read_field<bool>(mmu, "has_bypass");
    d.enabled = ams::read_field<bool>(mmu, "enabled");
    d.is_homed = ams::read_field<bool>(mmu, "is_homed");
    d.next_tool = ams::read_integer_field(mmu, "next_tool");
    if (const auto state = ams::read_field<std::string>(mmu, "print_state")) {
        d.in_print = *state == "started" || *state == "printing" || *state == "pause_locked" ||
                     *state == "paused";
    }
    return d;
}

MmuTopologyDelta parse_topology(const nlohmann::json& mmu) {
    MmuTopologyDelta d;
    if (const auto units = ams::read_integer_field(mmu, "num_units")) {
        d.num_units = std::max(*units, 1);
    }

    std::vector<int> counts;
    if (const auto* num_gates = json_util::find_member(mmu, "num_gates")) {
        counts = read_num_gates(*num_gates);
    }
    // An explicit unit_gate_counts array wins over num_gates.
    if (const auto unit_counts = ams::read_array<int>(mmu, "unit_gate_counts", ams::read_integer)) {
        std::vector<int> explicit_counts;
        for (const auto& c : *unit_counts) {
            if (c) {
                explicit_counts.push_back(*c);
            }
        }
        if (!explicit_counts.empty()) {
            counts = std::move(explicit_counts);
        }
    }
    if (!counts.empty()) {
        d.gate_counts = std::move(counts);
    }

    d.active_unit = ams::read_integer_field(mmu, "unit");

    if (const auto ttg = ams::read_array<int>(mmu, "ttg_map", ams::read_integer)) {
        std::vector<int> map;
        map.reserve(ttg->size());
        for (const auto& mapping : *ttg) {
            if (mapping) {
                map.push_back(*mapping);
            }
        }
        d.ttg_map = std::move(map);
    }
    return d;
}

GateIdentityDelta parse_gate_identity(const nlohmann::json& mmu) {
    GateIdentityDelta d;
    d.gate_status = ams::read_array<int>(mmu, "gate_status", ams::read_integer);
    d.color_rgb = ams::read_array<uint32_t>(mmu, "gate_color_rgb", read_gate_rgb);
    d.color = ams::read_array<ams::ColorReading>(mmu, "gate_color", read_gate_color);
    d.material = ams::read_array<std::string>(mmu, "gate_material");
    d.vendor = ams::read_array<std::string>(mmu, "gate_vendor");
    d.spool_id = ams::read_array<int>(mmu, "gate_spool_id", ams::read_integer);
    d.temperature = ams::read_array<int>(mmu, "gate_temperature", read_number_as_int);
    d.name = ams::read_array<std::string>(mmu, "gate_name");
    d.filament_name = ams::read_array<std::string>(mmu, "gate_filament_name");
    d.endless_spool_group = ams::read_array<int>(mmu, "endless_spool_groups", ams::read_integer);
    d.remaining_weight = ams::read_array<int>(mmu, "gate_remaining_weight", read_number_as_int);
    d.initial_weight = ams::read_array<int>(mmu, "gate_initial_weight", read_number_as_int);
    d.td = ams::read_array<float>(mmu, "gate_td");
    d.td1_color = ams::read_array<ams::ColorReading>(mmu, "gate_td1_color", read_gate_color);
    return d;
}

MmuTelemetryDelta parse_telemetry(const nlohmann::json& mmu) {
    MmuTelemetryDelta d;
    d.espooler_active = ams::read_field<std::string>(mmu, "espooler_active");
    if (auto* it = helix::json_util::find_array(mmu, "espooler")) {
        std::vector<std::string> ops;
        ops.reserve(it->size());
        for (const auto& op : *it) {
            ops.push_back(op.is_string() ? op.get<std::string>() : std::string{});
        }
        d.espooler = std::move(ops);
    }
    d.sync_feedback_state = ams::read_field<std::string>(mmu, "sync_feedback_state");
    d.sync_feedback_bias = ams::read_field<float>(mmu, "sync_feedback_bias_modelled");
    d.sync_feedback_bias_raw = ams::read_field<float>(mmu, "sync_feedback_bias_raw");
    d.sync_feedback_enabled = ams::read_field<bool>(mmu, "sync_feedback_enabled");
    if (auto* it = helix::json_util::find_array(mmu, "fans")) {
        std::vector<MmuFanUnit> fans;
        for (const auto& entry : *it) {
            if (!entry.is_object()) {
                continue;
            }
            MmuFanUnit fan;
            fan.unit = read_string_member(entry, "unit");
            fan.first_gate = ams::read_integer_field(entry, "first_gate").value_or(-1);
            fan.enabled = ams::read_field<bool>(entry, "enabled").value_or(false);
            if (const auto* modes = find_member(entry, "modes"); modes && modes->is_array()) {
                for (const auto& mode : *modes) {
                    fan.modes.push_back(ams::read_integer(mode));
                }
            }
            if (!fan.unit.empty()) {
                fans.push_back(std::move(fan));
            }
        }
        d.fans = std::move(fans);
    }
    d.sync_drive = ams::read_field<bool>(mmu, "sync_drive");
    d.clog_detection_enabled = ams::read_integer_field(mmu, "clog_detection_enabled");

    if (const auto* encoder = json_util::find_object(mmu, "encoder")) {
        d.encoder = read_encoder(*encoder);
    }
    if (const auto* flowguard = json_util::find_object(mmu, "flowguard")) {
        d.flowguard = read_flowguard(*flowguard);
    }
    if (auto* it = helix::json_util::find_object(mmu, "tangle_prevention")) {
        TanglePreventionDelta tp;
        tp.enabled = ams::read_field<bool>(*it, "enabled");
        tp.active = ams::read_field<bool>(*it, "active");
        tp.boosted = ams::read_field<bool>(*it, "boosted");
        tp.threshold = ams::read_field<float>(*it, "threshold");
        tp.release = ams::read_field<float>(*it, "release");
        d.tangle_prevention = tp;
    }
    if (const auto* unit0 = json_util::find_path(mmu, "leds", "unit0");
        unit0 && unit0->is_object()) {
        d.led_exit_effect = ams::read_field<std::string>(*unit0, "exit_effect");
    }

    d.sync_feedback_flow_rate = ams::read_field<float>(mmu, "sync_feedback_flow_rate");
    d.toolchange_purge_volume = ams::read_field<float>(mmu, "toolchange_purge_volume");

    // The count of completed tool changes (1 = first swap done) as a 0-based
    // index.
    if (const auto count = ams::read_integer_field(mmu, "num_toolchanges")) {
        d.current_toolchange = (*count > 0) ? (*count - 1) : -1;
    }
    if (const auto* tool_map = json_util::find_object(mmu, "slicer_tool_map")) {
        d.number_of_toolchanges =
            ams::read_integer_field(*tool_map, "total_toolchanges").value_or(0);
    }

    if (const auto mode = ams::read_field<std::string>(mmu, "spoolman_support")) {
        d.spoolman_mode = spoolman_mode_from_string(*mode);
    }
    d.pending_spool_id = ams::read_integer_field(mmu, "pending_spool_id");
    d.pending_spool_id_timeout = ams::read_field<double>(mmu, "pending_spool_id_timeout");

    auto is_null = [&mmu](const char* key) {
        const auto* it = json_util::find_member(mmu, key);
        return it != nullptr && it->is_null();
    };
    d.sync_feedback_bias_null = is_null("sync_feedback_bias_modelled");
    d.sync_feedback_bias_raw_null = is_null("sync_feedback_bias_raw");
    d.sync_feedback_enabled_null = is_null("sync_feedback_enabled");
    d.flowguard_null = is_null("flowguard");
    d.encoder_null = is_null("encoder");
    d.pending_spool_id_timeout_null = is_null("pending_spool_id_timeout");
    d.v4_marker = json_util::has_member(mmu, "tangle_prevention");
    return d;
}

MmuStatusDelta parse_mmu_status(const nlohmann::json& mmu) {
    MmuStatusDelta d;
    d.core = parse_core(mmu);
    d.topology = parse_topology(mmu);
    d.identity = parse_gate_identity(mmu);
    d.telemetry = parse_telemetry(mmu);

    if (const auto* sensors = json_util::find_object(mmu, "sensors")) {
        d.sensors = read_sensors(*sensors);
    }
#if HELIX_HAS_PATH_SENSORS
    if (const auto* homing = json_util::find_member(mmu, "homing")) {
        d.homing = read_homing(*homing);
    }
#endif

#if HELIX_HAS_PAUSE_COUNTDOWN
    for (auto [key, field] : {std::pair{"hotend_off_time", &MmuStatusDelta::hotend_off_time},
                              std::pair{"idle_timeout_time", &MmuStatusDelta::idle_timeout_time}}) {
        if (const auto* v = json_util::find_member(mmu, key)) {
            d.*field = v->is_number() ? std::optional<double>(v->get<double>()) : std::nullopt;
        }
    }
#endif

    if (auto* it = helix::json_util::find_array(mmu, "drying")) {
        std::vector<std::optional<DryingCycle>> cycles;
        cycles.reserve(it->size());
        for (const auto& entry : *it) {
            if (!entry.is_object()) {
                cycles.emplace_back();
                continue;
            }
            DryingCycle cycle;
            cycle.temp_c = ams::read_field<float>(entry, "temp");
            cycle.time_min = ams::read_integer_field(entry, "time");
            cycle.humidity_target = ams::read_field<float>(entry, "humidity_target");
            cycle.start_time = ams::read_field<double>(entry, "start_time");
            cycle.end_time = ams::read_field<double>(entry, "end_time");
            cycles.emplace_back(cycle);
        }
        d.drying_cycles = std::move(cycles);
    }

    if (const auto* drying_state = json_util::find_member(mmu, "drying_state")) {
        const auto& drying = *drying_state;
        if (drying.is_object()) {
            DryingDelta dd;
            dd.object = read_drying_object(drying);
            d.drying = std::move(dd);
        } else if (drying.is_array()) {
            // One state per gate: "active"/"queued" heat, anything else is off. A
            // non-string keeps its place as an empty string so the vector stays
            // indexable by gate number.
            DryingDelta dd;
            std::vector<std::string> states;
            states.reserve(drying.size());
            for (const auto& entry : drying) {
                states.push_back(entry.is_string() ? entry.get<std::string>() : std::string{});
            }
            dd.per_gate = std::move(states);
            d.drying = std::move(dd);
        }
    }

    // Happy Hare publishes the endless-spool ENABLE bit under two keys, both
    // tagged DEPRECATED in mmu.py's get_status() with no replacement shipped:
    // read the newer spelling and fall back to the older one.
    for (const char* key : {"endless_spool_enabled", "endless_spool"}) {
        if (const auto* v = json_util::find_member(mmu, key); v && !v->is_null()) {
            d.endless_spool_enabled = json_util::safe_bool(mmu, key, false);
            break;
        }
    }
    return d;
}

/// Happy Hare's espooler word ("rewind", "assist", "" for idle) as an action.
SpoolMotorAction spool_motor_action(const std::string& state) {
    if (state.empty()) {
        return SpoolMotorAction::None;
    }
    if (state == "rewind") {
        return SpoolMotorAction::Rewinding;
    }
    if (state == "assist") {
        return SpoolMotorAction::Assisting;
    }
    return SpoolMotorAction::Other;
}

/// Happy Hare's sync_feedback_state as the system buffer's shape: nullopt
/// when sync feedback is absent or "disabled"; "compressed" is compressed,
/// "tension" is expanded, anything else ("neutral") has no direction.
std::optional<BufferMotion> sync_feedback_motion(const std::string& state) {
    if (state.empty() || state == "disabled") {
        return std::nullopt;
    }
    if (state == "compressed") {
        return BufferMotion::Compressed;
    }
    if (state == "tension") {
        return BufferMotion::Expanded;
    }
    return BufferMotion::Unknown;
}

BufferFeedback sync_feedback_control(const std::string& state) {
    // extras/mmu/unit/mmu_sync_feedback.py#get_sync_feedback_string
    if (state == "compressed") {
        return BufferFeedback::Compressed;
    }
    if (state == "tension") {
        return BufferFeedback::Expanded;
    }
    if (state == "neutral") {
        return BufferFeedback::Neutral;
    }
    if (state == "inactive") {
        return BufferFeedback::Inactive;
    }
    if (state == "disabled") {
        return BufferFeedback::Off;
    }
    return BufferFeedback::None;
}

namespace {

// MMU_HEATER's report and the drying manager's end-of-cycle lines, word for word as
// Happy Hare 3 (extras/mmu/mmu_environment_manager.py) and 4 (extras/mmu/commands/
// mmu_heater.py, extras/mmu/unit/mmu_environment_manager.py) print them. A line that
// does not match exactly leaves its field unknown.

constexpr std::string_view kReportStarted = "MMU filament drying cycle started:";
constexpr std::string_view kReportStatus = "MMU is in filament drying cycle:";

/// The most hours a report is believed for: ten years of drying.
constexpr int kMaxReportHours = 24 * 365 * 10;

/// Minutes from Happy Hare's _format_minutes(): "N hour(s)", "N minute(s)" (1 to 59, the
/// remainder beside the hours), both in that order, or "<1 minute". Any other wording, or
/// more hours than any cycle runs, is nullopt.
std::optional<int> parse_report_minutes(std::string_view text) {
    text = tio::trim(text);
    if (text == "<1 minute") {
        return 0;
    }
    const auto words = tio::split_ws(text);
    if (words.empty() || words.size() % 2 != 0 || words.size() > 4) {
        return std::nullopt;
    }
    int total = 0;
    bool saw_minutes = false;
    for (size_t i = 0; i < words.size(); i += 2) {
        const auto n = tio::parse_int<int>(words[i]);
        if (!n || *n <= 0) {
            return std::nullopt;
        }
        const std::string_view unit = words[i + 1];
        const bool hours = unit == (*n == 1 ? "hour" : "hours");
        const bool minutes = unit == (*n == 1 ? "minute" : "minutes");
        if (hours && i == 0 && *n <= kMaxReportHours) {
            total += *n * 60;
        } else if (minutes && !saw_minutes && *n < 60) {
            total += *n;
            saw_minutes = true;
        } else {
            return std::nullopt;
        }
    }
    return total;
}

/// The text after @p prefix when @p line starts with it.
std::optional<std::string_view> after_prefix(std::string_view line, std::string_view prefix) {
    if (line.substr(0, prefix.size()) != prefix) {
        return std::nullopt;
    }
    return line.substr(prefix.size());
}

/// The number @p text opens with, when @p unit follows it directly ("35.0°C", "15.0%").
std::optional<float> number_with_unit(std::string_view text, std::string_view unit) {
    const auto value = tio::scan_number<float>(text);
    if (!value || text.substr(0, unit.size()) != unit) {
        return std::nullopt;
    }
    return value;
}

/// The number with @p unit that follows @p marker in @p line.
std::optional<float> number_after(std::string_view line, std::string_view marker,
                                  std::string_view unit) {
    const size_t at = line.find(marker);
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    return number_with_unit(line.substr(at + marker.size()), unit);
}

/// One "Gate N: ..." line of a report on per-gate heaters.
struct GateLine {
    bool drying = false; ///< active: neither queued nor finished
    bool queued = false;
    std::optional<float> target_c;
    std::optional<int> remaining_min;
};

std::optional<GateLine> parse_gate_line(std::string_view line) {
    auto rest = after_prefix(line, "Gate ");
    if (!rest) {
        return std::nullopt;
    }
    const size_t colon = rest->find(": ");
    if (colon == std::string_view::npos || !tio::parse_int<int>(rest->substr(0, colon))) {
        return std::nullopt;
    }
    const std::string_view body = rest->substr(colon + 2);
    GateLine g;
    if (const auto queued = after_prefix(body, "(queued waiting for heater slot, target ")) {
        g.queued = true;
        g.target_c = number_with_unit(*queued, "\xC2\xB0"
                                               "C)");
        return g;
    }
    if (body.substr(0, 1) == "(") {
        return g; // "(complete, ...)" / "(cancelled ...)": this gate is done
    }
    // "Drying PLA 41.0°C (target 50.0°C), humidity 30.0%, 2 hours remaining", each part
    // present only when Happy Hare has it.
    g.drying = true;
    g.target_c = number_after(body, "(target ",
                              "\xC2\xB0"
                              "C)");
    constexpr std::string_view kRemaining = " remaining";
    if (body.size() > kRemaining.size() &&
        body.substr(body.size() - kRemaining.size()) == kRemaining) {
        const std::string_view head = body.substr(0, body.size() - kRemaining.size());
        const size_t comma = head.rfind(", ");
        g.remaining_min =
            parse_report_minutes(comma == std::string_view::npos ? head : head.substr(comma + 2));
    }
    return g;
}

/// A line of @p text with Klipper's "// " taken off.
template <typename Fn> void for_each_report_line(std::string_view text, Fn&& fn) {
    for (std::string_view raw : tio::lines(text)) {
        fn(tio::trim(strip_respond_info_prefix(tio::trim(raw))));
    }
}

} // namespace

std::optional<DryingReport> parse_drying_report(std::string_view text) {
    std::optional<DryingReport> report;
    // Per-gate heaters: the cycle's end is its last gate's, and its temperature its
    // hottest gate's. One gate whose value is missing makes the whole value unknown.
    bool gate_lines = false;
    bool end_unknown = false;
    bool temp_unknown = false;
    std::optional<int> latest_end;
    std::optional<float> hottest;
    for_each_report_line(text, [&](std::string_view line) {
        if (line == kReportStarted || line == kReportStatus) {
            report.emplace();
            return;
        }
        if (!report) {
            return;
        }
        if (const auto gates = after_prefix(line, "Drying filaments in gates: ")) {
            std::vector<int> parsed;
            for (std::string_view g : tio::lines(*gates, ',')) {
                const auto gate = tio::parse_int<int>(g);
                if (!gate) {
                    return; // an unreadable list names no gates
                }
                parsed.push_back(*gate);
            }
            report->gates = std::move(parsed);
        } else if (const auto cycle = after_prefix(line, "Cycle time: ")) {
            // "5 hours (remaining: 4 hours 59 minutes)"
            const size_t open = cycle->find(" (remaining: ");
            if (open != std::string_view::npos && cycle->back() == ')') {
                report->time_min = parse_report_minutes(cycle->substr(0, open));
                report->remaining_min =
                    parse_report_minutes(cycle->substr(open + 13, cycle->size() - open - 14));
            }
        } else if (const auto humidity = after_prefix(line, "Target humidity: ")) {
            report->humidity_target = number_with_unit(*humidity, "%");
        } else if (const auto temp = after_prefix(line, "Drying temp: ")) {
            report->temp_c = number_with_unit(*temp, "\xC2\xB0"
                                                     "C");
        } else if (after_prefix(line, "Per-gate dryer mode (")) {
            // Happy Hare 3 spells it "Humidty".
            for (const std::string_view marker : {"). Humidity target ", "). Humidty target "}) {
                if (const auto v = number_after(line, marker, "%")) {
                    report->humidity_target = v;
                }
            }
        } else if (const auto gate = parse_gate_line(line)) {
            gate_lines = true;
            if (gate->queued || gate->drying) {
                if (gate->target_c) {
                    hottest = std::max(hottest.value_or(*gate->target_c), *gate->target_c);
                } else {
                    temp_unknown = true;
                }
            }
            // A queued gate has not started, so the cycle's end is not known yet.
            if (gate->queued || (gate->drying && !gate->remaining_min)) {
                end_unknown = true;
            } else if (gate->drying) {
                latest_end =
                    std::max(latest_end.value_or(*gate->remaining_min), *gate->remaining_min);
            }
        }
    });
    if (report && gate_lines) {
        report->remaining_min = end_unknown ? std::nullopt : latest_end;
        report->temp_c = temp_unknown ? std::nullopt : hottest;
    }
    return report;
}

bool parse_drying_cycle_ended(std::string_view text) {
    bool ended = false;
    for_each_report_line(text, [&ended](std::string_view line) {
        ended = ended || line == "Filament drying stopped" || line == "Cancelled drying cycle" ||
                line == "Drying cycle complete (all gates)" ||
                line == "Drying cycle stopped (all selected gates cancelled)" ||
                after_prefix(line, "Drying cycle complete. Final humidity: ") ||
                after_prefix(line, "Drying cycle terminated because humidity goal ");
    });
    return ended;
}

} // namespace helix::happy_hare
