// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_fonts.h"
#include "ui_temp_display.h"

#include "../test_fixtures.h"
#include "../test_helpers/invalidation_count.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix/ui/text_metrics.h"
#include "lvgl_test_fixture.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "system_settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::test::invalidations_during;
using helix::ui::UpdateQueue;

// align_current="true" puts stacked temp_displays' separators at one x.
//
// Each case pairs aligned displays against unaligned ones bound to the same
// subjects, so the attribute is what lines the separators up rather than the
// readings happening to share a width.

namespace {

// ui_temp_display_create_cb() creates its labels in a fixed order:
// current (0), separator (1), target (2), unit (3).
constexpr int kCurrentChild = 0;
constexpr int kSeparatorChild = 1;

lv_obj_t* create_display(lv_obj_t* parent, const char* current, const char* target,
                         const char* align) {
    const char* attrs[] = {
        "bind_current", current,         "bind_target", target,  "show_target", "true", "size",
        "md",           "align_current", align,         "align", "top_left",    nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "temp_display", attrs));
}

int32_t separator_x(lv_obj_t* display) {
    lv_obj_t* separator = lv_obj_get_child(display, kSeparatorChild);
    REQUIRE(separator != nullptr);
    return lv_obj_get_x(separator);
}

int32_t current_width(lv_obj_t* display) {
    return lv_obj_get_width(lv_obj_get_child(display, kCurrentChild));
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "align_current lines separators up across readings",
                 "[temp_display][align_current]") {
    lv_obj_t* column = lv_obj_create(test_screen());
    lv_obj_set_size(column, 400, 300);
    lv_obj_set_flex_flow(column, LV_FLEX_FLOW_COLUMN);

    lv_obj_t* nozzle = create_display(column, "extruder_temp", "extruder_target", "true");
    lv_obj_t* bed = create_display(column, "bed_temp", "bed_target", "true");
    lv_obj_t* nozzle_plain = create_display(column, "extruder_temp", "extruder_target", "false");
    lv_obj_t* bed_plain = create_display(column, "bed_temp", "bed_target", "false");
    REQUIRE(nozzle != nullptr);
    REQUIRE(bed != nullptr);
    REQUIRE(nozzle_plain != nullptr);
    REQUIRE(bed_plain != nullptr);

    auto& temps = state().temperature_state();
    // "220" against "55.0": a three-digit reading beside a decimal one.
    lv_subject_set_int(temps.get_active_extruder_temp_subject(), 2200);
    lv_subject_set_int(temps.get_active_extruder_target_subject(), 2200);
    lv_subject_set_int(temps.get_bed_temp_subject(), 550);
    lv_subject_set_int(temps.get_bed_target_subject(), 550);
    UpdateQueue::instance().drain();
    lv_obj_update_layout(column);

    REQUIRE(separator_x(nozzle_plain) != separator_x(bed_plain));
    CHECK(separator_x(nozzle) == separator_x(bed));
    CHECK(current_width(nozzle) == current_width(bed));

    lv_obj_t* label = lv_obj_get_child(nozzle, kCurrentChild);
    CHECK(lv_obj_get_style_text_align(label, LV_PART_MAIN) == LV_TEXT_ALIGN_RIGHT);
    // Wide enough for the widest reading, so a 3-digit and a decimal value both fit.
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    CHECK(current_width(nozzle) >= helix::ui::text_width("00.0", font, 0));
    CHECK(current_width(nozzle) >= helix::ui::text_width("000", font, 0));
}

// Deleting a temp_display detaches every observer from its bound subjects.
//
// The widget's child labels observe external subjects. Those observers must be
// removed before the widget's owned subjects are deinited, or a later notify on
// the external subject walks freed memory.

/**
 * Helper: count observers on a subject by walking its linked list.
 * LVGL does not expose a public observer count API, so we inspect
 * the internal subs_ll linked list directly.
 */
static int count_subject_observers(lv_subject_t* subject) {
    int count = 0;
    void* node = lv_ll_get_head(&subject->subs_ll);
    while (node != nullptr) {
        count++;
        node = lv_ll_get_next(&subject->subs_ll, node);
    }
    return count;
}

