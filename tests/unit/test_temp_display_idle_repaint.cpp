// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_temp_display_idle_repaint.cpp
 * @brief A heater reading re-sent unchanged repaints nothing.
 *
 * Status re-notifies every reading on each frame so the graphs keep sampling, so a label
 * that repaints for each one keeps an idle screen redrawing, and screen sharing
 * re-encoding it.
 */

#include "ui_temp_display.h"

#include "../test_fixtures.h"
#include "../test_helpers/invalidation_count.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include "../catch_amalgamated.hpp"

using helix::test::invalidations_during;

TEST_CASE_METHOD(XMLTestFixture, "temp_display: a reading re-sent unchanged repaints nothing",
                 "[temp_display][idle_repaint]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 300, 80);
    const char* attrs[] = {"bind_current", "extruder_temp", "bind_target", "extruder_target",
                           "show_target",  "true",          nullptr};
    auto* display = static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(display != nullptr);

    lv_subject_t* target = state().temperature_state().get_active_extruder_target_subject();
    lv_subject_t* current = state().temperature_state().get_active_extruder_temp_subject();
    lv_subject_set_int(target, 2050);
    lv_subject_set_int(current, 2050);

    // What status does on every frame for a heater holding steady.
    CHECK(invalidations_during(display, [&] { lv_subject_notify(current); }) == 0);
    // Sensor jitter that the shown "205" does not resolve.
    CHECK(invalidations_during(display, [&] { lv_subject_set_int(current, 2052); }) == 0);
    // A reading that moves the text still repaints.
    CHECK(invalidations_during(display, [&] { lv_subject_set_int(current, 2071); }) > 0);
}
