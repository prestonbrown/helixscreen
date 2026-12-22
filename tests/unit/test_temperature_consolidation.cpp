// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_temperature_utils.h"

#include "../test_fixtures.h"
#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::temperature;
using helix::ChamberMode;

// Needs XMLTestFixture: with no theme loaded every color token resolves to
// black, and every color comparison holds whatever either side returns.
TEST_CASE_METHOD(XMLTestFixture, "Heat state: text, percent, color and icon variant agree",
                 "[temperature][heater_display][heater_variant][heat_state]") {
    struct Row {
        int current_deci, target_deci;
        const char* text;
        HeatState state;
        int pct;
        const char* variant;
        const char* token;
    };
    const Row rows[] = {
        {250, 0, "25°C", HeatState::Off, 0, "muted", "text_muted"},
        {250, -10, "25°C", HeatState::Off, 0, "muted", "text_muted"},
        {0, 2000, "0 / 200°C", HeatState::Heating, 0, "danger", "danger"},
        {-10, 2000, "-1 / 200°C", HeatState::Heating, 0, "danger", "danger"},
        {1500, 2000, "150 / 200°C", HeatState::Heating, 75, "danger", "danger"},
        {1970, 2000, "197 / 200°C", HeatState::Heating, 98, "danger", "danger"},
        {1980, 2000, "198 / 200°C", HeatState::AtTemp, 99, "success", "success"},
        {2000, 2000, "200 / 200°C", HeatState::AtTemp, 100, "success", "success"},
        {2020, 2000, "202 / 200°C", HeatState::AtTemp, 100, "success", "success"},
        {2030, 2000, "203 / 200°C", HeatState::Cooling, 100, "info", "info"},
        {2500, 2000, "250 / 200°C", HeatState::Cooling, 100, "info", "info"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.current_deci, row.target_deci);
        const auto shown = heater_display(row.current_deci, row.target_deci);
        CHECK(shown.temp == row.text);
        CHECK(shown.state == row.state);
        CHECK(shown.pct == row.pct);
        CHECK(lv_color_eq(shown.color, theme_manager_get_color(row.token)));

        const int current = row.current_deci / 10;
        const int target = row.target_deci / 10;
        CHECK(classify_heat_state(current, target) == row.state);
        CHECK(std::string(get_heating_state_variant(current, target)) == row.variant);
        CHECK(lv_color_eq(get_heating_state_color(current, target), shown.color));
    }

    // Decidegree callers pass tolerance 20 for the same 2 degrees.
    CHECK(classify_heat_state(1980, 2000, 20) == HeatState::AtTemp);
    CHECK(classify_heat_state(1970, 2000, 20) == HeatState::Heating);
    CHECK(classify_heat_state(2030, 2000, 20) == HeatState::Cooling);

    // Neutral draws in the text color, which is not Off's muted one.
    CHECK(
        lv_color_eq(get_heating_state_color(HeatState::Neutral), theme_manager_get_color("text")));
    CHECK_FALSE(
        lv_color_eq(theme_manager_get_color("text"), theme_manager_get_color("text_muted")));
    CHECK_FALSE(lv_color_eq(theme_manager_get_color("danger"), theme_manager_get_color("success")));
    CHECK_FALSE(lv_color_eq(theme_manager_get_color("success"), theme_manager_get_color("info")));
}

// A Maintaining or Resting target is a cooling ceiling, not a heat goal. Resting
// is the machine's standing behavior, so at or below it the glyph is "auto".
TEST_CASE("classify_heater_status picks the glyph and duty text", "[temperature][heater_status]") {
    struct Row {
        int current, target;
        ChamberMode mode;
        HeaterStatusState state;
    };
    const Row rows[] = {
        {250, 0, ChamberMode::Heating, HeaterStatusState::None},
        {1500, 2000, ChamberMode::Heating, HeaterStatusState::Heating},
        {2000, 2000, ChamberMode::Heating, HeaterStatusState::Ready},
        {2100, 2000, ChamberMode::Heating, HeaterStatusState::Cooling},
        // Prints as "218", at temperature against 220: the printed number is judged.
        {2175, 2200, ChamberMode::Heating, HeaterStatusState::Ready},
        {1500, 2000, ChamberMode::Maintaining, HeaterStatusState::Ready},
        {2000, 2000, ChamberMode::Maintaining, HeaterStatusState::Ready},
        {2100, 2000, ChamberMode::Maintaining, HeaterStatusState::Cooling},
        {1500, 2000, ChamberMode::Resting, HeaterStatusState::Auto},
        {2000, 2000, ChamberMode::Resting, HeaterStatusState::Auto},
        {2100, 2000, ChamberMode::Resting, HeaterStatusState::Cooling},
    };
    for (const Row& row : rows) {
        CAPTURE(row.current, row.target, static_cast<int>(row.mode));
        CHECK(classify_heater_status(row.current, row.target, 0, row.mode).state == row.state);
    }
    // The default mode is Heating.
    CHECK(classify_heater_status(1500, 2000, 0).state == HeaterStatusState::Heating);

    struct Duty {
        int pct;
        const char* text;
    };
    for (const Duty& duty : {Duty{-1, ""}, Duty{0, ""}, Duty{47, "47%"}, Duty{100, "100%"}}) {
        CAPTURE(duty.pct);
        CHECK(classify_heater_status(1500, 2000, duty.pct).duty == duty.text);
        CHECK(classify_heater_status(2000, 2000, duty.pct).duty == duty.text);
    }
}

TEST_CASE("A chamber ceiling is never shown as heating",
          "[temperature][heat_state][chamber_mode]") {
    struct Row {
        int current, target, tolerance;
        ChamberMode mode;
        HeatState state;
    };
    const Row rows[] = {
        {25, 0, 2, ChamberMode::Off, HeatState::Off},
        // Heating mode is a real heat goal.
        {150, 200, 2, ChamberMode::Heating, HeatState::Heating},
        {199, 200, 2, ChamberMode::Heating, HeatState::AtTemp},
        {210, 200, 2, ChamberMode::Heating, HeatState::Cooling},
        {0, 200, 2, ChamberMode::Maintaining, HeatState::Neutral},
        {150, 200, 2, ChamberMode::Maintaining, HeatState::Neutral},
        {200, 200, 2, ChamberMode::Maintaining, HeatState::Neutral},
        {202, 200, 2, ChamberMode::Maintaining, HeatState::Neutral},
        {203, 200, 2, ChamberMode::Maintaining, HeatState::Cooling},
        {300, 200, 2, ChamberMode::Maintaining, HeatState::Cooling},
        {2015, 2000, 20, ChamberMode::Maintaining, HeatState::Neutral},
        {2025, 2000, 20, ChamberMode::Maintaining, HeatState::Cooling},
    };
    for (const Row& row : rows) {
        CAPTURE(row.current, row.target, row.tolerance, static_cast<int>(row.mode));
        CHECK(classify_heat_state_with_mode(row.current, row.target, row.mode, row.tolerance) ==
              row.state);
    }
}
