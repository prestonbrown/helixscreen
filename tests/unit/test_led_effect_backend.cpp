// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/led_controller.h"

#include <string>

#include "../catch_amalgamated.hpp"

TEST_CASE("LedEffectBackend: with no API, activate and stop report an error", "[led][effects]") {
    helix::led::LedEffectBackend backend;
    int errors = 0;
    auto count = [&](const std::string&) { ++errors; };
    backend.activate_effect("led_effect breathing", nullptr, count);
    backend.stop_all_effects(nullptr, count);
    CHECK(errors == 2);

    // With no callbacks either, nothing is left to report to.
    REQUIRE_NOTHROW(backend.activate_effect("led_effect breathing", nullptr, nullptr));
    REQUIRE_NOTHROW(backend.stop_all_effects(nullptr, nullptr));
}
