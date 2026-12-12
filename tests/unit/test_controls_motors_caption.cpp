// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Controls Position card's Motion / Motors Off row: where Motors Off
// carries its label, a long translation stays whole inside the tile.

#include "ui_panel_controls.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_geometry.h"
#include "core/update_queue.h"
#include "helix/ui/text_metrics.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_is_in
#include "printer_state.h"
#include "system_settings_manager.h"

#include <cstdlib>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

class ControlsMotorsCaptionFixture : public LVGLUITestFixture {
  public:
    ControlsMotorsCaptionFixture() : panel(state(), nullptr) {}

    ~ControlsMotorsCaptionFixture() override {
        if (panel_obj) {
            panel.on_deactivate(DeactivateReason::NavigateAway);
            lv_obj_delete(panel_obj);
            panel_obj = nullptr;
        }
        helix::ui::UpdateQueue::instance().drain();
        panel.deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    void build_and_activate() {
        panel.init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "controls_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        panel.on_activate();
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        lv_obj_update_layout(test_screen());
    }

    lv_obj_t* named(lv_obj_t* root, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(root, name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    ControlsPanel panel;
    lv_obj_t* panel_obj = nullptr;
};

lv_area_t coords_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

} // namespace

TEST_CASE_METHOD(ControlsMotorsCaptionFixture,
                 "Motors Off keeps a long translation whole inside its tile at 800x480",
                 "[controls][i18n][motors]") {
    build_and_activate();
    // Russian's "Motors Off" is the longest of the shipped translations here.
    helix::SystemSettingsManager::instance().set_language("ru");
    settle();

    lv_obj_t* tile = named(panel_obj, "btn_motors");
    lv_obj_t* caption = named(tile, "home_tile_caption");
    lv_obj_t* icon = named(tile, "btn_motors_icon");
    REQUIRE_FALSE(lv_obj_is_hidden(caption));
    REQUIRE(std::string(lv_label_get_text(caption)) != "Motors Off");

    const lv_area_t box = coords_of(tile);
    const lv_area_t text = coords_of(caption);
    const lv_area_t glyph = coords_of(icon);
    CHECK(lv_area_is_in(&text, &box, 0));
    CHECK(lv_area_is_in(&glyph, &box, 0));
    // The label is one line: its box is no taller than its face's line.
    const lv_font_t* face = lv_obj_get_style_text_font(caption, LV_PART_MAIN);
    CHECK(lv_area_get_height(&text) <= lv_font_get_line_height(face));
    // The label's own text fits its width, so nothing is cut at either end.
    lv_point_t size;
    lv_text_get_size(&size, lv_label_get_text(caption), face, 0, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    CHECK(size.x <= lv_area_get_width(&text));
}

TEST_CASE_METHOD(ControlsMotorsCaptionFixture,
                 "Motion and Motors Off split the row evenly where the caption fits its half",
                 "[controls][i18n][motors]") {
    build_and_activate();
    const int32_t motion = lv_obj_get_width(named(panel_obj, "btn_motion"));
    const int32_t motors = lv_obj_get_width(named(panel_obj, "motors_slot"));
    CHECK(std::abs(motion - motors) <= 2);

    // On the app's 800x480 content width Russian's caption is wider than its
    // half: Motors Off takes what it needs, and Motion keeps its own content.
    helix::test::ScopedGeometry app_width(724, 480);
    helix::SystemSettingsManager::instance().set_language("ru");
    settle();
    lv_obj_t* motion_btn = named(panel_obj, "btn_motion");
    lv_obj_t* motion_content = lv_obj_get_child(motion_btn, 0);
    CHECK(lv_obj_get_width(named(panel_obj, "motors_slot")) > lv_obj_get_width(motion_btn));
    CHECK(lv_obj_get_content_width(motion_btn) >= lv_obj_get_width(motion_content));
    lv_obj_t* caption = named(named(panel_obj, "btn_motors"), "home_tile_caption");
    CHECK(lv_obj_get_height(caption) <=
          lv_font_get_line_height(lv_obj_get_style_text_font(caption, LV_PART_MAIN)));
}

TEST_CASE_METHOD(ControlsMotorsCaptionFixture,
                 "Motion drops its icon, never its label, where the label cannot fit beside it",
                 "[controls][i18n][motors]") {
    helix::test::ScopedGeometry tiny(480, 320);
    build_and_activate();
    lv_obj_t* button = named(panel_obj, "btn_motion");
    lv_obj_t* icon = named(button, "btn_motion_icon");
    lv_obj_t* label = named(button, "btn_motion_label");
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

TEST_CASE_METHOD(ControlsMotorsCaptionFixture,
                 "a calibration tile wraps a long caption inside the tile at 480x272",
                 "[controls][i18n][calib-grid]") {
    helix::test::ScopedGeometry micro(480, 272);
    build_and_activate();
    lv_obj_t* tile = named(panel_obj, "btn_bed_mesh");
    lv_obj_t* caption = named(tile, "home_tile_caption");
    REQUIRE_FALSE(lv_obj_is_hidden(caption));
    // A caption longer than any shipped one still lies inside the tile, wrapped.
    lv_label_set_text(caption, "Maillage du plateau et vis de réglage");
    lv_obj_update_layout(test_screen());
    REQUIRE(helix::ui::label_width(caption) > lv_obj_get_content_width(tile));

    // The caption lies inside the tile, on more than one line.
    lv_area_t box;
    lv_area_t text;
    lv_obj_get_coords(tile, &box);
    lv_obj_get_coords(caption, &text);
    CHECK(lv_area_is_in(&text, &box, 0));
    const lv_font_t* face = lv_obj_get_style_text_font(caption, LV_PART_MAIN);
    CHECK(lv_obj_get_height(caption) > lv_font_get_line_height(face));
}
