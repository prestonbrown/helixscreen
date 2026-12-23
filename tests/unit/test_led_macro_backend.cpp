// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/led_controller.h"

#include "../catch_amalgamated.hpp"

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
