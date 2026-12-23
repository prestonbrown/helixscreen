// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Controls panel captions in long languages: each stays inside its tile or row.

#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/scoped_geometry.h"
#include "controls_panel_fixture.h"
#include "helix/ui/text_metrics.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_is_in
#include "printer_fan_state.h"
#include "printer_state.h"
#include "system_settings_manager.h"
#include "temperature_sensor_manager.h"

#include <cstdlib>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

using helix::sensors::TemperatureSensorManager;

class ControlsCaptionFixture : public ControlsPanelFixture {
  public:
    ControlsCaptionFixture() {
        auto& tsm = TemperatureSensorManager::instance();
        tsm.deinit_subjects();
        tsm.init_subjects();
    }

    ~ControlsCaptionFixture() override {
        TemperatureSensorManager::instance().discover({});
        TemperatureSensorManager::instance().deinit_subjects();
    }
};

lv_area_t coords_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

int32_t line_height_of(lv_obj_t* label) {
    return lv_font_get_line_height(lv_obj_get_style_text_font(label, LV_PART_MAIN));
}

void check_even_split(ControlsCaptionFixture& fx) {
    const int32_t motion = lv_obj_get_width(fx.named("btn_motion"));
    const int32_t motors = lv_obj_get_width(fx.named("motors_slot"));
    CHECK(std::abs(motion - motors) <= 2);
}

void check_motors_whole(ControlsCaptionFixture& fx) {
    lv_obj_t* tile = fx.named("btn_motors");
    lv_obj_t* caption = fx.named("home_tile_caption", tile);
    REQUIRE_FALSE(lv_obj_is_hidden(caption));
    REQUIRE(std::string(lv_label_get_text(caption)) != "Motors Off");

    const lv_area_t box = coords_of(tile);
    const lv_area_t text = coords_of(caption);
    const lv_area_t glyph = coords_of(fx.named("btn_motors_icon", tile));
    CHECK(lv_area_is_in(&text, &box, 0));
    CHECK(lv_area_is_in(&glyph, &box, 0));
    // One line, and the label's own text fits its width.
    CHECK(lv_area_get_height(&text) <= line_height_of(caption));
    CHECK(helix::ui::label_width(caption) <= lv_area_get_width(&text));
}

// The caption is wider than its half: Motors Off takes what it needs, and Motion
// keeps its own content.
void check_motors_widens(ControlsCaptionFixture& fx) {
    lv_obj_t* motion = fx.named("btn_motion");
    CHECK(lv_obj_get_width(fx.named("motors_slot")) > lv_obj_get_width(motion));
    CHECK(lv_obj_get_content_width(motion) >= lv_obj_get_width(lv_obj_get_child(motion, 0)));
    lv_obj_t* caption = fx.named("home_tile_caption", fx.named("btn_motors"));
    CHECK(lv_obj_get_height(caption) <= line_height_of(caption));
}

// A caption longer than any shipped one still lies inside its tile, wrapped.
void check_calib_wraps(ControlsCaptionFixture& fx) {
    lv_obj_t* tile = fx.named("btn_bed_mesh");
    lv_obj_t* caption = fx.named("home_tile_caption", tile);
    REQUIRE_FALSE(lv_obj_is_hidden(caption));
    lv_label_set_text(caption, "Maillage du plateau et vis de réglage");
    lv_obj_update_layout(fx.panel_obj);
    REQUIRE(helix::ui::label_width(caption) > lv_obj_get_content_width(tile));

    const lv_area_t box = coords_of(tile);
    const lv_area_t text = coords_of(caption);
    CHECK(lv_area_is_in(&text, &box, 0));
    CHECK(lv_obj_get_height(caption) > line_height_of(caption));
}

void check_qgl_quick(ControlsCaptionFixture& fx) {
    lv_obj_t* quick = fx.named("btn_qgl_quick");
    lv_obj_t* label = lv_obj_get_child_by_type(quick, 0, &lv_label_class);
    REQUIRE(label != nullptr);
    CHECK(helix::ui::label_width(label) <= lv_obj_get_content_width(quick));
}

