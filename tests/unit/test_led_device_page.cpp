// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/led_device_page.h"

#include "../catch_amalgamated.hpp"

using namespace helix::led;

namespace {

LedStripInfo native(bool color, bool white) {
    LedStripInfo s;
    s.id = "neopixel x";
    s.backend = LedBackendType::NATIVE;
    s.supports_color = color;
    s.supports_white = white;
    return s;
}

LedStripInfo of(LedBackendType backend, bool pwm = false) {
    LedStripInfo s;
    s.id = "x";
    s.backend = backend;
    s.supports_color = false;
    s.supports_white = false;
    s.is_pwm = pwm;
    return s;
}

constexpr auto ANY = MacroLedType::TOGGLE; // ignored unless the device is a macro

} // namespace

TEST_CASE("page: each kind of device gets its own controls", "[led][page]") {
    constexpr auto kDim = LampControl::PowerAndBrightness;
    constexpr auto kW = WhiteMode::WChannel;
    constexpr auto kMixed = WhiteMode::Mixed;
    constexpr auto kNoWhite = WhiteMode::None;
    struct Row {
        const char* name;
        LedStripInfo device;
        MacroLedType macro;
        bool has_effects;
        DevicePage page;
    };
    const Row rows[] = {
        {"RGBW with effects", native(true, true), ANY, true, {kDim, kW, true, ListKind::Effects}},
        {"RGBW", native(true, true), ANY, false, {kDim, kW, true, ListKind::None}},
        {"RGB with effects",
         native(true, false),
         ANY,
         true,
         {kDim, kMixed, true, ListKind::Effects}},
        {"RGB", native(true, false), ANY, false, {kDim, kMixed, true, ListKind::None}},
        {"single channel",
         native(false, false),
         ANY,
         false,
         {kDim, kNoWhite, false, ListKind::LevelChips}},
        {"single channel with effects",
         native(false, false),
         ANY,
         true,
         {kDim, kNoWhite, false, ListKind::Effects}},
        {"WLED", of(LedBackendType::WLED), ANY, true, {kDim, kNoWhite, false, ListKind::None}},
        {"PWM output pin",
         of(LedBackendType::OUTPUT_PIN, true),
         ANY,
         false,
         {kDim, kNoWhite, false, ListKind::LevelChips}},
        {"on/off output pin",
         of(LedBackendType::OUTPUT_PIN),
         ANY,
         false,
         {LampControl::PowerOnly, kNoWhite, false, ListKind::None}},
        {"ON_OFF macro",
         of(LedBackendType::MACRO),
         MacroLedType::ON_OFF,
         false,
         {LampControl::OnOffButtons, kNoWhite, false, ListKind::None}},
        {"TOGGLE macro",
         of(LedBackendType::MACRO),
         MacroLedType::TOGGLE,
         false,
         {LampControl::ToggleButton, kNoWhite, false, ListKind::None}},
        {"PRESET macro",
         of(LedBackendType::MACRO),
         MacroLedType::PRESET,
         false,
         {LampControl::None, kNoWhite, false, ListKind::Presets}},
        {"an effect is not a device", of(LedBackendType::LED_EFFECT), ANY, true, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(classify_device_page(row.device, row.macro, row.has_effects) == row.page);
    }
}

TEST_CASE("white_tone: W carries white on RGBW, RGB mixes it, cool is bluer than warm",
          "[led][page]") {
    for (auto t : {WhiteTone::Cool, WhiteTone::Neutral, WhiteTone::Warm}) {
        CAPTURE(static_cast<int>(t));
        CHECK(white_tone(t, WhiteMode::WChannel).w == Catch::Approx(1.0));
        CHECK(white_tone(t, WhiteMode::Mixed).w == Catch::Approx(0.0));
    }
    const Rgbw n = white_tone(WhiteTone::Neutral, WhiteMode::WChannel);
    CHECK(n.r + n.g + n.b == Catch::Approx(0.0));
    for (auto mode : {WhiteMode::WChannel, WhiteMode::Mixed}) {
        const Rgbw cool = white_tone(WhiteTone::Cool, mode);
        const Rgbw warm = white_tone(WhiteTone::Warm, mode);
        CHECK(cool.b > warm.b);
        CHECK(warm.r > cool.r);
    }
    CHECK(white_tone(WhiteTone::Cool, WhiteMode::None) == Rgbw{});
}

TEST_CASE("fit_look: an RGB-only strip shows W as RGB white", "[led][page]") {
    CHECK(fit_look(0, 1.0, native(true, false)) == Look{0xFFFFFF, 0.0});
    // A tinted W folds into its tint.
    const Look warm = fit_look(0x593100, 1.0, native(true, false));
    CHECK(warm.w == 0.0);
    CHECK(warm.rgb == output_rgb(0x59 / 255.0, 0x31 / 255.0, 0.0, 1.0));
    CHECK(fit_look(0xFF4444, 0.0, native(true, false)) == Look{0xFF4444, 0.0});
}
