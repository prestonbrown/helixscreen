// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "led/led_controller.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

struct LedPinConfigFixture : public HelixTestFixture {
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> mock_api;

    LedPinConfigFixture() {
        state.init_subjects(false);
        // execute_gcode() halted gate would otherwise reject all G-code: subjects
        // initialize to SHUTDOWN until production code observes a real state update.
        state.set_klippy_state_sync(helix::KlippyState::READY);
        mock_api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
    }

    ~LedPinConfigFixture() {
        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit();
    }

    void setup_white_only_led(const std::string& strip_id = "led case_light",
                              const std::string& config_name = "led case_light") {
        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);

        helix::led::LedStripInfo strip;
        strip.name = "Case Light";
        strip.id = strip_id;
        strip.backend = helix::led::LedBackendType::NATIVE;
        strip.supports_color = false;
        strip.supports_white = false;
        strip.pin_config_known = false;
        ctrl.native().add_strip(strip);

        // Simulate configfile pin config update
        nlohmann::json config = {{config_name, {{"white_pin", "PA1"}}}};
        ctrl.native().update_pin_config(config);
    }

    void setup_rgbw_led(const std::string& strip_id = "led chamber_led",
                        const std::string& config_name = "led chamber_led") {
        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);

        helix::led::LedStripInfo strip;
        strip.name = "Chamber LED";
        strip.id = strip_id;
        strip.backend = helix::led::LedBackendType::NATIVE;
        strip.supports_color = false;
        strip.supports_white = false;
        strip.pin_config_known = false;
        ctrl.native().add_strip(strip);

        // Simulate configfile pin config update
        nlohmann::json config = {{config_name,
                                  {{"red_pin", "PA1"},
                                   {"green_pin", "PA2"},
                                   {"blue_pin", "PA3"},
                                   {"white_pin", "PA4"}}}};
        ctrl.native().update_pin_config(config);
    }
};

TEST_CASE("NativeBackend: with no API, set_color and turn_off report why", "[led][native]") {
    helix::led::NativeBackend backend;
    std::vector<std::string> errors;
    auto record = [&](const std::string& err) { errors.push_back(err); };
    backend.set_color("neopixel test", 1.0, 0.0, 0.0, 0.0, nullptr, record);
    backend.turn_off("neopixel test", nullptr, record);
    REQUIRE(errors.size() == 2);
    CHECK_FALSE(errors[0].empty());
}

TEST_CASE("NativeBackend: update_from_status detects RGBW from 4-element color_data",
          "[led][native][rgbw]") {
    helix::led::NativeBackend backend;

    helix::led::LedStripInfo strip;
    strip.name = "Chamber";
    strip.id = "neopixel chamber";
    strip.backend = helix::led::LedBackendType::NATIVE;
    strip.supports_color = true;
    strip.supports_white = true; // prefix-based default
    backend.add_strip(strip);

    // 4-element color_data confirms RGBW
    nlohmann::json status = {{"neopixel chamber", {{"color_data", {{0.0, 0.0, 0.0, 1.0}}}}}};
    backend.update_from_status(status);
    REQUIRE(backend.strips()[0].supports_white == true);

    // 3-element color_data overrides to RGB-only
    nlohmann::json status_rgb = {{"neopixel chamber", {{"color_data", {{1.0, 0.0, 0.0}}}}}};
    backend.update_from_status(status_rgb);
    REQUIRE(backend.strips()[0].supports_white == false);
}

