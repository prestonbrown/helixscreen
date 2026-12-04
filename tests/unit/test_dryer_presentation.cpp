// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_dryer_presentation.h"

#include "../helix_test_fixture.h"
#include "dryer_text.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::drying_status_text;

namespace {

DryerInfo running(DryingPhase phase, int remaining_min) {
    DryerInfo d;
    d.supported = true;
    d.active = true;
    d.target_temp_c = 55.0f;
    d.remaining_min = remaining_min;
    d.phase = phase;
    return d;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "The drying status line says what the dryer is doing",
                 "[ams][dryer][dryer_presentation]") {
    CHECK(drying_status_text(running(DryingPhase::Heating, 205)) == "Heating \xC2\xB7 3:25 left");
    CHECK(drying_status_text(running(DryingPhase::Holding, 205)) == "Drying \xC2\xB7 3:25 left");
    CHECK(drying_status_text(running(DryingPhase::Unknown, 61)) == "Drying \xC2\xB7 1:01 left");

    SECTION("heating with no known target reads as drying") {
        DryerInfo d = running(DryingPhase::Heating, 30);
        d.target_temp_c = 0.0f;
        CHECK(drying_status_text(d) == "Drying \xC2\xB7 30 min left");
    }
    SECTION("a cycle whose end is not known shows no time left") {
        CHECK(drying_status_text(running(DryingPhase::Holding, 0)) == "Drying");
    }
    SECTION("an idle dryer has no status line") {
        DryerInfo d = running(DryingPhase::Heating, 30);
        d.active = false;
        CHECK(drying_status_text(d).empty());
    }
}

TEST_CASE("A dryer duration shows in hours and reads back in minutes",
          "[ams][dryer][dryer_presentation]") {
    using helix::ui::format_duration_hours;
    using helix::ui::parse_duration_hours;
    CHECK(format_duration_hours(240) == "4");
    CHECK(format_duration_hours(270) == "4.5");
    CHECK(format_duration_hours(15) == "0.25");
    CHECK(format_duration_hours(260) == "4.33");

    CHECK(parse_duration_hours("4") == 240);
    CHECK(parse_duration_hours("4.5") == 270);
    CHECK(parse_duration_hours("0.25") == 15);
    // What the field shows reads back to the minutes it was made from.
    CHECK(parse_duration_hours(format_duration_hours(260).c_str()) == 260);

    CHECK_FALSE(parse_duration_hours("").has_value());
    CHECK_FALSE(parse_duration_hours(nullptr).has_value());
    CHECK_FALSE(parse_duration_hours("0").has_value());
    CHECK_FALSE(parse_duration_hours("abc").has_value());
}

TEST_CASE("A drying preset reads as the Filament panel names its materials",
          "[ams][dryer][dryer_presentation][dryer_text]") {
    CHECK(drying_preset_display_name("ABS_ASA") == "ABS/ASA");
    CHECK(drying_preset_display_name("PLA") == "PLA");
    CHECK(drying_preset_display_name("HIGH_TEMP") == "High-temp");
    // A backend's own preset name is not a group id and is shown as given.
    CHECK(drying_preset_display_name("My_Spool") == "My_Spool");

    // Every group the default presets come from reads without an underscore.
    for (const auto& preset : get_default_drying_presets()) {
        CAPTURE(preset.name);
        CHECK(drying_preset_display_name(preset.name).find('_') == std::string::npos);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "Every dryer surface labels a preset and a cycle one way",
                 "[ams][dryer][dryer_presentation][dryer_text]") {
    CHECK(drying_preset_label("ABS_ASA", 60.0f, 240) == "ABS/ASA \xC2\xB7 60\xC2\xB0"
                                                        "C \xC2\xB7 4h");
    CHECK(drying_preset_label("PETG", 65.0f, 90) == "PETG \xC2\xB7 65\xC2\xB0"
                                                    "C \xC2\xB7 1.5h");

    CHECK(drying_cycle_text(37.4f, 45.0f, 239) == "37/45\xC2\xB0"
                                                  "C \xC2\xB7 3:59 left");
    // No target yet: the temperature alone; no known end: no time.
    CHECK(drying_cycle_text(24.0f, 0.0f, 192) == "24\xC2\xB0"
                                                 "C \xC2\xB7 3:12 left");
    CHECK(drying_cycle_text(24.0f, 55.0f, 0) == "24/55\xC2\xB0"
                                                "C");
}
