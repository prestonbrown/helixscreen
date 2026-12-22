// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_temp_display_hide_target_when_off.cpp
 * @brief hide_target_when_off="true" shows the "/ target" portion only while a target is set.
 *
 * The home-screen heater tiles (panel_widget_temperature.xml and its bed /
 * chamber siblings) want the target visible during a heat-up and gone once the
 * heater is off — an idle tile reading "23.5 / —°C" spends a permanent third of
 * its width on a placeholder. Control surfaces keep show_target="true", where
 * the "—" is meaningful ("this heater is off"), so the two modes must stay
 * distinguishable: every assertion below is paired against a show_target="true"
 * widget bound to the SAME subjects, which is what proves hide_target_when_off
 * is doing the hiding rather than some unrelated visibility rule.
 */

#include "ui_temp_display.h"

#include "../test_fixtures.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

// ui_temp_display_create_cb() creates its labels in a fixed order:
// current (0), separator (1), target (2), unit (3). Indices 1 and 2 exist only
// when show_target is enabled at all.
constexpr int kSeparatorChild = 1;
constexpr int kTargetChild = 2;

lv_obj_t* create_display(lv_obj_t* parent, const char* show_target, const char* hide_when_off) {
    const char* attrs[] = {"bind_current",         "extruder_temp", "bind_target",
                           "extruder_target",      "show_target",   show_target,
                           "hide_target_when_off", hide_when_off,   nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "temp_display", attrs));
}

bool target_portion_hidden(lv_obj_t* display) {
    lv_obj_t* separator = lv_obj_get_child(display, kSeparatorChild);
    lv_obj_t* target = lv_obj_get_child(display, kTargetChild);
    REQUIRE(separator != nullptr);
    REQUIRE(target != nullptr);
    bool sep_hidden = lv_obj_is_hidden(separator);
    bool target_hidden = lv_obj_is_hidden(target);
    // The two move together or the readout renders a dangling " / ".
    REQUIRE(sep_hidden == target_hidden);
    return sep_hidden;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "hide_target_when_off hides the target while the heater is off",
                 "[temp_display][1267]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_t* hides_when_off = create_display(container, "true", "true");
    lv_obj_t* always = create_display(container, "true", "false");
    REQUIRE(hides_when_off != nullptr);
    REQUIRE(always != nullptr);

    lv_subject_t* target_subj = state().temperature_state().get_active_extruder_target_subject();
    lv_subject_t* current_subj = state().temperature_state().get_active_extruder_temp_subject();

    auto settle = [&](int current_deci, int target_deci) {
        lv_subject_set_int(target_subj, target_deci);
        lv_subject_set_int(current_subj, current_deci);
        UpdateQueue::instance().drain();
    };

    // Hidden before any subject update arrives: hiding only on the first update
    // would flash "/ —" for one frame on every rebuild.
    CHECK(target_portion_hidden(hides_when_off));
    CHECK_FALSE(target_portion_hidden(always));

    settle(1342, 2200);
    CHECK_FALSE(target_portion_hidden(hides_when_off));
    CHECK_FALSE(target_portion_hidden(always));

    // Cooling down with no target, the common post-print state.
    settle(2100, 0);
    CHECK(target_portion_hidden(hides_when_off));
    CHECK_FALSE(target_portion_hidden(always));
}
