// SPDX-License-Identifier: GPL-3.0-or-later

// Pressure advance towers held to the max volumetric flow: the firmware
// tower's velocities and print time, and the classic tower's wall speed.

#include "pa_tower_plan.h"
#include "pa_tuning.h"
#include "printer_discovery.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::pa::PaTestConfig;
using helix::pa::plan_tower;

TEST_CASE("The firmware tower's time follows its knobs", "[pa_tower_plan]") {
    const PaTestConfig defaults;
    const int seconds = helix::pa::tower_seconds(defaults, 0.4f);
    // The issue measured about 30 minutes for the defaults (250 layers at
    // 0.2 mm, 2 perimeters); moves at commanded speed are a lower bound.
    CHECK(seconds > 25 * 60);
    CHECK(seconds < 32 * 60);

    PaTestConfig more = defaults;
    more.perimeters = 3;
    CHECK(helix::pa::tower_seconds(more, 0.4f) > seconds);
    PaTestConfig faster = defaults;
    faster.fast_velocity_mm_s = 150.0f;
    CHECK(helix::pa::tower_seconds(faster, 0.4f) < seconds);
    PaTestConfig thicker = defaults;
    thicker.layer_height_mm = 0.3f;
    CHECK(helix::pa::tower_seconds(thicker, 0.4f) < seconds);
    CHECK(helix::pa::tower_seconds(defaults, 0.0f) == 0);
}

