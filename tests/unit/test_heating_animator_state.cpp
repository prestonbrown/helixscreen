// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_heating_animator.h"
#include "ui_temperature_utils.h"

#include "../test_helpers/scoped_animations_enabled.h"
#include "lvgl_test_fixture.h"
#include "theme_manager.h"

#include <type_traits>

#include "../catch_amalgamated.hpp"

using helix::ChamberMode;
using helix::ui::temperature::HeatState;

// The animator's state must be the same function of (current, target) that the
// temperature label uses — otherwise the icon and the number contradict each
// other. Values here are DECIDEGREES; the animator's tolerance is 20 (= 2 deg).

TEST_CASE("HeatingIconAnimator: decidegree tolerance matches the label's degrees",
          "[animator][heat_state]") {
    using helix::ui::temperature::classify_heat_state;
    // 199.9 deg vs 200.0 deg target -> at-temp in both units
    REQUIRE(classify_heat_state(1999, 2000, 20) == HeatState::AtTemp);
    REQUIRE(classify_heat_state(199, 200, 2) == HeatState::AtTemp);
    // 197.0 vs 200.0 -> heating in both
    REQUIRE(classify_heat_state(1970, 2000, 20) == HeatState::Heating);
    REQUIRE(classify_heat_state(197, 200, 2) == HeatState::Heating);
}

// A Maintaining target is a cooling ceiling, not a setpoint to climb to.
TEST_CASE_METHOD(LVGLTestFixture,
                 "HeatingIconAnimator: Maintaining mode never heats or pulses, and cools above "
                 "its ceiling",
                 "[animator][heat_state][chamber_mode]") {
    // The pulse is gated on the animations preference, which the fixture forces off.
    helix::ui::ScopedAnimationsEnabled animations_on;
    lv_obj_t* icon = lv_obj_create(test_screen());
    helix::ui::HeatingIconAnimator animator;
    animator.attach(icon);

    animator.update(0, 2000, ChamberMode::Maintaining); // coldest possible input
    CHECK(animator.get_state() == HeatState::Neutral);
    CHECK(lv_anim_get(&animator, nullptr) == nullptr);
    animator.update(2500, 2000, ChamberMode::Maintaining);
    CHECK(animator.get_state() == HeatState::Cooling);

    animator.detach();
}
