// tests/unit/test_snapmaker_print_preferences.cpp
// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "snapmaker_print_preferences.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::snapmaker;

namespace {
nlohmann::json ptc(const nlohmann::json& fields) {
    nlohmann::json s = nlohmann::json::object();
    s["print_task_config"] = fields;
    return s;
}
} // namespace

TEST_CASE("snapmaker prefs: top-level fields read, omitted ones stay unset", "[snapmaker][prefs]") {
    auto p = read_print_preferences(ptc({
        {"auto_replenish_filament", true},
        {"replenish_ignore_color", false},
        {"filament_entangle_detect", true},
        {"filament_entangle_sen", "medium"},
        {"end_led_turn_off", true},
        {"end_unload_filament", {false, true, false, true}},
    }));
    CHECK(p.auto_replenish == true);
    CHECK(p.replenish_ignore_color == false);
    CHECK(p.filament_entangle_detect == true);
    CHECK(p.filament_entangle_sen == "medium");
    CHECK(p.end_led_turn_off == true);
    CHECK(p.end_unload_filament == std::vector<bool>{false, true, false, true});

    // A delta frame, with integer spellings. The nested reprint_info copy carries
    // same-named fields that are not the stored preferences.
    const auto delta = read_print_preferences(ptc({
        {"filament_entangle_detect", 0},
        {"end_led_turn_off", 1},
        {"reprint_info",
         {{"end_unload_filament", {true, true, true, true}}, {"auto_replenish_filament", true}}},
    }));
    CHECK(delta.filament_entangle_detect == false);
    CHECK(delta.end_led_turn_off == true);
    CHECK_FALSE(delta.auto_replenish.has_value()); // silence is not an off
    CHECK_FALSE(delta.filament_entangle_sen.has_value());
    CHECK(delta.end_unload_filament.empty());

    CHECK(read_print_preferences({{"toolhead", {{"homed_axes", "xyz"}}}}).empty());
}

TEST_CASE("snapmaker prefs: the per-head soft-filament flags read and survive a delta",
          "[snapmaker][prefs][end_unload]") {
    // The end macro never unloads a soft-filament head, whatever the list says.
    auto held = read_print_preferences(ptc({{"filament_soft", {false, true, 0, 1}}}));
    REQUIRE(held.filament_soft == std::vector<bool>{false, true, false, true});
    // A flag about the loaded filament is not a setting to offer.
    REQUIRE(held.empty());

    held.auto_replenish = true;
    held.filament_entangle_sen = "low";
    held.merge(read_print_preferences(ptc({{"filament_entangle_sen", "high"}})));
    CHECK(held.auto_replenish == true);
    CHECK(held.filament_entangle_sen == "high");

    held.merge(read_print_preferences(ptc({{"end_led_turn_off", true}})));
    REQUIRE(held.filament_soft == std::vector<bool>{false, true, false, true});
    held.merge(read_print_preferences(ptc({{"filament_soft", {true, false, false, false}}})));
    REQUIRE(held.filament_soft == std::vector<bool>{true, false, false, false});

    // Read-only: the write never carries it.
    PrintPreferences changes;
    changes.filament_soft = {true};
    REQUIRE(write_print_preferences_gcode(changes).empty());
}

// SET_PRINT_PREFERENCES is a setter: an omitted parameter keeps its stored value, so
// only what changed is sent, and nothing to change renders no command.
TEST_CASE("snapmaker prefs: the write sends only what changed", "[snapmaker][prefs]") {
    PrintPreferences entangle;
    entangle.filament_entangle_detect = true;
    PrintPreferences sensitivity;
    sensitivity.auto_replenish = false;
    sensitivity.filament_entangle_sen = "high";
    PrintPreferences per_tool;
    per_tool.end_unload_filament = {true, false, true, false};
    const std::pair<PrintPreferences, const char*> rows[] = {
        {entangle, "SET_PRINT_PREFERENCES FILAMENT_ENTANGLE_DETECT=1"},
        {sensitivity, "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0 FILAMENT_ENTANGLE_SEN=high"},
        {per_tool, "SET_PRINT_PREFERENCES END_UNLOAD_FILAMENT=[1,0,1,0]"},
        {PrintPreferences{}, ""},
    };
    for (const auto& [changes, command] : rows) {
        CAPTURE(command);
        CHECK(write_print_preferences_gcode(changes) == command);
    }
}
