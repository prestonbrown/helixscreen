// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The "Animations" preference gates the heater icon's pulse and nothing else: with it off the
// four thermal states keep their own colors at full opacity.

#include "ui_heating_animator.h"
#include "ui_temperature_utils.h"

#include "../test_fixtures.h"
#include "../test_helpers/scoped_animations_enabled.h"

#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::ChamberMode;
using helix::ui::temperature::get_heating_state_color;
using helix::ui::temperature::HeatState;

namespace {

/// True while LVGL is running any animation against @p animator as its `var`.
/// A null exec_cb matches every callback, so this finds the pulse whatever it
/// drives.
bool is_pulsing(const helix::ui::HeatingIconAnimator& animator) {
    return lv_anim_get(const_cast<helix::ui::HeatingIconAnimator*>(&animator), nullptr) != nullptr;
}

lv_color_t icon_color(lv_obj_t* icon) {
    return lv_obj_get_style_text_color(icon, LV_PART_MAIN);
}

lv_opa_t icon_opa(lv_obj_t* icon) {
    return lv_obj_get_style_text_opa(icon, LV_PART_MAIN);
}

/// Catch2 prints these as integers on failure, which is what you want to read.
uint32_t rgb(lv_color_t c) {
    return lv_color_to_u32(c);
}

/// LVGL fixture that starts with the animations preference switched ON.
///
/// XMLTestFixture rather than the lighter LVGLTestFixture because it runs
/// theme_manager_init(): without a loaded palette every token resolves to the
/// same black, and both "the icon carries the state colour" and "the states are
/// distinguishable" would hold for a monochrome icon.
class AnimatorPrefFixture : public XMLTestFixture {
  public:
    AnimatorPrefFixture() {
        // Without the subject there is no preference to gate on and every case
        // below would assert against the unconditional behaviour.
        REQUIRE(animations_.available());

        // The premise the colour assertions rest on: these four tokens really
        // are four different colours in the loaded theme.
        REQUIRE(rgb(get_heating_state_color(HeatState::Heating)) !=
                rgb(get_heating_state_color(HeatState::AtTemp)));
    }

    void set_animations(bool on) {
        animations_.set(on);
    }

    /// A bare icon widget, the shape every current call site attaches to.
    lv_obj_t* make_icon() {
        return lv_obj_create(test_screen());
    }

  private:
    helix::ui::ScopedAnimationsEnabled animations_;
};

} // namespace

// The second half of the decision, stated as a property: with the motion gone,
// the four states must still be told apart by colour alone.
TEST_CASE_METHOD(AnimatorPrefFixture, "animations off: the thermal states stay distinct colours",
                 "[animator][animations_pref]") {
    set_animations(false);

    lv_obj_t* icon = make_icon();
    helix::ui::HeatingIconAnimator animator;
    animator.attach(icon);

    struct Case {
        int current;
        int target;
        HeatState state;
    };
    // 150 -> 200 climbing, 200 at 200, 250 above 200, and target 0 = off.
    const Case cases[] = {
        {1500, 2000, HeatState::Heating},
        {2000, 2000, HeatState::AtTemp},
        {2500, 2000, HeatState::Cooling},
        {2000, 0, HeatState::Off},
    };

    uint32_t seen[std::size(cases)] = {};
    for (size_t i = 0; i < std::size(cases); i++) {
        animator.update(cases[i].current, cases[i].target);
        INFO("case " << i << " current=" << cases[i].current << " target=" << cases[i].target);
        REQUIRE(animator.get_state() == cases[i].state);
        CHECK_FALSE(is_pulsing(animator));
        CHECK(icon_opa(icon) == LV_OPA_COVER);
        CHECK(rgb(icon_color(icon)) == rgb(get_heating_state_color(cases[i].state)));
        seen[i] = rgb(icon_color(icon));
    }

    // Distinguishable, not merely "some colour was applied".
    for (size_t i = 0; i < std::size(seen); i++) {
        for (size_t j = i + 1; j < std::size(seen); j++) {
            INFO("state " << i << " vs " << j);
            CHECK(seen[i] != seen[j]);
        }
    }

    animator.detach();
}

