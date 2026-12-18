// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Exercises the v36 -> v37 config migration: each printer's expected, optional,
// snapshot and seen hardware lists become one hardware inventory map.

#include "config.h"
#include "config_migrations.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;

namespace {

json migrate(json hardware) {
    json config{{"config_version", 36}, {"printers", {{"p", {{"hardware", std::move(hardware)}}}}}};
    helix::config::detail::run_versioned_migrations(config, "");
    REQUIRE(config["config_version"] == helix::kCurrentConfigVersion);
    return config["printers"]["p"]["hardware"];
}

} // namespace

TEST_CASE("v37 folds the hardware lists into one inventory", "[config][migration][inventory]") {
    const json hw = migrate(
        {{"optional", {"neopixel lights", "fan"}},
         {"expected", {"fan", "heater_fan hotend_fan", "AFC"}},
         {"last_snapshot",
          {{"fans", {"fan", "fan_generic bed_fans"}}, {"sensors", {"temperature_sensor chamber"}}}},
         {"seen_fans", {"controller_fan board"}},
         {"seen_heaters", {"extruder1"}}});
    const json& inv = hw["inventory"];

    // Ignored wins over every other list.
    CHECK(inv["neopixel lights"] == "ignored");
    CHECK(inv["fan"] == "ignored");
    // An expected filament system warns when absent; any other expected name only
    // while a role names it.
    CHECK(inv["AFC"] == "acknowledged");
    CHECK(inv["heater_fan hotend_fan"] == "seen");
    // Hardware the user has lived with is never new after the upgrade.
    CHECK(inv["fan_generic bed_fans"] == "acknowledged");
    CHECK(inv["temperature_sensor chamber"] == "acknowledged");
    CHECK(inv["controller_fan board"] == "acknowledged");
    CHECK(inv["extruder1"] == "acknowledged");

    for (const char* key : {"optional", "expected", "last_snapshot", "seen_fans", "seen_heaters"}) {
        CAPTURE(key);
        CHECK_FALSE(hw.contains(key));
    }
}

TEST_CASE("v37 keeps an inventory entry already there", "[config][migration][inventory]") {
    const json hw = migrate({{"inventory", {{"extruder1", "not_a_tool"}}},
                             {"expected", {"extruder1"}},
                             {"last_snapshot", "not an object"}});
    CHECK(hw["inventory"]["extruder1"] == "not_a_tool");
    CHECK(hw["inventory"].size() == 1);
}
