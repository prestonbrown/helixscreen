// SPDX-License-Identifier: GPL-3.0-or-later
#include "wizard_step.h"

#include <string>

namespace helix::wizard {

const char* to_string(StepId id) {
    switch (id) {
    case StepId::TouchCalibration:
        return "TouchCalibration";
    case StepId::Language:
        return "Language";
    case StepId::Appearance:
        return "Appearance";
    case StepId::RegionUnits:
        return "RegionUnits";
    case StepId::ScreenPower:
        return "ScreenPower";
    case StepId::Wifi:
        return "Wifi";
    case StepId::Connection:
        return "Connection";
    case StepId::PrinterIdentify:
        return "PrinterIdentify";
    case StepId::HeaterSelect:
        return "HeaterSelect";
    case StepId::FanSelect:
        return "FanSelect";
    case StepId::AmsIdentify:
        return "AmsIdentify";
    case StepId::LedSelect:
        return "LedSelect";
    case StepId::FilamentSensor:
        return "FilamentSensor";
    case StepId::Preferences:
        return "Preferences";
    case StepId::Summary:
        return "Summary";
    case StepId::Telemetry:
        return "Telemetry";
    case StepId::Calibration:
        return "Calibration";
    }
    return "Unknown";
}

std::string telemetry_key(StepId id) {
    std::string key;
    for (const char* c = to_string(id); *c != '\0'; ++c) {
        if (*c >= 'A' && *c <= 'Z') {
            if (!key.empty()) {
                key += '_';
            }
            key += static_cast<char>(*c - 'A' + 'a');
        } else {
            key += *c;
        }
    }
    return key;
}

} // namespace helix::wizard