TEST_CASE("NativeBackend: configfile pins decide a strip's channels", "[led][native][pin_config]") {
    struct Row {
        const char* name;
        const char* id;
        bool guessed; // color and white capability before the configfile is read
        nlohmann::json config;
        bool known, red, green, blue, white, color, white_capable;
    };
    const nlohmann::json w = {{"white_pin", "PA1"}};
    const nlohmann::json rgb = {{"red_pin", "PA1"}, {"green_pin", "PA2"}, {"blue_pin", "PA3"}};
    nlohmann::json rgbw = rgb;
    rgbw["white_pin"] = "PA4";
    const Row rows[] = {
        {"white only",
         "led case_light",
         false,
         {{"led case_light", w}},
         true,
         false,
         false,
         false,
         true,
         false,
         true},
        {"RGBW",
         "led chamber_led",
         false,
         {{"led chamber_led", rgbw}},
         true,
         true,
         true,
         true,
         true,
         true,
         true},
        {"RGB only",
         "led status_led",
         false,
         {{"led status_led", rgb}},
         true,
         true,
         true,
         true,
         false,
         true,
         false},
        {"another strip's section",
         "led case_light",
         false,
         {{"led other_led", w}},
         false,
         false,
         false,
         false,
         false,
         false,
         false},
        {"over the neopixel prefix's guess of a W channel",
         "neopixel chamber",
         true,
         {{"neopixel chamber", rgb}},
         true,
         false, // an addressable strip records no channel pins
         false,
         false,
         false,
         true,
         false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::led::NativeBackend backend;
        helix::led::LedStripInfo strip;
        strip.id = row.id;
        strip.backend = helix::led::LedBackendType::NATIVE;
        strip.supports_color = row.guessed;
        strip.supports_white = row.guessed;
        strip.pin_config_known = false;
        backend.add_strip(strip);

        // The configfile keys each strip by its full section header.
        backend.update_pin_config(row.config);

        const auto& s = backend.strips()[0];
        CHECK(s.pin_config_known == row.known);
        CHECK(s.has_red_pin == row.red);
        CHECK(s.has_green_pin == row.green);
        CHECK(s.has_blue_pin == row.blue);
        CHECK(s.has_white_pin == row.white);
        CHECK(s.supports_color == row.color);
        CHECK(s.supports_white == row.white_capable);
    }
}

namespace {
/// A native strip whose id follows no type-prefix convention, with the given
/// capability flags and no configfile pin data.
void add_unprefixed_strip(const std::string& id, bool color, bool white) {
    helix::led::LedStripInfo strip;
    strip.name = id;
    strip.id = id;
    strip.backend = helix::led::LedBackendType::NATIVE;
    strip.supports_color = color;
    strip.supports_white = white;
    strip.pin_config_known = false;
    helix::led::LedController::instance().native().add_strip(strip);
}
} // namespace

TEST_CASE_METHOD(LedPinConfigFixture, "NativeBackend: each strip is sent the channels it has",
                 "[led][native][rgbw][white_only]") {
    setup_rgbw_led();
    auto& ctrl = helix::led::LedController::instance();
    add_unprefixed_strip("caselight", /*color=*/false, /*white=*/true);
    add_unprefixed_strip("led rgb_light", /*color=*/true, /*white=*/false);
    add_unprefixed_strip("led case_light", /*color=*/false, /*white=*/false);
    ctrl.native().update_pin_config({{"led case_light", {{"white_pin", "PA1"}}}});

    bool success_called = false;
    ctrl.native().set_color(
        "led chamber_led", 1.0, 0.5, 0.0, 0.8, [&]() { success_called = true; }, nullptr);
    CHECK(success_called);
    const auto raw = ctrl.native().get_strip_color("led chamber_led");
    CHECK(raw.r == Catch::Approx(1.0).margin(0.001));
    CHECK(raw.g == Catch::Approx(0.5).margin(0.001));
    CHECK(raw.b == Catch::Approx(0.0).margin(0.001));
    CHECK(raw.w == Catch::Approx(0.8).margin(0.001));

    struct Row {
        const char* name;
        const char* id;
        uint32_t rgb;
        double white;
        int brightness;
        double r, g, b, w;
    };
    const Row rows[] = {
        {"RGBW keeps both", "led chamber_led", 0xFF0000, 0.8, 100, 1.0, 0.0, 0.0, 0.8},
        {"W only by its flags, no \"led \" prefix", "caselight", 0xFFFFFF, 0.0, 60, 0.0, 0.0, 0.0,
         0.6},
        {"RGB with an \"led \" prefix", "led rgb_light", 0xFF0000, 0.0, 100, 1.0, 0.0, 0.0, 0.0},
        {"W only by its configfile pins", "led case_light", 0xFFFFFF, 0.0, 80, 0.0, 0.0, 0.0, 0.8},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ctrl.set_look({row.id}, row.rgb, row.white, row.brightness);
        const auto c = ctrl.native().get_strip_color(row.id);
        CHECK(c.r == Catch::Approx(row.r).margin(0.001));
        CHECK(c.g == Catch::Approx(row.g).margin(0.001));
        CHECK(c.b == Catch::Approx(row.b).margin(0.001));
        CHECK(c.w == Catch::Approx(row.w).margin(0.001));
    }
}

TEST_CASE_METHOD(LedPinConfigFixture,
                 "LedController: startup brightness applies at once and reloads from config",
                 "[led][controller][config]") {
    setup_white_only_led();
    auto& ctrl = helix::led::LedController::instance();
    REQUIRE(ctrl.get_startup_brightness() == 80);

    ctrl.set_startup_brightness(50);
    CHECK(ctrl.get_startup_brightness() == 50);
    CHECK(ctrl.last_brightness() == 50);
    ctrl.set_last_color(0xFFFFFF);
    ctrl.set_power({"led case_light"}, true);
    CHECK(ctrl.native().get_strip_color("led case_light").w == Catch::Approx(0.5).margin(0.001));

    auto* cfg = Config::get_instance();
    cfg->set(cfg->df() + "leds/startup_brightness", 60);
    cfg->save();
    ctrl.load_config();
    CHECK(ctrl.get_startup_brightness() == 60);
}

// Klipper's white-only `[led]` (white_pin only) reports its level in the fourth
// color_data channel, so W counts toward the brightness (#1129).
TEST_CASE("StripColor::decompose: a base color, a brightness and a base white",
          "[led][native][decompose]") {
    struct Row {
        const char* name;
        double r, g, b, w;
        int brightness;
        uint32_t base;
        double white;
    };
    const Row rows[] = {
        {"saturated at full", 1.0, 0.5, 0.0, 0.0, 100, 0xFF8000u, 0.0},
        {"dimmed scales back up to a full base", 0.5, 0.25, 0.0, 0.0, 50, 0xFF7F00u, 0.0},
        {"black", 0.0, 0.0, 0.0, 0.0, 0, 0x000000u, 0.0},
        // No hue to recover: the base is neutral white, so a swatch shows dimmed white.
        {"white-only level comes from W", 0.0, 0.0, 0.0, 0.15, 15, 0xFFFFFFu, 1.0},
        {"full W", 0.0, 0.0, 0.0, 1.0, 100, 0xFFFFFFu, 1.0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::led::NativeBackend::StripColor color;
        color.r = row.r;
        color.g = row.g;
        color.b = row.b;
        color.w = row.w;
        uint32_t base = 0xABCDEF;
        int brightness = 42;
        double white = 0.5;
        color.decompose(base, brightness, white);
        CHECK(brightness == row.brightness);
        CHECK(base == row.base);
        CHECK(white == Catch::Approx(row.white).margin(0.01));
    }
}

TEST_CASE_METHOD(LedPinConfigFixture,
                 "NativeBackend: white-only status round-trip does not turn the light off",
                 "[led][native][decompose][white_only]") {
    setup_white_only_led();
    auto& backend = helix::led::LedController::instance().native();

    // Exactly what a Klipper white-only [led] reports at 15%
    nlohmann::json status = {{"led case_light", {{"color_data", {{0.0, 0.0, 0.0, 0.15}}}}}};
    backend.update_from_status(status);

    auto reported = backend.get_strip_color("led case_light");
    REQUIRE(reported.w == Catch::Approx(0.15).margin(0.001));

    uint32_t base_color = 0;
    int brightness = 0;
    double base_white = 0.0;
    reported.decompose(base_color, brightness, base_white);
    REQUIRE(brightness == 15);

    // Re-applying base_white at that brightness sends the reported level back out on W.
    backend.set_color("led case_light", 0.0, 0.0, 0.0,
                      base_white * static_cast<double>(brightness) / 100.0);

    auto sent = backend.get_strip_color("led case_light");
    REQUIRE(sent.w > 0.0);
    REQUIRE(sent.w == Catch::Approx(0.15).margin(0.01));
}

TEST_CASE_METHOD(LedPinConfigFixture,
                 "LedController: a discovered white-only [led] starts on W before any status",
                 "[led][controller][white_only]") {
    // "LED on at start" fires from discovery-complete, before the first status
    // frame and with no pin config applied: discovery's flags alone must light it.
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(mock_api.get(), &mock_client);
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"led caselight", "extruder"}));
    ctrl.discover_from_hardware(discovery);
    REQUIRE_FALSE(ctrl.native().has_strip_color("led caselight"));

    ctrl.set_last_color(0xFFFFFF);
    ctrl.set_last_white(0.0);
    ctrl.set_led_on_at_start(true);
    ctrl.set_startup_brightness(80);
    ctrl.apply_startup_preference(ctrl.light_targets(""));

    const auto c = ctrl.native().get_strip_color("led caselight");
    CHECK(c.w == Catch::Approx(0.8).margin(0.001));
    CHECK(c.r == Catch::Approx(0.0).margin(0.001));
    CHECK(c.g == Catch::Approx(0.0).margin(0.001));
    CHECK(c.b == Catch::Approx(0.0).margin(0.001));
}

TEST_CASE("NativeBackend: a status frame does not override configfile channel pins",
          "[led][native][pin_config]") {
    // Klipper reports four color_data channels for every LED, whatever its pins.
    helix::led::NativeBackend backend;
    helix::led::LedStripInfo strip;
    strip.id = "led status";
    strip.name = "Status";
    strip.backend = helix::led::LedBackendType::NATIVE;
    strip.supports_color = false;
    strip.supports_white = true;
    backend.add_strip(strip);
    backend.update_pin_config(
        {{"led status", {{"red_pin", "PC1"}, {"green_pin", "PC2"}, {"blue_pin", "PC3"}}}});
    REQUIRE(backend.strips()[0].pin_config_known);

    backend.update_from_status({{"led status", {{"color_data", {{0.5, 0.2, 0.1, 0.0}}}}}});

    CHECK(backend.strips()[0].supports_color);
    CHECK_FALSE(backend.strips()[0].supports_white);
    CHECK(backend.has_strip_color("led status"));
}
