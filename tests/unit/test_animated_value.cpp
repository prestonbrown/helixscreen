// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_test_fixture.h"
#include "core/subject.h"
#include "display_settings_manager.h"
#include "settings_manager.h"
#include "ui/animated_value.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

class AnimatedValueTestFixture : public LVGLTestFixture {
  public:
    AnimatedValueTestFixture() : LVGLTestFixture() {
        SettingsManager::instance().init_subjects();
        DisplaySettingsManager::instance().set_animations_enabled(true);
    }
};

TEST_CASE_METHOD(AnimatedValueTestFixture,
                 "AnimatedValue: binds, animates past the threshold, rebinds and unbinds",
                 "[animated_value]") {
    helix::Subject first, second;
    first.init_int(100);
    second.init_int(20);
    int value = -1;
    int calls = 0;
    AnimatedValue<int> animated;
    animated.bind(&first, [&](int v) { value = v, ++calls; },
                  {.duration_ms = 100, .threshold = 10});
    CHECK(value == 100);
    CHECK(animated.display_value() == 100);
    CHECK(animated.target_value() == 100);
    CHECK(animated.is_bound());

    calls = 0;
    lv_subject_set_int(&first, 105); // under the threshold: silent
    CHECK_FALSE(animated.is_animating());
    CHECK(calls == 0);
    CHECK(animated.target_value() == 105);

    lv_subject_set_int(&first, 115); // at the threshold
    CHECK(animated.is_animating());
    CHECK(animated.target_value() == 115);
    CHECK(animated.display_value() >= 100);
    CHECK(animated.display_value() <= 115);

    lv_subject_set_int(&first, 200); // retarget mid-animation
    CHECK(animated.is_animating());
    CHECK(animated.target_value() == 200);

    animated.bind(&second, [&](int v) { value = v * 2, ++calls; });
    CHECK(value == 40);
    lv_subject_set_int(&second, 50);
    CHECK(animated.target_value() == 50);
    CHECK(animated.is_animating());

    animated.unbind();
    CHECK_FALSE(animated.is_bound());
    calls = 0;
    lv_subject_set_int(&second, 90);
    CHECK(calls == 0);
}

// Animations Disabled Tests

TEST_CASE_METHOD(AnimatedValueTestFixture, "AnimatedValue: instant update when animations disabled",
                 "[animated_value]") {
    helix::Subject subject;
    subject.init_int(0);

    // Disable animations
    DisplaySettingsManager::instance().set_animations_enabled(false);

    int received_value = -1;
    AnimatedValue<int> animated;

    animated.bind(&subject, [&](int v) { received_value = v; }, {.duration_ms = 500});

    // Set new value - should be instant (no animation)
    lv_subject_set_int(&subject, 100);

    // No animation should be running - value should be set instantly
    REQUIRE(!animated.is_animating());
    REQUIRE(animated.display_value() == 100);
    REQUIRE(received_value == 100);

    // Re-enable animations for other tests
    DisplaySettingsManager::instance().set_animations_enabled(true);

    animated.unbind();
}

// RAII Cleanup Tests

TEST_CASE_METHOD(AnimatedValueTestFixture, "AnimatedValue: destructor cleans up",
                 "[animated_value]") {
    helix::Subject subject;
    // Use non-zero initial value to trigger animation
    subject.init_int(50);

    bool callback_invoked = false;

    {
        AnimatedValue<int> animated;
        animated.bind(&subject, [&](int) { callback_invoked = true; }, {.duration_ms = 100});

        // Start animation
        lv_subject_set_int(&subject, 100);
        REQUIRE(animated.is_animating());

        // AnimatedValue goes out of scope here - should cleanup
    }

    // Resetting after destruction should work without issues
    callback_invoked = false;
    lv_subject_set_int(&subject, 200);

    // After destruction, callback should not be invoked
    REQUIRE(!callback_invoked);
}

TEST_CASE_METHOD(AnimatedValueTestFixture, "AnimatedValue: move construction transfers ownership",
                 "[animated_value]") {
    helix::Subject subject;
    subject.init_int(50);

    AnimatedValue<int> original;
    original.bind(&subject, [&](int) {});

    REQUIRE(original.is_bound());
    REQUIRE(original.display_value() == 50);

    // Move construct
    AnimatedValue<int> moved(std::move(original));

    // Original should be cleared
    REQUIRE(!original.is_bound());

    // Moved should have the state
    REQUIRE(moved.is_bound());
    REQUIRE(moved.display_value() == 50);
    REQUIRE(moved.target_value() == 50);

    // Note: After move, the observer's user_data still points to original's address.
    // Subject changes after move may not work correctly. This is a known limitation.
    // For proper move semantics, re-bind after move.

    moved.unbind();
}

// An animation with start == end stays in LVGL's global list past its AnimatedValue's
// lifetime (a moved-from var cannot delete it) and crashes a later timer run.
TEST_CASE_METHOD(AnimatedValueTestFixture,
                 "AnimatedValue: registers no animation when the value does not change",
                 "[animated_value]") {
    helix::Subject subject;
    subject.init_int(50);
    const uint16_t anims_before = lv_anim_count_running();

    // bind() is notified at once with the value it just took.
    for (int threshold : {0, 1}) {
        CAPTURE(threshold);
        AnimatedValue<int> animated;
        animated.bind(&subject, [](int) {}, {.threshold = threshold});
        CHECK_FALSE(animated.is_animating());
        lv_subject_set_int(&subject, 50);
        CHECK_FALSE(animated.is_animating());
        CHECK(lv_anim_count_running() == anims_before);
        animated.unbind();
    }

    AnimatedValue<int> animated;
    animated.bind(&subject, [](int) {}, {.threshold = 0});
    lv_subject_set_int(&subject, 200); // a real change still animates
    CHECK(animated.is_animating());
    animated.unbind();
}
