// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_history.cpp
 * @brief GET setup/api/history: calibration results and hardware health, read-only.
 */

#include "../lvgl_test_fixture.h"
#include "web_setup_history.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using nlohmann::json;

TEST_CASE_METHOD(
    LVGLTestFixture,
    "web_setup history: calibration in run order, hardware as Hardware Health lists it",
    "[web_setup][history]") {
    calibration::History cal;
    cal["bed_mesh"] = {"2026-11-20", "0.12 mm range", json::object()};
    cal["belt_tension"] = {"2026-11-21", "112 Hz", json::object()};
    cal["retired_step"] = {"2026-01-01", "old", json::object()};

    HardwareValidationResult hw;
    hw.expected_missing.push_back(
        HardwareIssue::warning("fan chamber", HardwareType::FAN, "Configured fan not found"));
    hw.expected_missing.back().kind = inventory::Kind::Fan;
    using inventory::State;
    hw.items = {{"extruder", inventory::Kind::Extruder, State::InUse, true},
                {"fan chamber", inventory::Kind::Fan, State::InUse, false}, // missing: an issue
                {"neopixel new", inventory::Kind::Led, State::New, true},   // new: an issue
                {"heater_generic x", inventory::Kind::Heater, State::Ignored, true}};

    HistorySources src{&cal, true, &hw};
    const SetupReply r = history_reply(src);
    REQUIRE(r.status == 200);
    const json j = json::parse(r.body);

    const json& steps = j["calibration"]["steps"];
    CHECK(j["calibration"]["loaded"] == true);
    REQUIRE(steps.size() == 3);
    CHECK(steps[0]["id"] == "belt_tension"); // the catalog runs belts before the mesh
    CHECK(steps[0]["name"] == "Belt tension");
    CHECK(steps[0]["summary"] == "112 Hz");
    CHECK(steps[1]["id"] == "bed_mesh");
    CHECK(steps[2]["id"] == "retired_step");
    CHECK(steps[2]["name"] == "retired_step");

    CHECK(j["hardware"]["missing"].size() == 1);
    CHECK(j["hardware"]["missing"][0]["kind"] == "fan");
    std::vector<std::string> items;
    for (const auto& i : j["hardware"]["items"]) {
        items.push_back(i["name"]);
    }
    CHECK(items == std::vector<std::string>{"extruder", "heater_generic x"});
    CHECK(j["hardware"]["items"][1]["state"] == "ignored");
    CHECK(j["hardware"]["items"][1]["label"] == "Ignored: never warns");
}
