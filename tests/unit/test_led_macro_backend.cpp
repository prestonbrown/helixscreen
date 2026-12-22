// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/led_controller.h"

#include <functional>
#include <utility>

#include "../catch_amalgamated.hpp"

TEST_CASE("MacroBackend: an action it cannot send reports an error", "[led][macro]") {
    helix::led::MacroBackend backend;
    helix::led::LedMacroInfo onoff;
    onoff.display_name = "Cabinet Light";
    onoff.on_macro = "LIGHTS_ON";
    onoff.off_macro = "LIGHTS_OFF";
    backend.add_macro(onoff);
    helix::led::LedMacroInfo toggle;
    toggle.display_name = "Light Toggle";
    toggle.toggle_macro = "TOGGLE_LIGHT";
    backend.add_macro(toggle);
    helix::led::LedMacroInfo empty; // neither on_macro nor toggle_macro
    empty.display_name = "Custom";
    backend.add_macro(empty);

    using Send =
        std::function<void(helix::led::MacroBackend&, helix::led::NativeBackend::ErrorCallback)>;
    const std::pair<const char*, Send> cases[] = {
        {"on, no API", [](auto& b, auto err) { b.execute_on("Cabinet Light", nullptr, err); }},
        {"off, no API", [](auto& b, auto err) { b.execute_off("Cabinet Light", nullptr, err); }},
        {"toggle, no API",
         [](auto& b, auto err) { b.execute_toggle("Light Toggle", nullptr, err); }},
        {"custom action, no API",
         [](auto& b, auto err) { b.execute_custom_action("LED_PARTY", nullptr, err); }},
        {"on, no on or toggle macro",
         [](auto& b, auto err) { b.execute_on("Custom", nullptr, err); }},
        {"on, unknown macro", [](auto& b, auto err) { b.execute_on("NonExistent", nullptr, err); }},
    };
    for (const auto& [name, send] : cases) {
        INFO(name);
        bool error_called = false;
        send(backend, [&](const std::string&) { error_called = true; });
        CHECK(error_called);
    }
}

TEST_CASE("pretty_print_macro: formats macro names for display", "[led][macro]") {
    using helix::led::pretty_print_macro;

    // Strip LED_ prefix and title-case
    REQUIRE(pretty_print_macro("LED_PARTY_MODE") == "Party Mode");

    // Strip LIGHT_ prefix
    REQUIRE(pretty_print_macro("LIGHT_DIM") == "Dim");

    // Strip STATUS_LED_ prefix
    REQUIRE(pretty_print_macro("STATUS_LED_READY") == "Ready");

    // No prefix to strip
    REQUIRE(pretty_print_macro("CASELIGHT_ON") == "Caselight On");

    // Already short name
    REQUIRE(pretty_print_macro("LED_ON") == "On");

    // Single word after prefix
    REQUIRE(pretty_print_macro("LED_BREATHE") == "Breathe");

    // Empty string
    REQUIRE(pretty_print_macro("") == "");
}

// The settings editor pairs a dropdown of detected macros with a free-text box.
// Keyword detection misses some naming schemes, and the box is how those are reached.
TEST_CASE("resolve_macro_field: typed text wins over the dropdown", "[led][macro]") {
    const std::vector<std::string> two = {"LED_ON", "LED_OFF"};
    struct Row {
        const char* name;
        const char* typed;
        int row;
        std::vector<std::string> discovered;
        const char* macro;
    };
    const Row rows[] = {
        {"typed over a selected row", "MY_STRIP_GLOW", 0, two, "MY_STRIP_GLOW"},
        {"nothing typed", "", 1, two, "LED_OFF"},
        {"whitespace only is not a value", "   \t ", 0, two, "LED_ON"},
        {"typed text is trimmed", "  GLOW_UP \n", 0, two, "GLOW_UP"},
        {"Custom with nothing typed", "", helix::led::macro_custom_index(two), two, ""},
        {"typed, none detected", "HAND_TYPED", 0, {}, "HAND_TYPED"},
        {"empty, none detected", "", 0, {}, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(helix::led::resolve_macro_field(row.typed, row.row, row.discovered) == row.macro);
    }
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
