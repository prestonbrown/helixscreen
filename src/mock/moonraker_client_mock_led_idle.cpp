// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The K2 community firmware's led_idle_manager (extras/led_idle_manager.py) on the
// Kalico K2 Plus persona: its `enabled` and `timeout` status fields, SET_LED_IDLE_MANAGER
// with TIMEOUT= and ENABLE=, and the LED_IDLE_MANAGER_OFF / _ON pair the light hold uses.
// The real firmware persists TIMEOUT and ENABLE; the mock keeps them for the process.

#include "core/text_io.h"
#include "env_knobs.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"

#include <spdlog/spdlog.h>

#include <sstream>

using namespace helix;

namespace {

constexpr const char* kObject = "led_idle_manager";

std::optional<std::string> param(const std::string& line, const std::string& key) {
    std::istringstream words(line);
    std::string word;
    const std::string prefix = text_io::to_upper(key) + "=";
    while (words >> word) {
        if (text_io::to_upper(word).rfind(prefix, 0) == 0) {
            return word.substr(prefix.size());
        }
    }
    return std::nullopt;
}

} // namespace

bool MoonrakerClientMock::Impl::led_idle_manager_loaded() const {
    return get_printer_type() == PrinterType::CREALITY_K2_PLUS &&
           helix::env_flag("HELIX_MOCK_KALICO");
}

json MoonrakerClientMock::Impl::led_idle_status() const {
    if (!led_idle_manager_loaded()) {
        return json::object();
    }
    return {
        {kObject, {{"enabled", led_idle_enabled_.load()}, {"timeout", led_idle_timeout_.load()}}}};
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_led_idle(const std::string& g) {
    if (!led_idle_manager_loaded()) {
        return std::nullopt;
    }
    bool changed = false;
    std::istringstream lines(g);
    std::string raw;
    while (std::getline(lines, raw)) {
        const std::string line(text_io::trim(raw));
        const std::string upper = text_io::to_upper(line);
        if (upper.rfind("SET_LED_IDLE_MANAGER", 0) == 0) {
            if (const auto timeout = param(line, "TIMEOUT")) {
                led_idle_timeout_ =
                    text_io::parse_leading<double>(*timeout).value_or(led_idle_timeout_.load());
            }
            if (const auto enable = param(line, "ENABLE")) {
                led_idle_enabled_ = text_io::parse_leading<int>(*enable).value_or(1) != 0;
            }
            changed = true;
        } else if (upper == "LED_IDLE_MANAGER_OFF") {
            led_idle_enabled_ = false;
            changed = true;
        } else if (upper == "LED_IDLE_MANAGER_ON") {
            led_idle_enabled_ = true;
            changed = true;
        }
    }
    if (changed) {
        spdlog::debug("[MoonrakerClientMock] led_idle_manager now {}", led_idle_status().dump());
        dispatch_status_update(led_idle_status());
    }
    return std::nullopt;
}
