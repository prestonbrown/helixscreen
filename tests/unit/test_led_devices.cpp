// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "led/led_devices.h"

#include "../catch_amalgamated.hpp"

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

TEST_CASE("resolve_light_targets: each key shape", "[led][devices]") {
    const std::vector<std::string> sw = {"neopixel a", "neopixel b", "macro:Lamp"};
    struct Row {
        const char* name;
        std::string key;
        std::vector<std::string> switchable;
        const char* chamber;
        std::vector<std::string> targets;
    };
    const Row rows[] = {
        {"unset", "", sw, "neopixel a", {"neopixel a"}},
        {"all", kLightButtonAll, sw, "neopixel a", sw},
        {"one id", "macro:Lamp", sw, "neopixel a", {"macro:Lamp"}},
        {"an unknown id", "neopixel gone", sw, "neopixel a", {"neopixel a"}},
        {"unset, nothing to drive", "", {}, "", {}},
        {"all, nothing to drive", kLightButtonAll, {}, "", {}},
        {"unknown, nothing to drive", "neopixel gone", {}, "", {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(resolve_light_targets(row.key, row.switchable, row.chamber) == row.targets);
    }
}

TEST_CASE("union_light_targets: union in first-seen order, chamber when no buttons",
          "[led][devices]") {
    const std::vector<std::string> sw = {"neopixel a", "neopixel b", "neopixel c"};
    CHECK(union_light_targets({}, sw, "neopixel b") == std::vector<std::string>{"neopixel b"});
    CHECK(union_light_targets({"neopixel c", "", "neopixel c"}, sw, "neopixel b") ==
          std::vector<std::string>{"neopixel c", "neopixel b"});
    CHECK(union_light_targets({"", kLightButtonAll}, sw, "neopixel b") ==
          std::vector<std::string>{"neopixel b", "neopixel a", "neopixel c"});
}

TEST_CASE("next_power_on: any on turns off, else known off turns on, else alternate",
          "[led][devices]") {
    struct Row {
        const char* name;
        std::vector<PowerState> states;
        bool last_sent_on;
        bool next;
    };
    const Row rows[] = {
        {"off and on", {PowerState::Off, PowerState::On}, false, false},
        {"unknown and on", {PowerState::Unknown, PowerState::On}, false, false},
        {"off and unknown", {PowerState::Off, PowerState::Unknown}, true, true},
        {"off", {PowerState::Off}, true, true},
        {"unreadable, last sent off", {PowerState::Unknown}, false, true},
        {"unreadable, last sent on", {PowerState::Unknown, PowerState::Unknown}, true, false},
        {"nothing", {}, false, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(next_power_on(row.states, row.last_sent_on) == row.next);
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

TEST_CASE("pick_overlay_focus: each entry point", "[led][overlay]") {
    const std::vector<std::string> d = {"neopixel a", "neopixel chamber_light", "macro:Party"};
    CHECK(pick_overlay_focus("macro:Party", "neopixel a", "neopixel chamber_light", d) ==
          "macro:Party");
    CHECK(pick_overlay_focus("", "neopixel a", "neopixel chamber_light", d) == "neopixel a");
    CHECK(pick_overlay_focus("", "", "neopixel chamber_light", d) == "neopixel chamber_light");
    CHECK(pick_overlay_focus("gone", "gone", "neopixel chamber_light", d) ==
          "neopixel chamber_light");
    CHECK(pick_overlay_focus("", "", "", d) == "neopixel a");
    CHECK(pick_overlay_focus("x", "y", "z", {}).empty());
}

TEST_CASE("device_display_name: Klipper object name prettified, macros as configured",
          "[led][devices]") {
    CHECK(device_display_name(dev("neopixel chamber_light", LedBackendType::NATIVE)) ==
          "Chamber Light");
    CHECK(device_display_name(dev("led caselight", LedBackendType::NATIVE)) == "Caselight");
    CHECK(device_display_name(dev("neopixel sb_leds", LedBackendType::NATIVE)) == "Sb LEDs");
    CHECK(device_display_name(dev("output_pin Enclosure_LEDs", LedBackendType::OUTPUT_PIN)) ==
          "Enclosure LEDs");
    CHECK(device_display_name(dev("printer_led", LedBackendType::WLED)) == "Printer LED");
    CHECK(device_display_name(dev("macro:lights", LedBackendType::MACRO)) == "lights");
    CHECK(device_display_name(dev("macro:Party Mode", LedBackendType::MACRO)) == "Party Mode");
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
