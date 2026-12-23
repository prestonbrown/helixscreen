// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "config.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "led/led_device_page.h"
#include "led/led_devices.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/mock_client_subclass.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::led;

namespace {

LedStripInfo dev(const std::string& id, LedBackendType backend) {
    LedStripInfo s;
    s.id = id;
    s.name = id;
    s.backend = backend;
    s.supports_color = false;
    s.supports_white = false;
    return s;
}

const LedStripInfo SB = dev("neopixel sb_leds", LedBackendType::NATIVE);

} // namespace

TEST_CASE("resolve_chamber_light: which device is the chamber light", "[led][devices][2244]") {
    constexpr auto kKlipper = LedBackendType::NATIVE;
    const auto pin = [](const char* id) { return dev(id, LedBackendType::OUTPUT_PIN); };
    const auto neo = [&](const char* id) { return dev(id, kKlipper); };
    const LedStripInfo bar = neo("neopixel bar");
    struct Row {
        const char* name;
        std::vector<LedStripInfo> devices;
        const char* fallback;
        std::vector<std::string> saved; // the user's auto-state choice
        const char* chamber;
    };
    const Row rows[] = {
        {"chamber_light", {SB, neo("neopixel chamber_light")}, "fb", {}, "neopixel chamber_light"},
        {"chamber_LED", {SB, neo("led chamber_LED")}, "fb", {}, "led chamber_LED"},
        {"case_light", {SB, neo("neopixel case_light")}, "fb", {}, "neopixel case_light"},
        {"caselight pin", {SB, pin("output_pin caselight")}, "fb", {}, "output_pin caselight"},
        {"plural, over another named light",
         {neo("neopixel Turtle_Corner_Indicators"), SB, neo("neopixel case_lights")},
         "fb",
         {},
         "neopixel case_lights"},
        {"chamber_lights", {neo("neopixel chamber_lights")}, "fb", {}, "neopixel chamber_lights"},
        {"chamber_LEDs", {neo("led chamber_LEDs")}, "fb", {}, "led chamber_LEDs"},
        {"caselights pin", {pin("output_pin caselights")}, "fb", {}, "output_pin caselights"},
        {"mixed case", {neo("neopixel Chamber_Light")}, "fb", {}, "neopixel Chamber_Light"},
        {"upper case", {neo("led CASELIGHT")}, "fb", {}, "led CASELIGHT"},
        {"spelling order is preference order",
         {neo("led caselight"), neo("neopixel chamber_light")},
         "fb",
         {},
         "neopixel chamber_light"},
        {"an exact spelling over a longer name",
         {neo("neopixel chamber_light_bar"), neo("led case_light")},
         "fb",
         {},
         "led case_light"},
        {"part of a name is no spelling", {neo("neopixel my_caselight")}, "fb", {}, "fb"},
        {"a named light over a status strip",
         {SB, neo("led Frame_Light")},
         "neopixel sb_leds",
         {},
         "led Frame_Light"},
        {"a named pin",
         {SB, pin("output_pin enclosure-lights")},
         "fb",
         {},
         "output_pin enclosure-lights"},
        {"WLED is not named this way",
         {SB, dev("frame_light", LedBackendType::WLED)},
         "fb",
         {},
         "fb"},
        {"saved choice before the first strip",
         {SB, bar},
         "neopixel sb_leds",
         {"neopixel gone", "neopixel bar"},
         "neopixel bar"},
        {"a named light over the saved choice",
         {SB, bar, neo("led Frame_Light")},
         "fb",
         {"neopixel bar"},
         "led Frame_Light"},
        {"a saved choice that is gone", {SB, bar}, "fb", {"neopixel gone"}, "fb"},
        {"macros and WLED are not Klipper objects",
         {dev("macro:chamber_light", LedBackendType::MACRO),
          dev("chamber_light", LedBackendType::WLED)},
         "fb",
         {},
         "fb"},
        {"fallback", {SB}, "neopixel sb_leds", {}, "neopixel sb_leds"},
        {"no devices", {}, "", {}, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(resolve_chamber_light(row.devices, row.fallback, row.saved) == row.chamber);
    }
}

TEST_CASE("plan_selection_migration: where a saved selection goes", "[led][migration]") {
    struct Row {
        const char* name;
        std::vector<std::string> selected;
        std::vector<std::string> switchable;
        std::string light_button;
        std::vector<std::string> auto_state;
    };
    const Row rows[] = {
        {"one device", {"neopixel a"}, {"neopixel a", "neopixel b"}, "neopixel a", {"neopixel a"}},
        {"every switchable device",
         {"neopixel b", "neopixel a"},
         {"neopixel a", "neopixel b"},
         kLightButtonAll,
         {"neopixel b", "neopixel a"}},
        {"an undiscovered extra id still means every device",
         {"neopixel a", "printer_led"},
         {"neopixel a"},
         kLightButtonAll,
         {"neopixel a", "printer_led"}},
        {"anything else goes to auto-state only",
         {"neopixel a", "neopixel b"},
         {"neopixel a", "neopixel b", "neopixel c"},
         "",
         {"neopixel a", "neopixel b"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto m = plan_selection_migration(row.selected, row.switchable);
        CHECK(m.light_button == row.light_button);
        CHECK(m.auto_state_strips == row.auto_state);
    }
    CHECK(plan_selection_migration({}, {"neopixel a"}) == SelectionMigration{});
}

TEST_CASE("toggle_target: add, remove, and the last one stays", "[led][settings]") {
    CHECK(toggle_target({"a"}, "b") == std::vector<std::string>{"a", "b"});
    CHECK(toggle_target({"a", "b"}, "a") == std::vector<std::string>{"b"});
    CHECK(toggle_target({"a"}, "a") == std::vector<std::string>{"a"});
    CHECK(toggle_target({}, "a") == std::vector<std::string>{"a"});
}

TEST_CASE("migrate_color_presets", "[led][migration]") {
    const std::vector<uint32_t> fresh(std::begin(kDefaultColorPresets),
                                      std::end(kDefaultColorPresets));
    const std::vector<uint32_t> old(std::begin(kPre11DefaultColorPresets),
                                    std::end(kPre11DefaultColorPresets));
    CHECK(migrate_color_presets({}) == fresh);
    CHECK(migrate_color_presets(old) == fresh);
    auto reordered = old;
    std::swap(reordered[0], reordered[1]);
    CHECK(migrate_color_presets(reordered) == reordered);
    CHECK(migrate_color_presets({0x123456}) == std::vector<uint32_t>{0x123456});
    CHECK(fresh == std::vector<uint32_t>{0xFF4444, 0xFF6B35, 0x66BB6A, 0x00BCD4, 0x2962FF, 0x9C27B0,
                                         0xFF4081});
}

TEST_CASE_METHOD(HelixTestFixture, "macro_device_note: what each macro type runs",
                 "[led][devices]") {
    LedMacroInfo m;
    m.type = MacroLedType::ON_OFF;
    m.on_macro = "LIGHTS_ON";
    m.off_macro = "LIGHTS_OFF";
    CHECK(macro_device_note(m) == "ON: LIGHTS_ON | OFF: LIGHTS_OFF");
    m.off_macro.clear();
    CHECK(macro_device_note(m) == "ON: LIGHTS_ON | OFF: —");

    m.type = MacroLedType::TOGGLE;
    m.toggle_macro = "LIGHT_TOGGLE";
    CHECK(macro_device_note(m) == "TOGGLE: LIGHT_TOGGLE");
    m.toggle_macro.clear();
    CHECK(macro_device_note(m) == "TOGGLE: —");

    m.type = MacroLedType::PRESET;
    CHECK(macro_device_note(m) == "No presets configured");
    // The G-code each preset runs, as ON/OFF and TOGGLE show theirs.
    m.presets = {"LED_PARTY"};
    CHECK(macro_device_note(m) == "PRESETS: LED_PARTY");
    m.presets = {"LED_PARTY", "", "LED_RAINBOW"};
    CHECK(macro_device_note(m) == "PRESETS: LED_PARTY, —, LED_RAINBOW");
}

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

constexpr auto kAny = MacroLedType::TOGGLE; // ignored unless the device is a macro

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
        {"RGBW with effects", native(true, true), kAny, true, {kDim, kW, true, ListKind::Effects}},
        {"RGBW", native(true, true), kAny, false, {kDim, kW, true, ListKind::None}},
        {"RGB with effects",
         native(true, false),
         kAny,
         true,
         {kDim, kMixed, true, ListKind::Effects}},
        {"RGB", native(true, false), kAny, false, {kDim, kMixed, true, ListKind::None}},
        {"single channel",
         native(false, false),
         kAny,
         false,
         {kDim, kNoWhite, false, ListKind::LevelChips}},
        {"single channel with effects",
         native(false, false),
         kAny,
         true,
         {kDim, kNoWhite, false, ListKind::Effects}},
        {"WLED", of(LedBackendType::WLED), kAny, true, {kDim, kNoWhite, false, ListKind::None}},
        {"PWM output pin",
         of(LedBackendType::OUTPUT_PIN, true),
         kAny,
         false,
         {kDim, kNoWhite, false, ListKind::LevelChips}},
        {"on/off output pin",
         of(LedBackendType::OUTPUT_PIN),
         kAny,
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
        {"an effect is not a device", of(LedBackendType::LED_EFFECT), kAny, true, {}},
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

using namespace helix;

namespace {

LedStripInfo strip(const std::string& id, LedBackendType b, bool color = true, bool white = true) {
    LedStripInfo s;
    s.id = id;
    s.name = id;
    s.backend = b;
    s.supports_color = color;
    s.supports_white = white;
    return s;
}

/// Records the object names of every printer.objects.query it is sent.
struct QueryRecordingClient : public helix::testing::MockClientSubclass {
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;

    std::vector<std::set<std::string>> queries;

    helix::RequestId send_jsonrpc(const std::string& method, const json& params,
                                  helix::SharedCallback<void(const json&)> cb) override {
        if (method == "printer.objects.query" && params.contains("objects")) {
            std::set<std::string> names;
            for (auto it = params["objects"].begin(); it != params["objects"].end(); ++it) {
                names.insert(it.key());
            }
            queries.push_back(std::move(names));
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(cb));
    }
};

struct DeviceStateFixture : public LVGLTestFixture {
    helix::testing::ShutdownFirst<QueryRecordingClient> client{
        MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;

    DeviceStateFixture() {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        auto& ctrl = LedController::instance();
        ctrl.deinit();
        ctrl.init(api.get(), &client);
        ctrl.native().add_strip(strip("neopixel a", LedBackendType::NATIVE));
        ctrl.native().add_strip(strip("neopixel b", LedBackendType::NATIVE));
        ctrl.native().add_strip(strip("led w", LedBackendType::NATIVE, false, false));
        ctrl.output_pin().add_pin(
            strip("output_pin enc", LedBackendType::OUTPUT_PIN, false, false));
        ctrl.wled().add_strip(strip("printer_led", LedBackendType::WLED, false, false));
        LedMacroInfo m;
        m.display_name = "Lamp";
        m.type = MacroLedType::ON_OFF;
        m.on_macro = "LIGHTS_ON";
        m.off_macro = "LIGHTS_OFF";
        ctrl.set_configured_macros({m});
        ctrl.rebuild_macro_backend();
    }
    ~DeviceStateFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        LedController::instance().deinit();
    }
    int version() {
        return lv_subject_get_int(LedController::instance().get_led_state_version_subject());
    }
};

} // namespace

TEST_CASE_METHOD(DeviceStateFixture, "device_state: a re-discovery keeps the known state",
                 "[led][state]") {
    auto& ctrl = LedController::instance();
    PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"neopixel a", "output_pin case_lamp"}));
    ctrl.discover_from_hardware(discovery);
    ctrl.update_from_status({{"neopixel a", {{"color_data", {{1.0, 0.0, 0.0, 0.0}}}}}});
    ctrl.update_from_status({{"output_pin case_lamp", {{"value", 0.3}}}});
    ctrl.discover_from_hardware(discovery);
    CHECK(ctrl.device_state("neopixel a").power == PowerState::On);
    CHECK(ctrl.device_state("output_pin case_lamp").power == PowerState::On);
}

TEST_CASE_METHOD(DeviceStateFixture, "set_power reads back exactly the Klipper devices it touched",
                 "[led][state]") {
    auto& ctrl = LedController::instance();
    client.queries.clear();
    ctrl.set_power({"neopixel a", "output_pin enc", "macro:Lamp", "printer_led"}, true);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(client.queries.size() == 1);
    CHECK(client.queries[0] == std::set<std::string>{"neopixel a", "output_pin enc"});
}

TEST_CASE_METHOD(DeviceStateFixture, "set_power on a WLED strip bumps the state version",
                 "[led][state]") {
    auto& ctrl = LedController::instance();
    int before = version();
    ctrl.set_power({"printer_led"}, true);
    CHECK(version() > before);
    CHECK(ctrl.device_state("printer_led").power == PowerState::On);

    before = version();
    ctrl.set_power({"printer_led"}, false);
    CHECK(version() > before);
    CHECK(ctrl.device_state("printer_led").power == PowerState::Off);
}

/// Same fixture-less leak as the rest of the LED files: the discovery tests that
/// drive LedController::init() leave its deferred connection-state notification
/// queued for whichever test drains next (prestonbrown/helixscreen#1167). The
/// drain runs while the controller and its subjects are still alive, before
/// HelixTestFixture's own teardown.
struct LedDiscoveryFixture : public HelixTestFixture {
    ~LedDiscoveryFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

// The LED keyword match is a substring match, so LIGHTS and LIGHTING count. The
// exclusions match whole words, or they eat LED macros that contain one.
TEST_CASE_METHOD(LedDiscoveryFixture,
                 "PrinterDiscovery sorts an object into effect, LED macro, strip or none",
                 "[led][discovery]") {
    enum class Kind { Effect, Macro, Strip, Neither };
    struct Row {
        const char* object;
        Kind kind;
        const char* name; // as listed
    };
    const Row rows[] = {
        {"led_effect breathing", Kind::Effect, "led_effect breathing"},
        {"led_effect status_effect", Kind::Effect, "led_effect status_effect"}, // not an [led]
        {"neopixel chamber_light", Kind::Strip, "neopixel chamber_light"},
        {"led case_light", Kind::Strip, "led case_light"},
        {"gcode_macro LIGHTS_ON", Kind::Macro, "LIGHTS_ON"},
        {"gcode_macro LIGHTS_OFF", Kind::Macro, "LIGHTS_OFF"},
        {"gcode_macro LED_PARTY", Kind::Macro, "LED_PARTY"},
        {"gcode_macro LAMP_TOGGLE", Kind::Macro, "LAMP_TOGGLE"},
        {"gcode_macro BACKLIGHT_SET", Kind::Macro, "BACKLIGHT_SET"},
        {"gcode_macro LED_RAPID_FLASH", Kind::Macro, "LED_RAPID_FLASH"}, // "PID" inside
        {"gcode_macro LED_HOMED", Kind::Macro, "LED_HOMED"},             // "HOME" inside
        {"gcode_macro BACKLIGHT_CANCELLED", Kind::Macro, "BACKLIGHT_CANCELLED"},
        {"gcode_macro LED_PROBED", Kind::Macro, "LED_PROBED"},
        {"gcode_macro PRINT_START", Kind::Neither, ""},
        {"gcode_macro PRINT_END", Kind::Neither, ""},
        {"gcode_macro M600", Kind::Neither, ""},
        {"gcode_macro BED_MESH_CALIBRATE", Kind::Neither, ""},
        {"gcode_macro HOME_ALL", Kind::Neither, ""},
        {"gcode_macro PARK_TOOLHEAD", Kind::Neither, ""},
        {"gcode_macro SET_VELOCITY", Kind::Neither, ""},
        {"gcode_macro START_PRINT", Kind::Neither, ""},
        {"gcode_macro LED_PAUSE", Kind::Neither, ""},
        {"gcode_macro LIGHT_Z_TILT", Kind::Neither, ""},
        {"gcode_macro PROBE_LED_DIM", Kind::Neither, ""},
        {"gcode_macro LED_CALIBRATE", Kind::Neither, ""},
    };
    for (const Row& row : rows) {
        INFO(row.object);
        helix::PrinterDiscovery discovery;
        discovery.parse_objects(nlohmann::json::array({row.object}));
        const auto listed = [&](Kind kind) {
            return row.kind == kind ? std::vector<std::string>{row.name}
                                    : std::vector<std::string>{};
        };
        CHECK(discovery.led_effects() == listed(Kind::Effect));
        CHECK(discovery.led_macros() == listed(Kind::Macro));
        CHECK(discovery.leds() == listed(Kind::Strip));
        CHECK(discovery.has_led_effects() == (row.kind == Kind::Effect));
        CHECK(discovery.has_led_macros() == (row.kind == Kind::Macro));
        CHECK(discovery.has_led() == (row.kind == Kind::Strip));
    }
}

TEST_CASE_METHOD(LedDiscoveryFixture,
                 "LedController discover_from_hardware with effects and macros",
                 "[led][discovery]") {
    helix::PrinterDiscovery discovery;
    nlohmann::json objects = nlohmann::json::array(
        {"neopixel chamber_light", "led_effect breathing", "led_effect fire_comet",
         "gcode_macro LIGHTS_ON", "gcode_macro LIGHTS_OFF", "gcode_macro LED_PARTY"});
    discovery.parse_objects(objects);

    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();

    ctrl.init(nullptr, nullptr);
    ctrl.discover_from_hardware(discovery);

    // Native backend
    REQUIRE(ctrl.native().is_available());
    REQUIRE(ctrl.native().strips().size() == 1);

    // Effects backend
    REQUIRE(ctrl.effects().is_available());
    REQUIRE(ctrl.effects().effects().size() == 2);
    REQUIRE(ctrl.effects().effects()[0].display_name == "Breathing");
    REQUIRE(ctrl.effects().effects()[1].display_name == "Fire Comet");

    // Discovered macros stored as candidates (for UI dropdown)
    REQUIRE(ctrl.discovered_macros().size() == 3);
    REQUIRE(std::find(ctrl.discovered_macros().begin(), ctrl.discovered_macros().end(),
                      "LIGHTS_ON") != ctrl.discovered_macros().end());

    // LIGHTS_ON/LIGHTS_OFF is an unambiguous pair, so it is seeded as a ready-to-use
    // ON_OFF device. LED_PARTY has no partner and stays a candidate for the dropdown.
    REQUIRE(ctrl.macro().macros().size() == 1);
    REQUIRE(ctrl.macro().is_available() == true);
    REQUIRE(ctrl.macro().macros()[0].on_macro == "LIGHTS_ON");
    REQUIRE(ctrl.macro().macros()[0].off_macro == "LIGHTS_OFF");
    REQUIRE(ctrl.macro().macros()[0].type == helix::led::MacroLedType::ON_OFF);

    // native + effects + the seeded macro device
    auto backends = ctrl.available_backends();
    REQUIRE(backends.size() == 3);

    ctrl.deinit();
}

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

TEST_CASE("macro_field_view: a saved macro opens as it was and saves unchanged", "[led][macro]") {
    const std::vector<std::string> discovered = {"LED_ON", "LED_OFF", "LAMP_TOGGLE"};
    struct Row {
        const char* saved;
        int row; // 3 is the Custom row
        const char* typed;
        const char* resaved;
    };
    const Row rows[] = {
        {"LED_ON", 0, "", "LED_ON"},
        {"LED_OFF", 1, "", "LED_OFF"},
        {"LAMP_TOGGLE", 2, "", "LAMP_TOGGLE"},
        // An undetected macro lands in the text box, never on another macro's row.
        {"CHAMBER_GLOW", 3, "CHAMBER_GLOW", "CHAMBER_GLOW"},
        {"", 0, "", "LED_ON"},
    };
    for (const Row& row : rows) {
        INFO("saved " << row.saved);
        const auto v = helix::led::macro_field_view(row.saved, discovered);
        CHECK(v.dropdown_index == row.row);
        CHECK(v.typed == row.typed);
        CHECK(helix::led::resolve_macro_field(v.typed, v.dropdown_index, discovered) ==
              row.resaved);
    }
}
