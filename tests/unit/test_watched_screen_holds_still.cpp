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
#include "../test_helpers/update_queue_test_access.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "remote_screen_settings_manager.h"
#include "ui/fan_spin_animation.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::RemoteScreenSettingsManager;
using helix::test::invalidations_during;
using helix::ui::HeaterIconBinder;
using helix::ui::temperature::displayed_reading_deci;

namespace {

/// Sets whether a viewer watches, and clears it when the test ends.
struct Watch {
    explicit Watch(bool on) {
        RemoteScreenSettingsManager::instance().init_subjects(); // as the app does at startup
        set(on);
    }
    ~Watch() {
        set(false);
    }
    void set(bool on) {
        RemoteScreenSettingsManager::instance().set_viewer_watching(on);
    }
};

int32_t icon_angle(lv_obj_t* icon) {
    return lv_obj_get_style_transform_rotation(icon, LV_PART_MAIN);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "fan spin: turns with nobody watching, holds still while watched",
                 "[fan_spin][remote_viewer]") {
    lv_obj_t* icon = lv_label_create(test_screen());
    lv_label_set_text(icon, "F");
    Watch watch(false);

    helix::ui::fan_spin_anim_cb(icon, 900);
    CHECK(icon_angle(icon) == 900);
    helix::ui::fan_spin_anim_cb(icon, 1800);
    CHECK(icon_angle(icon) == 1800);

    // A viewer arrives mid-spin: the icon goes upright and stays there.
    watch.set(true);
    helix::ui::fan_spin_anim_cb(icon, 2700);
    CHECK(icon_angle(icon) == 0);
    CHECK(invalidations_during(icon, [&] {
              helix::ui::fan_spin_anim_cb(icon, 3000);
              helix::ui::fan_spin_anim_cb(icon, 600);
          }) == 0);
    CHECK(icon_angle(icon) == 0);

    // The viewer leaves: the next animation step turns it again.
    watch.set(false);
    helix::ui::fan_spin_anim_cb(icon, 1200);
    CHECK(icon_angle(icon) == 1200);
}

TEST_CASE("readout hold: the rule keeps a reading within 0.3C of what is shown",
          "[temp_display][remote_viewer]") {
    using helix::ui::temperature::held_reading_deci;
    CHECK(held_reading_deci(600, 600) == 600);
    CHECK(held_reading_deci(600, 603) == 600);
    CHECK(held_reading_deci(600, 597) == 600);
    CHECK(held_reading_deci(600, 604) == 604);
    CHECK(held_reading_deci(600, 596) == 596);
}

TEST_CASE_METHOD(LVGLTestFixture, "readout hold: only while watched, and per heater",
                 "[temp_display][remote_viewer]") {
    lv_subject_t bed{};
    lv_subject_init_int(&bed, 600);
    lv_subject_t nozzle{};
    lv_subject_init_int(&nozzle, 2050);
    Watch watch(false);

    // Nobody watching: every reading shows as it is.
    CHECK(displayed_reading_deci(&bed) == 600);
    CHECK(displayed_reading_deci(&nozzle) == 2050);
    lv_subject_set_int(&bed, 601);
    CHECK(displayed_reading_deci(&bed) == 601);
    lv_subject_set_int(&bed, 599);
    CHECK(displayed_reading_deci(&bed) == 599);

    // Watched: the first reading the viewer sees anchors the hold, and jitter stays
    // there; asking twice agrees.
    watch.set(true);
    CHECK(displayed_reading_deci(&bed) == 599);
    CHECK(displayed_reading_deci(&nozzle) == 2050);
    lv_subject_set_int(&bed, 601);
    CHECK(displayed_reading_deci(&bed) == 599);
    CHECK(displayed_reading_deci(&bed) == 599);
    lv_subject_set_int(&bed, 602);
    CHECK(displayed_reading_deci(&bed) == 599);
    // Another heater holds on its own value.
    lv_subject_set_int(&nozzle, 2052);
    CHECK(displayed_reading_deci(&nozzle) == 2050);
    // A real move shows.
    lv_subject_set_int(&bed, 610);
    CHECK(displayed_reading_deci(&bed) == 610);
    lv_subject_set_int(&bed, 608);
    CHECK(displayed_reading_deci(&bed) == 610);

    // The viewer leaves: the next reading shows unfiltered.
    watch.set(false);
    CHECK(displayed_reading_deci(&bed) == 608);
    lv_subject_set_int(&bed, 609);
    CHECK(displayed_reading_deci(&bed) == 609);

    CHECK(displayed_reading_deci(nullptr) == 0);
    lv_subject_deinit(&nozzle);
    lv_subject_deinit(&bed);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "temp_display: jitter repaints nothing while watched, as before otherwise",
                 "[temp_display][remote_viewer]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 300, 80);
    const char* attrs[] = {"bind_current", "bed_temp", "bind_target", "bed_target",
                           "show_target",  "true",     nullptr};
    auto* display = static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(display != nullptr);
    lv_obj_t* reading = lv_obj_get_child(display, 0);
    REQUIRE(reading != nullptr);

    lv_subject_t* target = state().temperature_state().get_bed_target_subject();
    lv_subject_t* current = state().temperature_state().get_bed_temp_subject();
    lv_subject_set_int(target, 600);
    lv_subject_set_int(current, 600);
    Watch watch(false);

    SECTION("nobody watching: a tenth of jitter shows") {
        CHECK(invalidations_during(display, [&] { lv_subject_set_int(current, 601); }) > 0);
        CHECK(std::string(lv_label_get_text(reading)) == "60.1");
    }
    SECTION("watched: jitter leaves the readout alone, a real move shows, and leaving resumes") {
        watch.set(true);
        lv_subject_notify(current); // the next status frame, at the reading on screen
        CHECK(invalidations_during(display, [&] {
                  lv_subject_set_int(current, 601);
                  lv_subject_set_int(current, 598);
                  lv_subject_set_int(current, 602);
              }) == 0);
        CHECK(std::string(lv_label_get_text(reading)) == "60.0");
        lv_subject_set_int(current, 607);
        CHECK(std::string(lv_label_get_text(reading)) == "60.7");

        watch.set(false);
        lv_subject_set_int(current, 606);
        CHECK(std::string(lv_label_get_text(reading)) == "60.6");
    }
}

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
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK(std::string(lv_label_get_text(reading)) == "30.2");
    CHECK(notifies == 0);
    lv_observer_remove(bed);
    lv_observer_remove(chamber);
    lv_obj_delete(container);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "temp_display: when the viewer leaves, a held readout shows the reading at once",
                 "[temp_display][remote_viewer]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 300, 80);
    const char* attrs[] = {"bind_current", "chamber_temp", nullptr};
    auto* display = static_cast<lv_obj_t*>(lv_xml_create(container, "temp_display", attrs));
    REQUIRE(display != nullptr);
    lv_obj_t* reading = lv_obj_get_child(display, 0);
    lv_subject_t* chamber = state().temperature_state().get_chamber_temp_subject();
    lv_subject_set_int(chamber, 243);
    REQUIRE(std::string(lv_label_get_text(reading)) == "24.3");

