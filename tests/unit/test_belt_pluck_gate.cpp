// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_belt_pluck_gate.cpp
 * @brief Whether a board can afford the pluck mode: the budget and the stored read time
 */

#include "../helix_test_fixture.h"
#include "belt_dsp_probe.h"
#include "belt_pluck_gate.h"
#include "config.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::ui;

TEST_CASE("pluck_read_budget_ms shrinks with the cores, never past the read limit",
          "[belt][pluck_gate]") {
    // One core keeps most of itself for the UI: a tenth of it over a pluck every 1.5 s.
    CHECK(pluck_read_budget_ms(1, false) == Catch::Approx(150.0));
    CHECK(pluck_read_budget_ms(0, false) == Catch::Approx(150.0));
    CHECK(pluck_read_budget_ms(2, false) == Catch::Approx(helix::calibration::kMaxReadMs));
    CHECK(pluck_read_budget_ms(4, true) == Catch::Approx(helix::calibration::kMaxReadMs));
}

TEST_CASE("pluck_read_too_slow needs a real measurement over the budget", "[belt][pluck_gate]") {
    CHECK_FALSE(pluck_read_too_slow(0.0, 150.0));
    CHECK_FALSE(pluck_read_too_slow(-1.0, 150.0));
    CHECK_FALSE(pluck_read_too_slow(93.0, 150.0));
    CHECK(pluck_read_too_slow(151.0, 150.0));
}

TEST_CASE_METHOD(HelixTestFixture, "A stored pluck read counts only on its own board and version",
                 "[belt][pluck_gate]") {
    auto* config = helix::Config::get_instance();
    REQUIRE(config != nullptr);
    const MeasurementKey key{"fbdev/1c/1200bm/480x272/16bpp", "1.2.0-test"};
    save_pluck_read(*config, {420.0, key.board, key.version});
    CHECK(stored_pluck_read_ms(*config, key) == Catch::Approx(420.0));
    CHECK(stored_pluck_read_ms(*config, {key.board, "1.2.1"}) == 0.0);
    CHECK(stored_pluck_read_ms(*config, {"drm/4c/4800bm/800x480/32bpp", key.version}) == 0.0);
    config->set<nlohmann::json>(
        kPluckReadPath,
        nlohmann::json{{"read_ms", -3.0}, {"board", key.board}, {"version", key.version}});
    CHECK(stored_pluck_read_ms(*config, key) == 0.0);
    config->set<nlohmann::json>(kPluckReadPath, nullptr);
}