void check_fan_speed_word(ControlsCaptionFixture& fx) {
    lv_obj_t* row = lv_obj_get_child(fx.named("secondary_fans_list"), 0);
    lv_obj_t* speed = fx.named("fan_speed_label", row);
    REQUIRE(std::string(lv_label_get_text(speed)) != "Off");
    const lv_area_t s = coords_of(speed);
    CHECK(coords_of(fx.named("fan_name_label", row)).x2 < s.x1);
    CHECK(s.x2 < coords_of(fx.named("fan_indicator", row)).x1);
}

void check_more_sensors(ControlsCaptionFixture& fx) {
    lv_obj_t* chevron = lv_obj_get_child(fx.named("secondary_temps_list"), -1);
    CHECK(coords_of(fx.named("more_sensors_label")).x2 < coords_of(chevron).x1);
}

} // namespace

TEST_CASE_METHOD(ControlsCaptionFixture, "Controls captions stay whole in long languages",
                 "[controls][i18n][motors][calib-grid][fans][more-sensors][slow]") {
    struct Row {
        const char* name;
        int w, h;
        const char* language;
        void (*check)(ControlsCaptionFixture&);
    };
    const Row row =
        GENERATE(Row{"even split where it fits", 800, 480, "en", check_even_split},
                 Row{"Motors Off whole", 800, 480, "ru", check_motors_whole},
                 Row{"Motors Off wider than its half", 724, 480, "ru", check_motors_widens},
                 Row{"calibration tile wraps", 480, 272, "en", check_calib_wraps},
                 Row{"QGL quick action", 480, 272, "es", check_qgl_quick},
                 Row{"fan speed word clear of its icon", 480, 320, "pt", check_fan_speed_word},
                 Row{"more sensors short of its chevron", 480, 320, "fr", check_more_sensors});
    INFO(row.name);
    state().fan_state().init_fans({"fan", "fan_generic exhaust", "heater_fan hotend_fan"});
    TemperatureSensorManager::instance().discover(
        helix::test::discovery_of({"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi",
                                   "temperature_fan exhaust_fan"}));
    std::optional<helix::test::ScopedGeometry> geometry;
    if (row.w != 800) {
        geometry.emplace(row.w, row.h);
    }
    // The dense 480x272 dashboard is the landscape MICRO tier.
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int bp_before = lv_subject_get_int(bp);
    if (row.h == 272) {
        lv_subject_set_int(bp, 0);
    }

    build_and_activate();
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_has_qgl"), 1);
    helix::SystemSettingsManager::instance().set_language(row.language);
    settle();
    row.check(*this);
    lv_subject_set_int(bp, bp_before);
}

TEST_CASE_METHOD(ControlsCaptionFixture,
                 "Motion drops its icon, never its label, where the label cannot fit beside it",
                 "[controls][i18n][motors]") {
    helix::test::ScopedGeometry tiny(480, 320);
    build_and_activate();
    lv_obj_t* button = named("btn_motion");
    lv_obj_t* icon = named("btn_motion_icon", button);
    lv_obj_t* label = named("btn_motion_label", button);
    auto label_inside = [&]() {
        lv_area_t box;
        lv_area_t text;
        lv_obj_get_coords(button, &box);
        lv_obj_get_coords(label, &text);
        return lv_area_is_in(&text, &box, 0);
    };

    // English fits beside the icon.
    CHECK_FALSE(lv_obj_is_hidden(icon));
    CHECK(label_inside());

    // French's label does not, so the icon goes and the label stays whole.
    helix::SystemSettingsManager::instance().set_language("fr");
    settle();
    REQUIRE(std::string(lv_label_get_text(label)) != "Motion");
    CHECK(lv_obj_is_hidden(icon));
    CHECK(label_inside());
}