TEST_CASE_METHOD(LVGLTestFixture, "external subject has no observers after temp_display deletion",
                 "[temp_display]") {
    // Register the temp_display custom widget
    ui_temp_display_init();

    // Create an external integer subject simulating a temperature value
    helix::Subject current_temp_subject;
    current_temp_subject.init_int(0);

    // Register it as a global XML subject so temp_display can find it via bind_current
    lv_xml_register_subject(nullptr, "test_current_temp", &current_temp_subject);

    // Create a container to hold the temp_display widget
    lv_obj_t* container = lv_obj_create(test_screen());

    // Create temp_display with bind_current pointing to our external subject
    const char* attrs[] = {"bind_current", "test_current_temp", nullptr};
    lv_obj_t* td = static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(td != nullptr);

    // Verify the external subject has at least one observer (from temp_display binding)
    REQUIRE(count_subject_observers(&current_temp_subject) > 0);

    // Delete the container (which deletes the temp_display and all children)
    lv_obj_delete(container);

    // After deletion, the external subject should have zero observers remaining
    CHECK(count_subject_observers(&current_temp_subject) == 0);

    // Clean up the external subject
}

// hide_target_when_off="true" shows the "/ target" portion only while a target is set.
//
// The home-screen heater tiles (panel_widget_temperature.xml and its bed /
// chamber siblings) want the target visible during a heat-up and gone once the
// heater is off — an idle tile reading "23.5 / —°C" spends a permanent third of
// its width on a placeholder. Control surfaces keep show_target="true", where
// the "—" is meaningful ("this heater is off"), so the two modes must stay
// distinguishable: every assertion below is paired against a show_target="true"
// widget bound to the SAME subjects, which is what proves hide_target_when_off
// is doing the hiding rather than some unrelated visibility rule.

namespace {

// ui_temp_display_create_cb() creates its labels in a fixed order:
// current (0), separator (1), target (2), unit (3). Indices 1 and 2 exist only
// when show_target is enabled at all.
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

// A heater reading re-sent unchanged repaints nothing.
//
// Status re-notifies every reading on each frame so the graphs keep sampling, so a label
// that repaints for each one keeps an idle screen redrawing, and screen sharing
// re-encoding it.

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

// trailing_target="true" reads "205.3°C / 210°", and "/ Off" with the
//        heater off: the form every heater row reads in.

namespace {

/// Every visible label of @p display, in order, joined. The gap after the separator
/// is its right margin, so the joined text reads "205°C /210°".
std::string shown_text(lv_obj_t* display) {
    std::string out;
    for (uint32_t i = 0; i < lv_obj_get_child_count(display); ++i) {
        lv_obj_t* label = lv_obj_get_child(display, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(label)) {
            out += lv_label_get_text(label);
        }
    }
    return out;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "trailing_target reads the reading, then the target or Off",
                 "[temp_display][heater_row]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    const char* attrs[] = {"bind_current",    "extruder_temp", "bind_target",
                           "extruder_target", "show_target",   "true",
                           "trailing_target", "true",          nullptr};
    auto* display = static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(display != nullptr);

    lv_subject_t* target_subj = state().temperature_state().get_active_extruder_target_subject();
    lv_subject_t* current_subj = state().temperature_state().get_active_extruder_temp_subject();
    auto settle = [&](int current_deci, int target_deci) {
        lv_subject_set_int(target_subj, target_deci);
        lv_subject_set_int(current_subj, current_deci);
        UpdateQueue::instance().drain();
    };

    SECTION("heater off: the target reads Off, never a dash") {
        settle(277, 0);
        CHECK(shown_text(display) == "27.7°C /Off");
    }

    SECTION("a language switch re-translates Off in place") {
        settle(277, 0);
        helix::SystemSettingsManager::instance().set_language("de");
        UpdateQueue::instance().drain();
        const std::string off = lv_tr("Off");
        REQUIRE(off != "Off");
        CHECK(shown_text(display) == "27.7°C /" + off);
    }

    SECTION("target set: the target follows its subject in whole degrees") {
        settle(2053, 2100);
        CHECK(shown_text(display) == "205°C /210°");
        settle(853, 2100);
        CHECK(shown_text(display) == "85.3°C /210°");
    }
}
