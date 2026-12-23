// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_watched_screen_holds_still.cpp
 * @brief While a remote viewer watches, fan icons stop spinning and temperature
 *        readouts hold through sensor jitter; with nobody watching, both behave as
 *        they always have.
 *
 * Screen sharing sends the viewer a new picture for every repaint, so a spinning
 * icon or a flickering tenth keeps it at its frame-rate cap.
 */

#include "ui_heater_icon_binder.h"
#include "ui_temp_display.h"
#include "ui_temperature_utils.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/invalidation_count.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "heater_type.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "remote_screen_settings_manager.h"
#include "ui/fan_spin_animation.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::RemoteScreenSettingsManager;

using helix::ui::HeaterIconBinder;

namespace {

/// Sets whether a viewer watches, and clears it when the test ends.
struct Watch {
    explicit Watch(bool on) {
        set(on);
    }
    ~Watch() {
        set(false);
    }
    void set(bool on) {
        RemoteScreenSettingsManager::instance().set_viewer_watching(on);
    }
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "viewer leaving: nothing observing a reading hears it",
                 "[remote_viewer]") {
    int notifies = 0;
    const auto count = [](lv_observer_t* o, lv_subject_t*) {
        ++*static_cast<int*>(lv_observer_get_user_data(o));
    };
    lv_observer_t* bed = lv_subject_add_observer(state().temperature_state().get_bed_temp_subject(),
                                                 count, &notifies);
    lv_observer_t* chamber = lv_subject_add_observer(
        state().temperature_state().get_chamber_temp_subject(), count, &notifies);
    // A readout held on the chamber, so leaving has something to show again.
    lv_obj_t* container = lv_obj_create(test_screen());
    const char* attrs[] = {"bind_current", "chamber_temp", nullptr};
    auto* display = static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(display != nullptr);
    lv_obj_t* reading = lv_obj_get_child(display, 0);
    lv_subject_t* chamber_temp = state().temperature_state().get_chamber_temp_subject();
    lv_subject_set_int(chamber_temp, 300);
    Watch watch(true);
    lv_subject_notify(chamber_temp);
    lv_subject_set_int(chamber_temp, 302);
    REQUIRE(std::string(lv_label_get_text(reading)) == "30.0");

    notifies = 0;
    watch.set(false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(std::string(lv_label_get_text(reading)) == "30.2");
    CHECK(notifies == 0);
    lv_observer_delete(bed);
    lv_observer_delete(chamber);
    lv_obj_delete(container);
}

TEST_CASE_METHOD(
    XMLTestFixture,
    "temp_display: a readout bound to a mirror catches up with no change at the source",
    "[temp_display][remote_viewer]") {
    // A widget's own copy of a reading, set only on change (as the thermistor widget's).
    // Static: its XML name stays registered after the case.
    static helix::Subject mirror;
    if (mirror.is_live()) {
        lv_subject_set_int(&mirror, 412);
    } else {
        mirror.init_int(412);
    }
    lv_xml_register_subject(nullptr, "test_watched_mirror_temp", mirror.get());
    lv_obj_t* container = lv_obj_create(test_screen());
    const char* attrs[] = {"bind_current", "test_watched_mirror_temp", nullptr};
    auto* display = static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(display != nullptr);
    lv_obj_t* reading = lv_obj_get_child(display, 0);
    REQUIRE(std::string(lv_label_get_text(reading)) == "41.2");

    Watch watch(true);
    lv_subject_notify(&mirror);       // the first frame the viewer sees
    lv_subject_set_int(&mirror, 414); // inside the hold
    REQUIRE(std::string(lv_label_get_text(reading)) == "41.2");

    watch.set(false);
    CHECK(std::string(lv_label_get_text(reading)) == "41.4");
    lv_obj_delete(container);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "heater icon: while watched it classifies the held reading the label shows",
                 "[heater_binder][remote_viewer]") {
    lv_obj_t* root = lv_obj_create(test_screen());
    const char* name = HeaterIconBinder::default_icon_name(HeaterType::Bed);
    lv_obj_t* icon = lv_obj_create(root);
    lv_obj_set_name(icon, name);
    lv_subject_t* bed = state().temperature_state().get_bed_temp_subject();
    lv_subject_set_int(state().temperature_state().get_bed_target_subject(), 600);
    // Below 100C, where the readout shows tenths: just inside the at-temperature band.
    lv_subject_set_int(bed, 581);
    Watch watch(false);

    HeaterIconBinder binder;
    REQUIRE(binder.bind(root, state(), HeaterType::Bed));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const lv_color_t at_temp = lv_obj_get_style_text_color(icon, LV_PART_MAIN);

    // Nobody watching: 0.2 lower, just outside the band, reads as heating.
    lv_subject_set_int(bed, 579);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const lv_color_t below = lv_obj_get_style_text_color(icon, LV_PART_MAIN);
    REQUIRE_FALSE(lv_color_eq(below, at_temp));

    // Watched: the label holds 58.1, and the icon beside it agrees.
    lv_subject_set_int(bed, 581);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    watch.set(true);
    lv_subject_notify(bed); // the first frame the viewer sees
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_subject_set_int(bed, 579);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_color_eq(lv_obj_get_style_text_color(icon, LV_PART_MAIN), at_temp));

    // The viewer leaves with no new reading: the icon classifies the raw 57.9 again.
    watch.set(false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_color_eq(lv_obj_get_style_text_color(icon, LV_PART_MAIN), below));
    binder.unbind();
}
