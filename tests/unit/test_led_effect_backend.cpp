// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/led_controller.h"

#include <string>
#include <utility>
#include <vector>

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

namespace {
helix::led::LedEffectInfo effect(const std::string& name, std::vector<std::string> targets = {}) {
    helix::led::LedEffectInfo e;
    e.name = name;
    e.target_leds = std::move(targets);
    return e;
}
} // namespace

TEST_CASE("LedEffectBackend: names and Klipper targets as the UI uses them", "[led][effects]") {
    using EB = helix::led::LedEffectBackend;
    const std::pair<const char*, const char*> names[] = {
        {"led_effect breathing", "Breathing"},
        {"led_effect fire_comet", "Fire Comet"},
        {"rainbow_chase", "Rainbow Chase"},
        {"led_effect fire", "Fire"},
        {"", ""},
    };
    for (const auto& [name, shown] : names) {
        INFO(name);
        CHECK(EB::display_name_for_effect(name) == shown);
    }
    const std::pair<const char*, const char*> targets[] = {
        {"neopixel:chamber_light", "neopixel chamber_light"},
        {"neopixel:chamber_light (1-10)", "neopixel chamber_light"},
        {"neopixel:chamber_light(1-10)", "neopixel chamber_light"},
        {"dotstar:my_strip", "dotstar my_strip"},
        {"led:my_led", "led my_led"},
        {"already_formatted", "already_formatted"},
        {"", ""},
    };
    for (const auto& [klipper, strip] : targets) {
        INFO(klipper);
        CHECK(EB::parse_klipper_led_target(klipper) == strip);
    }
}

TEST_CASE("LedEffectBackend: effects_for_strip filters by target", "[led][effects]") {
    helix::led::LedEffectBackend backend;
    backend.add_effect(effect("led_effect breathing", {"neopixel chamber_light"}));
    backend.add_effect(effect("led_effect rainbow", {"neopixel status_led"}));
    backend.add_effect(effect("led_effect static_white", {"neopixel chamber_light"}));
    // An unknown name creates no effect and retargets none.
    backend.set_effect_targets("led_effect nonexistent", {"neopixel unknown"});
    REQUIRE(backend.effects().size() == 3);

    const auto names = [&](const char* strip) {
        std::vector<std::string> out;
        for (const auto& e : backend.effects_for_strip(strip)) {
            out.push_back(e.name);
        }
        return out;
    };
    CHECK(names("neopixel chamber_light") ==
          std::vector<std::string>{"led_effect breathing", "led_effect static_white"});
    CHECK(names("neopixel status_led") == std::vector<std::string>{"led_effect rainbow"});
    CHECK(names("neopixel unknown").empty());

    // An effect with no targets applies to every strip.
    backend.add_effect(effect("led_effect global_glow"));
    CHECK(names("neopixel chamber_light").size() == 3);
    CHECK(names("neopixel unknown") == std::vector<std::string>{"led_effect global_glow"});
}

TEST_CASE("LedEffectBackend: status frames set each effect's enabled state", "[led][effects]") {
    helix::led::LedEffectBackend backend;
    backend.add_effect(effect("led_effect breathing"));
    backend.add_effect(effect("led_effect fire_comet"));
    const auto breathing = [&] { return backend.is_effect_enabled("led_effect breathing"); };
    const auto comet = [&] { return backend.is_effect_enabled("led_effect fire_comet"); };
    CHECK_FALSE(breathing());
    CHECK_FALSE(comet());
    CHECK_FALSE(backend.is_effect_enabled("led_effect nonexistent"));

    backend.update_from_status(
        {{"led_effect breathing", {{"enabled", true}, {"run_complete", false}}},
         {"led_effect unknown_effect", {{"enabled", true}}}});
    CHECK(breathing());
    CHECK(backend.effects()[0].enabled);
    CHECK_FALSE(comet());
    CHECK_FALSE(backend.is_effect_enabled("led_effect unknown_effect"));

    // A frame without "enabled" changes nothing.
    backend.update_from_status({{"led_effect breathing", {{"frame_rate", 24.0}}}});
    CHECK(breathing());

    backend.update_from_status({{"led_effect breathing", {{"enabled", false}}},
                                {"led_effect fire_comet", {{"enabled", true}}}});
    CHECK_FALSE(breathing());
    CHECK(comet());

    // A cleared backend forgets, and a re-added effect starts disabled.
    backend.clear();
    CHECK_FALSE(comet());
    backend.add_effect(effect("led_effect fire_comet"));
    CHECK_FALSE(comet());
}