// Attaching to a wrapper component tints its glyph child rather than nothing,
// and the child has to follow the pulse and the preference exactly as the
// wrapper does.
TEST_CASE_METHOD(AnimatorPrefFixture, "a wrapper's child icon follows the tint and the pulse",
                 "[animator][animations_pref][pulse_cost]") {
    lv_obj_t* wrapper = make_icon();
    lv_obj_t* glyph = lv_obj_create(wrapper);

    // A real glyph carries its own variant style, so it does NOT inherit the
    // wrapper's text color. Give it one here, or LVGL's inheritance would
    // satisfy every assertion below even with the child walk removed.
    lv_obj_set_style_text_color(glyph, lv_color_hex(0x123456), LV_PART_MAIN);
    lv_obj_set_style_text_opa(glyph, LV_OPA_50, LV_PART_MAIN);

    helix::ui::HeatingIconAnimator animator;
    animator.attach(wrapper);

    animator.update(1500, 2000);
    REQUIRE(is_pulsing(animator));
    CHECK(rgb(icon_color(glyph)) == rgb(get_heating_state_color(HeatState::Heating)));

    process_lvgl(150);
    CHECK(rgb(icon_color(glyph)) == rgb(get_heating_state_color(HeatState::Heating)));
    CHECK(icon_opa(glyph) == icon_opa(wrapper));

    set_animations(false);
    CHECK_FALSE(is_pulsing(animator));
    CHECK(icon_opa(glyph) == LV_OPA_COVER);
    CHECK(rgb(icon_color(glyph)) == rgb(get_heating_state_color(HeatState::Heating)));

    animator.detach();
}

// A move leaves the source a corpse the caller is free to destroy. Anything
// still registered against it — the pulse animation's `var`, the preference
// observer's user data — is a dangling pointer LVGL will dereference on its
// next tick or notification.
TEST_CASE_METHOD(AnimatorPrefFixture, "moving an animator carries the pulse to the new owner",
                 "[animator][animations_pref][move]") {
    lv_obj_t* icon = make_icon();

    auto source = std::make_unique<helix::ui::HeatingIconAnimator>();
    source->attach(icon);
    source->update(1500, 2000);
    REQUIRE(is_pulsing(*source));

    helix::ui::HeatingIconAnimator moved(std::move(*source));
    CHECK(moved.is_attached());
    CHECK_FALSE(source->is_attached());

    // Nothing may still be animating against the moved-from object.
    CHECK(lv_anim_get(source.get(), nullptr) == nullptr);
    CHECK(is_pulsing(moved));

    source.reset(); // the corpse goes away; LVGL must not still hold a pointer

    process_lvgl(200);
    CHECK(is_pulsing(moved));
    CHECK(rgb(icon_color(icon)) == rgb(get_heating_state_color(HeatState::Heating)));

    // The preference observer has to have moved too, or the toggle reaches a
    // freed object instead of this one.
    set_animations(false);
    CHECK_FALSE(is_pulsing(moved));
    CHECK(icon_opa(icon) == LV_OPA_COVER);

    set_animations(true);
    CHECK(is_pulsing(moved));

    moved.detach();
}

// A pulse invalidates its icon every frame; under an opaque overlay or on a
// page that is not showing nobody sees it (prestonbrown/helixscreen#2374).
TEST_CASE_METHOD(AnimatorPrefFixture, "a covered heater icon stops pulsing until it shows again",
                 "[animator][covered]") {
    lv_obj_t* icon = make_icon();
    helix::ui::HeatingIconAnimator animator;
    animator.attach(icon);
    animator.update(1500, 2000);
    REQUIRE(is_pulsing(animator));

    animator.set_on_screen(false);
    CHECK_FALSE(is_pulsing(animator));
    CHECK(icon_opa(icon) == LV_OPA_COVER);
    CHECK(rgb(icon_color(icon)) == rgb(get_heating_state_color(HeatState::Heating)));

    // The heater keeps climbing and reaches its target while covered: the state
    // color follows, and nothing restarts the pulse.
    animator.update(1800, 2000);
    CHECK_FALSE(is_pulsing(animator));
    animator.update(1000, 2000);
    CHECK_FALSE(is_pulsing(animator));

    animator.set_on_screen(true);
    CHECK(is_pulsing(animator));

    // Off again, then heating begins while covered: it starts on show, not before.
    animator.set_on_screen(false);
    animator.update(2000, 0);
    animator.update(1500, 2000);
    CHECK_FALSE(is_pulsing(animator));
    animator.set_on_screen(true);
    CHECK(is_pulsing(animator));

    animator.detach();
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
