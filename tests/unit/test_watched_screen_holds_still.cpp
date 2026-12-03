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

#include "ui_temp_display.h"
#include "ui_temperature_utils.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/invalidation_count.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "remote_screen_settings_manager.h"
#include "ui/fan_spin_animation.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::RemoteScreenSettingsManager;
using helix::test::invalidations_during;
using helix::ui::temperature::displayed_reading_deci;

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

    // Watched: jitter holds at what was on screen; asking twice agrees.
    watch.set(true);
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
