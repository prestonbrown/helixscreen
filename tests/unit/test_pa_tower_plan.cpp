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

TEST_CASE("An unknown limit leaves the tower as the printer configured it", "[pa_tower_plan]") {
    const auto plan = plan_tower(PaTestConfig{}, 0.4f, 0.0f, 300.0f);
    CHECK_FALSE(plan.changed);
    CHECK_FALSE(plan.config_over_limit);
    CHECK(plan.config.fast_velocity_mm_s == 80.0f);
    CHECK(plan.flow_mm3_s == Catch::Approx(6.4f));
    CHECK(helix::pa::tower_velocity_params(plan).empty());
}

TEST_CASE("A limit above the config's flow raises the fast velocity to it", "[pa_tower_plan]") {
    // PLA's 12 mm³/s on a 0.4 mm nozzle at 0.2 mm layers allows 150 mm/s.
    const auto plan = plan_tower(PaTestConfig{}, 0.4f, 12.0f, 300.0f);
    CHECK(plan.changed);
    CHECK_FALSE(plan.config_over_limit);
    CHECK(plan.config.fast_velocity_mm_s == 150.0f);
    CHECK(plan.flow_mm3_s <= 12.0f + 1e-3f);
    CHECK(plan.config.medium_velocity_mm_s == 50.0f);
    CHECK(plan.config.slow_velocity_mm_s == 25.0f);
    CHECK(plan.seconds < helix::pa::tower_seconds(PaTestConfig{}, 0.4f));
    CHECK(helix::pa::tower_velocity_params(plan) ==
          " SLOW_VELOCITY=25 MEDIUM_VELOCITY=50 FAST_VELOCITY=150");

    // The toolhead's max_velocity caps it.
    CHECK(plan_tower(PaTestConfig{}, 0.4f, 12.0f, 100.0f).config.fast_velocity_mm_s == 100.0f);
}

TEST_CASE("An unreported max_velocity only ever lowers the fast velocity", "[pa_tower_plan]") {
    // 100 mm³/s would allow 1250 mm/s: with no max_velocity the config's 80 stands.
    const auto high = plan_tower(PaTestConfig{}, 0.4f, 100.0f, 0.0f);
    CHECK_FALSE(high.changed);
    CHECK(high.config.fast_velocity_mm_s == 80.0f);
    CHECK(helix::pa::tower_velocity_params(high).empty());
    // Lowering still happens.
    CHECK(plan_tower(PaTestConfig{}, 0.4f, 5.0f, 0.0f).config.fast_velocity_mm_s == 62.0f);
}

TEST_CASE("A limit too low for slow < medium < fast leaves the config and still warns",
          "[pa_tower_plan]") {
    // 0.5 mm³/s on a 1.0 mm nozzle at 0.4 mm layers allows 1 mm/s.
    PaTestConfig thick;
    thick.layer_height_mm = 0.4f;
    const auto plan = plan_tower(thick, 1.0f, 0.5f, 300.0f);
    CHECK_FALSE(plan.changed);
    CHECK(plan.config_over_limit);
    CHECK(plan.config.fast_velocity_mm_s == 80.0f);
    CHECK(helix::pa::tower_velocity_params(plan).empty());
}

TEST_CASE("A config already over the limit is flagged and slowed to fit", "[pa_tower_plan]") {
    const auto plan = plan_tower(PaTestConfig{}, 0.4f, 5.0f, 300.0f);
    CHECK(plan.config_over_limit);
    CHECK(plan.config_flow_mm3_s == Catch::Approx(6.4f));
    CHECK(plan.changed);
    CHECK(plan.config.fast_velocity_mm_s == 62.0f);
    CHECK(plan.flow_mm3_s <= 5.0f + 1e-3f);
    CHECK(plan.seconds > helix::pa::tower_seconds(PaTestConfig{}, 0.4f));
    // At exactly the limit nothing is over.
    CHECK_FALSE(plan_tower(PaTestConfig{}, 0.4f, 6.4f, 300.0f).config_over_limit);
}

TEST_CASE("A limit below the medium velocity scales medium and slow down with fast",
          "[pa_tower_plan]") {
    // TPU's 3.2 mm³/s allows 40 mm/s, under the config's medium 50.
    const auto plan = plan_tower(PaTestConfig{}, 0.4f, 3.2f, 300.0f);
    CHECK(plan.config.fast_velocity_mm_s == 40.0f);
    CHECK(plan.config.medium_velocity_mm_s == 25.0f);
    CHECK(plan.config.slow_velocity_mm_s == 12.0f);
    CHECK(helix::pa::tower_velocity_params(plan) ==
          " SLOW_VELOCITY=12 MEDIUM_VELOCITY=25 FAST_VELOCITY=40");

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
    helix::pa::TestPrintParams p;
    p.nozzle_diameter_mm = 0.4f;
    // Unknown limit: nothing changes.
    CHECK_FALSE(helix::pa::hold_to_flow_limit(p));
    CHECK(p.wall_speed_mm_s == 100.0f);

    // 100 mm/s x 0.2 mm x 0.45 mm needs 9 mm³/s: a 12 mm³/s limit allows it.
    p.max_flow_mm3_s = 12.0f;
    CHECK(helix::pa::wall_flow_mm3_s(p) == Catch::Approx(9.0f));
    CHECK_FALSE(helix::pa::hold_to_flow_limit(p));
    CHECK(p.wall_speed_mm_s == 100.0f);

    // 5 mm³/s does not: the walls drop to 55 mm/s, the first layer stays at 25.
    p.max_flow_mm3_s = 5.0f;
    CHECK(helix::pa::hold_to_flow_limit(p));
    CHECK(p.wall_speed_mm_s == 55.0f);
    CHECK(helix::pa::wall_flow_mm3_s(p) <= 5.0f + 1e-3f);
    CHECK(p.first_layer_speed_mm_s == 25.0f);

    // A limit no whole speed fits still counts as over, and changes nothing.
    helix::pa::TestPrintParams tiny;
    tiny.nozzle_diameter_mm = 0.4f;
    tiny.max_flow_mm3_s = 0.05f;
    CHECK(helix::pa::hold_to_flow_limit(tiny));
    CHECK(tiny.wall_speed_mm_s == 100.0f);

    // TPU's 2 mm³/s also slows the first layer.
    helix::pa::TestPrintParams tpu;
    tpu.nozzle_diameter_mm = 0.4f;
    tpu.max_flow_mm3_s = 2.0f;
    CHECK(helix::pa::hold_to_flow_limit(tpu));
    CHECK(tpu.first_layer_speed_mm_s < 25.0f);
}
