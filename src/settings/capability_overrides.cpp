// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "capability_overrides.h"

#include "config.h"
#include "core/text_io.h"
#include "printer_discovery.h"
#include "sound_manager.h"
#include "standard_macros.h"

#include <spdlog/spdlog.h>

#include <algorithm>

using namespace helix;

namespace {

/// {df()}capability_overrides/<name>, as a JSON pointer.
std::string override_path(Config* cfg, const std::string& name) {
    return cfg->df() + "capability_overrides/" + name;
}

} // namespace

void CapabilityOverrides::load_from_config() {
    Config* cfg = Config::get_instance();

    auto read_override = [&](const std::string& name) {
        std::string value = cfg->get<std::string>(override_path(cfg, name), "auto");
        overrides_[name] = parse_state(value);
    };

    read_override(capability::BED_MESH);
    read_override(capability::QGL);
    read_override(capability::Z_TILT);
    read_override(capability::NOZZLE_CLEAN);
    read_override(capability::HEAT_SOAK);
    read_override(capability::CHAMBER);
    read_override(capability::SPEAKER);
    read_override(capability::LED);

    spdlog::debug("[CapabilityOverrides] Loaded: {}", summary());
}

void CapabilityOverrides::bind_hardware(const helix::PrinterDiscovery& hardware) {
    hardware_ = &hardware;
}

OverrideState CapabilityOverrides::get_override(const std::string& name) const {
    auto it = overrides_.find(name);
    if (it != overrides_.end()) {
        return it->second;
    }
    return OverrideState::AUTO;
}

void CapabilityOverrides::set_override(const std::string& name, OverrideState state) {
    overrides_[name] = state;
}

// Kalico is the one firmware that registers HEATER_INTERRUPT and offers MPC heater control.
bool CapabilityOverrides::supports_heater_interrupt() const {
    return hardware_ != nullptr && hardware_->is_kalico();
}

bool CapabilityOverrides::supports_mpc_calibration() const {
    return hardware_ != nullptr && hardware_->is_kalico();
}

bool CapabilityOverrides::is_available(const std::string& name) const {
    OverrideState state = get_override(name);

    switch (state) {
    case OverrideState::ENABLE:
        return true;
    case OverrideState::DISABLE:
        return false;
    case OverrideState::AUTO:
    default:
        return get_auto_value(name);
    }
}

bool CapabilityOverrides::is_forced_on(const std::string& name) const {
    return get_override(name) == OverrideState::ENABLE && !get_auto_value(name);
}

bool CapabilityOverrides::get_auto_value(const std::string& name) const {
    if (hardware_ == nullptr) {
        // No hardware bound, default to false for safety
        return false;
    }
    const helix::PrinterDiscovery& hardware = *hardware_;

    if (name == capability::BED_MESH) {
        return hardware.has_bed_mesh();
    } else if (name == capability::QGL) {
        return hardware.has_qgl();
    } else if (name == capability::Z_TILT) {
        return hardware.has_z_tilt();
    } else if (name == capability::NOZZLE_CLEAN) {
        // Two ways a printer can have a nozzle-clean macro, and both count:
        // one of the conventional names (macro_patterns::clean_nozzle(), cached
        // by discovery), or the user pointing the CleanNozzle slot at whatever
        // theirs is called. Discovery knows only the conventional names, so a
        // hand-assigned macro counts through the slot, the source the buttons
        // use (#1354). Same shape as SPEAKER below: hardware detection ORed
        // with the module that owns the other source.
        return hardware.has_nozzle_clean_macro() || StandardMacros::instance().has_configured_macro(
                                                        StandardMacroSlot::CleanNozzle, hardware);
    } else if (name == capability::HEAT_SOAK) {
        return hardware.has_heat_soak_macro();
    } else if (name == capability::CHAMBER) {
        return hardware.supports_chamber();
    } else if (name == capability::SPEAKER) {
        return hardware.has_speaker() || SoundManager::instance().has_backend();
    } else if (name == capability::LED) {
        return hardware.has_led();
    }

    spdlog::warn("[CapabilityOverrides] Unknown capability: {}", name);
    return false;
}

bool CapabilityOverrides::save_to_config() {
    Config* cfg = Config::get_instance();

    for (const auto& [name, state] : overrides_) {
        cfg->set<std::string>(override_path(cfg, name), state_to_string(state));
    }

    return cfg->save();
}

bool CapabilityOverrides::save_override_to_config(const std::string& name) {
    Config* cfg = Config::get_instance();
    cfg->set<std::string>(override_path(cfg, name), state_to_string(get_override(name)));
    return cfg->save();
}

std::string CapabilityOverrides::summary() const {
    std::string result;

    auto append = [&](const std::string& name) {
        OverrideState state = get_override(name);
        bool effective = is_available(name);

        if (!result.empty())
            result += ", ";
        result += name + "=";

        switch (state) {
        case OverrideState::ENABLE:
            result += "ENABLE";
            break;
        case OverrideState::DISABLE:
            result += "DISABLE";
            break;
        case OverrideState::AUTO:
            result += effective ? "auto(Y)" : "auto(N)";
            break;
        }
    };

    append(capability::BED_MESH);
    append(capability::QGL);
    append(capability::Z_TILT);
    append(capability::NOZZLE_CLEAN);
    append(capability::HEAT_SOAK);
    append(capability::CHAMBER);
    append(capability::SPEAKER);
    append(capability::LED);

    return result;
}

OverrideState CapabilityOverrides::parse_state(const std::string& str) {
    std::string lower = str;
    lower = helix::text_io::to_lower(lower);

    if (lower == "enable" || lower == "enabled" || lower == "on" || lower == "true" ||
        lower == "yes" || lower == "1") {
        return OverrideState::ENABLE;
    } else if (lower == "disable" || lower == "disabled" || lower == "off" || lower == "false" ||
               lower == "no" || lower == "0") {
        return OverrideState::DISABLE;
    }

    // Default to AUTO for "auto" or any unrecognized value
    return OverrideState::AUTO;
}

std::string CapabilityOverrides::state_to_string(OverrideState state) {
    switch (state) {
    case OverrideState::ENABLE:
        return "enable";
    case OverrideState::DISABLE:
        return "disable";
    case OverrideState::AUTO:
    default:
        return "auto";
    }
}
