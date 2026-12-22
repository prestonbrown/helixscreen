// SPDX-License-Identifier: GPL-3.0-or-later

#include "setting_rules.h"

#include "core/text_io.h"
#include "pa_tuning.h"
#include "rotation_distance.h"

#include <spdlog/fmt/fmt.h>

namespace helix::settings_apply::rules {

using system::ConfigEdit;

namespace {

bool is_shaper_key(const std::string& key) {
    return key == "shaper_type_x" || key == "shaper_type_y" || key == "shaper_freq_x" ||
           key == "shaper_freq_y";
}

} // namespace

SettingChange pressure_advance(const std::string& extruder, float k) {
    const float clamped = pa::clamp_k(k);
    const std::string value = pa::format_k(clamped);
    SettingChange change;
    change.section = extruder;
    change.edits = {{ConfigEdit::Type::ADD_KEY, "pressure_advance", value}};
    change.expected = {{extruder, "pressure_advance", value}};
    change.live_gcode = pa::set_pa_gcode(extruder, clamped);
    change.readbacks = {{extruder, "pressure_advance",
                         text_io::parse_leading<double>(value).value_or(clamped), 1e-6}};
    return change;
}

SettingChange nonlinear_pressure_advance(const std::string& extruder,
                                         const pa::NonlinearValues& values) {
    SettingChange change;
    change.section = extruder;
    for (const auto& key : pa::nonlinear_config_keys(values)) {
        // REMOVE_KEY comments the line out on both edit routes; nothing is deleted.
        change.edits.push_back(
            {key.comment_out ? ConfigEdit::Type::REMOVE_KEY : ConfigEdit::Type::ADD_KEY, key.key,
             key.comment_out ? std::string() : key.value});
    }
    change.expected = {{extruder, "pressure_advance_model", pa::model_name(values.model)}};
    change.live_gcode = pa::set_nonlinear_gcode(extruder, values);
    // The model's name is text and rides in the command; the numbers prove it took.
    constexpr double kTolerance = 1e-5;
    change.readbacks = {
        {extruder, "linear_advance", values.linear_advance, kTolerance},
        {extruder, "nonlinear_offset", values.nonlinear_offset, kTolerance},
        {extruder, "linearization_velocity", values.linearization_velocity, kTolerance},
        {extruder, "time_offset", values.time_offset, kTolerance},
        {extruder, "smooth_time", values.smooth_time, kTolerance},
    };
    return change;
}

SettingChange rotation_distance(const std::string& extruder, double rotation_distance,
                                bool command_known) {
    const std::string value = helix::rotation_distance::format_distance(rotation_distance);
    SettingChange change;
    change.section = extruder;
    change.edits = {{ConfigEdit::Type::ADD_KEY, "rotation_distance", value}};
    change.expected = {{extruder, "rotation_distance", value}};
    change.live_gcode =
        "SET_EXTRUDER_ROTATION_DISTANCE EXTRUDER=" + extruder + " DISTANCE=" + value;
    change.live_unproven = !command_known;
    return change;
}

SettingChange extruder_gearing(const std::string& extruder, double rotation_distance,
                               const std::string& gear_ratio) {
    const std::string value = helix::rotation_distance::format_distance(rotation_distance);
    return restart_only(
        extruder,
        {{ConfigEdit::Type::ADD_KEY, "rotation_distance", value},
         {gear_ratio.empty() ? ConfigEdit::Type::REMOVE_KEY : ConfigEdit::Type::ADD_KEY,
          "gear_ratio", gear_ratio}},
        {{extruder, "rotation_distance", value}});
}

SettingChange input_shaper(const std::vector<ConfigEdit>& edits, bool section_configured) {
    SettingChange change;
    change.section = "input_shaper";
    change.edits = edits;
    change.any_staged_blocks = true;
    change.can_ask_to_restart = true;
    if (!section_configured) {
        return change;
    }
    std::string command;
    for (const auto& edit : edits) {
        if (edit.type == ConfigEdit::Type::ADD_KEY && is_shaper_key(edit.key)) {
            command += " " + helix::text_io::to_upper(edit.key) + "=" + edit.value;
        }
    }
    if (!command.empty()) {
        change.live_gcode = "SET_INPUT_SHAPER" + command;
    }
    return change;
}

InputShaperConfig shaper_config_from_edits(const std::vector<ConfigEdit>& edits,
                                           const InputShaperConfig* base) {
    InputShaperConfig config = base ? *base : InputShaperConfig{};
    for (const auto& edit : edits) {
        if (edit.type != ConfigEdit::Type::ADD_KEY) {
            continue;
        }
        const auto number = [&edit]() {
            return static_cast<float>(text_io::parse_leading<double>(edit.value).value_or(0.0));
        };
        if (edit.key == "shaper_type_x") {
            config.shaper_type_x = edit.value;
        } else if (edit.key == "shaper_type_y") {
            config.shaper_type_y = edit.value;
        } else if (edit.key == "shaper_freq_x") {
            config.shaper_freq_x = number();
        } else if (edit.key == "shaper_freq_y") {
            config.shaper_freq_y = number();
        } else if (edit.key == "damping_ratio_x") {
            config.damping_ratio_x = number();
        } else if (edit.key == "damping_ratio_y") {
            config.damping_ratio_y = number();
        }
    }
    config.is_configured = !config.shaper_type_x.empty() || !config.shaper_type_y.empty();
    return config;
}

std::optional<SettingChange> nozzle_size(const nozzle_size::ChangePlan& plan) {
    using Kind = nozzle_size::ChangePlan::Kind;
    if (plan.kind != Kind::ConfigEdit && plan.kind != Kind::ConfigThenCommand) {
        return std::nullopt;
    }
    SettingChange change;
    change.section = plan.section;
    change.edits = {{ConfigEdit::Type::ADD_KEY, plan.key, plan.value}};
    if (plan.kind == Kind::ConfigThenCommand) {
        change.live_gcode = plan.gcode;
        if (const auto mm = text_io::parse_leading<double>(plan.value)) {
            change.readbacks = {{plan.section, "nozzle_diameter", *mm, 1e-6}};
        }
    }
    return change;
}

SettingChange restart_only(const std::string& section, std::vector<ConfigEdit> edits,
                           std::vector<system::ExpectedSetting> expected) {
    SettingChange change;
    change.section = section;
    change.edits = std::move(edits);
    change.expected = std::move(expected);
    return change;
}

} // namespace helix::settings_apply::rules