TEST_CASE("The firmware tower's velocities are held to the flow limit", "[pa_tower_plan]") {
    PaTestConfig thick;
    thick.layer_height_mm = 0.4f;
    struct Row {
        const char* name;
        PaTestConfig config;
        float nozzle, limit, max_velocity;
        bool changed, over;
        float fast, medium, slow; // 0: not checked
        int time;                 // against the default tower: -1 quicker, 1 longer, 0 any
        const char* params;       // nullptr: not checked
    };
    const PaTestConfig def;
    // PLA's 12 mm³/s on a 0.4 mm nozzle at 0.2 mm layers allows 150 mm/s, TPU's 3.2 allows 40,
    // and 0.5 on a 1.0 mm nozzle at 0.4 mm layers allows 1.
    const Row rows[] = {
        {"unknown limit", def, 0.4f, 0.0f, 300.0f, false, false, 80, 50, 25, 0, ""},
        {"raised to the limit", def, 0.4f, 12.0f, 300.0f, true, false, 150, 50, 25, -1,
         " SLOW_VELOCITY=25 MEDIUM_VELOCITY=50 FAST_VELOCITY=150"},
        {"capped by max_velocity", def, 0.4f, 12.0f, 100.0f, true, false, 100, 0, 0, 0, nullptr},
        {"no max_velocity, never raised", def, 0.4f, 100.0f, 0.0f, false, false, 80, 0, 0, 0, ""},
        {"no max_velocity, lowered", def, 0.4f, 5.0f, 0.0f, true, true, 62, 0, 0, 0, nullptr},
        {"too low for slow < medium < fast", thick, 1.0f, 0.5f, 300.0f, false, true, 80, 0, 0, 0,
         ""},
        {"config over the limit", def, 0.4f, 5.0f, 300.0f, true, true, 62, 0, 0, 1, nullptr},
        {"under the medium velocity", def, 0.4f, 3.2f, 300.0f, true, true, 40, 25, 12, 0,
         " SLOW_VELOCITY=12 MEDIUM_VELOCITY=25 FAST_VELOCITY=40"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto plan = plan_tower(row.config, row.nozzle, row.limit, row.max_velocity);
        CHECK(plan.changed == row.changed);
        CHECK(plan.config_over_limit == row.over);
        CHECK(plan.config.fast_velocity_mm_s == row.fast);
        if (row.medium > 0) {
            CHECK(plan.config.medium_velocity_mm_s == row.medium);
            CHECK(plan.config.slow_velocity_mm_s == row.slow);
        }
        if (row.changed) {
            CHECK(plan.flow_mm3_s <= row.limit + 1e-3f);
        }
        if (row.time != 0) {
            CHECK((plan.seconds - helix::pa::tower_seconds(def, 0.4f)) * row.time > 0);
        }
        if (row.params) {
            CHECK(helix::pa::tower_velocity_params(plan) == row.params);
        }
    }
    CHECK(plan_tower(def, 0.4f, 0.0f, 300.0f).flow_mm3_s == Catch::Approx(6.4f));
    CHECK(plan_tower(def, 0.4f, 5.0f, 300.0f).config_flow_mm3_s == Catch::Approx(6.4f));
    // At exactly the limit nothing is over.
    CHECK_FALSE(plan_tower(def, 0.4f, 6.4f, 300.0f).config_over_limit);

    // A ratio whole mm/s would collapse still keeps slow < medium < fast.
    PaTestConfig tight;
    tight.slow_velocity_mm_s = 48.0f;
    tight.medium_velocity_mm_s = 49.0f;
    tight.fast_velocity_mm_s = 50.0f;
    const auto t = plan_tower(tight, 0.4f, 1.0f, 300.0f); // 12 mm/s
    CHECK(t.config.slow_velocity_mm_s < t.config.medium_velocity_mm_s);
    CHECK(t.config.medium_velocity_mm_s < t.config.fast_velocity_mm_s);
}

TEST_CASE("Discovery reads the tower's knobs, the firmware's defaults filling the rest",
          "[pa_tower_plan]") {
    helix::PrinterDiscovery hw;
    hw.parse_pa_test_size(nlohmann::json::object());
    CHECK_FALSE(hw.pa_test_config().has_value());

    hw.parse_pa_test_size(nlohmann::json{
        {"pa_test", {{"fast_velocity", 150.0}, {"layer_height", 0.25}, {"perimeters", 3}}}});
    REQUIRE(hw.pa_test_config().has_value());
    const auto& c = *hw.pa_test_config();
    CHECK(c.fast_velocity_mm_s == 150.0f);
    CHECK(c.layer_height_mm == 0.25f);
    CHECK(c.perimeters == 3);
    CHECK(c.medium_velocity_mm_s == 50.0f);
    CHECK(c.size_x_mm == 50.0f);
}

TEST_CASE("The classic tower's walls slow to fit the limit", "[pa_tower_plan]") {
    // 100 mm/s x 0.2 mm x 0.45 mm needs 9 mm³/s.
    struct Row {
        float limit; // 0: unknown
        bool over;
        float wall;        // 0: not checked
        bool first_slowed; // below the usual 25 mm/s
    };
    for (const Row row : {Row{0.0f, false, 100.0f, false}, Row{12.0f, false, 100.0f, false},
                          Row{5.0f, true, 55.0f, false},
                          // No whole speed fits: still counted as over, and nothing changes.
                          Row{0.05f, true, 100.0f, false}, Row{2.0f, true, 0.0f, true}}) {
        CAPTURE(row.limit);
        helix::pa::TestPrintParams p;
        p.nozzle_diameter_mm = 0.4f;
        p.max_flow_mm3_s = row.limit;
        CHECK(helix::pa::hold_to_flow_limit(p) == row.over);
        if (row.wall > 0) {
            CHECK(p.wall_speed_mm_s == row.wall);
        }
        if (row.limit >= 2.0f) {
            CHECK(helix::pa::wall_flow_mm3_s(p) <= row.limit + 1e-3f);
            CHECK((p.first_layer_speed_mm_s < 25.0f) == row.first_slowed);
        }
        if (row.limit == 12.0f) {
            CHECK(helix::pa::wall_flow_mm3_s(p) == Catch::Approx(9.0f));
        }
    }
}

TEST_CASE("The firmware tower's footprint comes from [pa_test] when it sets both",
          "[pa_tower_plan][pa_nonlinear][pa_tower_layout]") {
    helix::PrinterDiscovery hw;
    hw.parse_pa_test_size(nlohmann::json{{"pa_test", {{"size_x", 60.0}, {"size_y", 45.0}}}});
    REQUIRE(hw.pa_test_size_mm().has_value());
    CHECK(hw.pa_test_size_mm()->first == Catch::Approx(60.0f));
    CHECK(hw.pa_test_size_mm()->second == Catch::Approx(45.0f));

    // One size alone, or none, leaves the firmware's default.
    for (const char* config :
         {R"({"pa_test":{"size_x":60.0}})", R"({"pa_test":{"size_x":0.0,"size_y":0.0}})", "{}"}) {
        CAPTURE(config);
        hw.parse_pa_test_size(nlohmann::json::parse(config, nullptr, false));
        CHECK_FALSE(hw.pa_test_size_mm().has_value());
    }
}