    Watch watch(true);
    lv_subject_notify(chamber);       // the first frame the viewer sees
    lv_subject_set_int(chamber, 246); // crept up under the viewer, inside the hold
    REQUIRE(std::string(lv_label_get_text(reading)) == "24.3");

    // The chamber does not notify again; the readout still has to catch up.
    watch.set(false);
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK(std::string(lv_label_get_text(reading)) == "24.6");
}

TEST_CASE_METHOD(
    XMLTestFixture,
    "temp_display: a readout bound to a mirror catches up with no change at the source",
    "[temp_display][remote_viewer]") {
    // A widget's own copy of a reading, set only on change (as the thermistor widget's).
    // Static: its XML name stays registered after the case.
    static lv_subject_t mirror{};
    if (mirror.type == LV_SUBJECT_TYPE_INT) {
        lv_subject_set_int(&mirror, 412);
    } else {
        lv_subject_init_int(&mirror, 412);
    }
    lv_xml_register_subject(nullptr, "test_watched_mirror_temp", &mirror);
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
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    const lv_color_t at_temp = lv_obj_get_style_text_color(icon, LV_PART_MAIN);

    // Nobody watching: 0.2 lower, just outside the band, reads as heating.
    lv_subject_set_int(bed, 579);
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    const lv_color_t below = lv_obj_get_style_text_color(icon, LV_PART_MAIN);
    REQUIRE_FALSE(lv_color_eq(below, at_temp));

    // Watched: the label holds 58.1, and the icon beside it agrees.
    lv_subject_set_int(bed, 581);
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    watch.set(true);
    lv_subject_notify(bed); // the first frame the viewer sees
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    lv_subject_set_int(bed, 579);
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK(lv_color_eq(lv_obj_get_style_text_color(icon, LV_PART_MAIN), at_temp));

    // The viewer leaves with no new reading: the icon classifies the raw 57.9 again.
    watch.set(false);
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK(lv_color_eq(lv_obj_get_style_text_color(icon, LV_PART_MAIN), below));
    binder.unbind();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "readout hold: a subject set up again starts from its own reading",
                 "[temp_display][remote_viewer]") {
    lv_subject_t bed{};
    lv_subject_init_int(&bed, 600);
    Watch watch(false);
    CHECK(displayed_reading_deci(&bed) == 600);
    watch.set(true);
    REQUIRE(displayed_reading_deci(&bed) == 600);
    lv_subject_set_int(&bed, 602);
    REQUIRE(displayed_reading_deci(&bed) == 600);

    // Torn down and made again at the same address: nothing of the old hold survives.
    lv_subject_deinit(&bed);
    lv_subject_init_int(&bed, 602);
    CHECK(displayed_reading_deci(&bed) == 602);
    lv_subject_deinit(&bed);
}
