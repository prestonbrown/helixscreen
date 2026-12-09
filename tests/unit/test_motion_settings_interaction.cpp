// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Motion settings overlay: what a speed slider drag, a keypad entry,
// the layout and Z-style dropdowns and the Reset button store.

#include "ui_component_keypad.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_settings_motion.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/keypad_reset_key.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "settings_manager.h"

#include <array>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct MotionInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    MotionInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        auto& s = SettingsManager::instance();
        s.set_jog_speed_xy(6000);
        s.set_jog_speed_z(600);
        s.reset_jog_distances();
        s.set_bed_map_clearance_mm(5);
        s.set_motion_layout(MotionLayout::Pad);
        s.set_z_movement_style(ZMovementStyle::AUTO);

        helix::settings::show_motion_settings_overlay();
        pump(4, 50);
        ui_keypad_init(lv_screen_active());
    }

    ~MotionInteractionFixture() {
        ui_keypad_hide();
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    void pump(int rounds, int ms) {
        for (int i = 0; i < rounds; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(ms);
        }
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    void drag_slider_to(const char* name, int pos) {
        lv_obj_t* s = named(name);
        lv_slider_set_value(s, pos, LV_ANIM_OFF);
        lv_obj_send_event(s, LV_EVENT_VALUE_CHANGED, nullptr);
    }

    void enter(const char* field, std::initializer_list<const char*> keys) {
        helix::test::keypad_open_from(field);
        REQUIRE(ui_keypad_is_visible());
        lv_obj_t* keypad = named("keypad_panel");
        for (const char* key : keys) {
            lv_obj_t* k = lv_obj_find_by_name(keypad, key);
            REQUIRE(k != nullptr);
            lv_obj_send_event(k, LV_EVENT_CLICKED, nullptr);
        }
        lv_xml_get_event_cb(nullptr, "on_keypad_confirm")(nullptr);
        pump(4, 100);
    }

    void pick(const char* row, uint32_t index) {
        lv_obj_t* dd = lv_obj_find_by_name(named(row), "dropdown");
        REQUIRE(dd != nullptr);
        lv_dropdown_set_selected(dd, index);
        lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(MotionInteractionFixture,
                 "Motion: an XY speed drag is stored in mm/min once the drag settles",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    drag_slider_to("jog_speed_xy_slider", 200);
    pump(1, 20);
    // The write waits for the burst to end.
    CHECK(SettingsManager::instance().get_jog_speed_xy() == 6000);

    pump(5, 100);
    CHECK(SettingsManager::instance().get_jog_speed_xy() == 12000);
    CHECK(SettingsManager::instance().get_jog_speed_z() == 600);
}

TEST_CASE_METHOD(MotionInteractionFixture,
                 "Motion: a Z speed drag still pending when the overlay closes is stored",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    drag_slider_to("jog_speed_z_slider", 30);
    REQUIRE(SettingsManager::instance().get_jog_speed_z() == 600);

    NavigationManager::instance().go_back();
    pump(2, 20);

    CHECK(SettingsManager::instance().get_jog_speed_z() == 1800);
    CHECK(SettingsManager::instance().get_jog_speed_xy() == 6000);
}

TEST_CASE_METHOD(MotionInteractionFixture,
                 "Motion: a typed step distance is stored for its own ring and mode only",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    const float coarse_inner = SettingsManager::instance().get_jog_distance(JogMode::Coarse, false);
    const float fine_outer = SettingsManager::instance().get_jog_distance(JogMode::Fine, true);

    enter("fine_inner_row", {"btn_0", "btn_dot", "btn_5"});

    auto& s = SettingsManager::instance();
    CHECK(s.get_jog_distance(JogMode::Fine, false) == Catch::Approx(0.5f));
    CHECK(s.get_jog_distance(JogMode::Fine, true) == fine_outer);
    CHECK(s.get_jog_distance(JogMode::Coarse, false) == coarse_inner);
}

TEST_CASE_METHOD(MotionInteractionFixture, "Motion: a typed bed clearance is stored in mm",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    enter("bed_map_clearance_row", {"btn_1", "btn_2"});

    CHECK(SettingsManager::instance().get_bed_map_clearance_mm() == 12);
}

TEST_CASE_METHOD(MotionInteractionFixture,
                 "Motion: a typed speed moves the slider and is stored after the debounce",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    enter("jog_speed_xy_field", {"btn_1", "btn_5", "btn_0"});
    pump(5, 100);

    CHECK(lv_slider_get_value(named("jog_speed_xy_slider")) == 150);
    CHECK(SettingsManager::instance().get_jog_speed_xy() == 9000);
}

TEST_CASE_METHOD(MotionInteractionFixture,
                 "Motion: Reset Distances restores the shipped steps only after the confirmation",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    auto& s = SettingsManager::instance();
    const float shipped = SettingsManager::get_jog_distance_default(JogMode::Fine, false);
    enter("fine_inner_row", {"btn_0", "btn_dot", "btn_5"});
    REQUIRE(s.get_jog_distance(JogMode::Fine, false) != Catch::Approx(shipped));

    lv_obj_send_event(named("reset_distances_btn"), LV_EVENT_CLICKED, nullptr);
    pump(2, 50);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    CHECK(s.get_jog_distance(JogMode::Fine, false) != Catch::Approx(shipped));

    lv_obj_t* confirm = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(confirm != nullptr);
    lv_obj_send_event(confirm, LV_EVENT_CLICKED, nullptr);
    pump(2, 50);

    CHECK(s.get_jog_distance(JogMode::Fine, false) == Catch::Approx(shipped));
}

TEST_CASE_METHOD(MotionInteractionFixture, "Motion: cancelling Reset Distances keeps the steps",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    auto& s = SettingsManager::instance();
    enter("fine_inner_row", {"btn_0", "btn_dot", "btn_5"});

    lv_obj_send_event(named("reset_distances_btn"), LV_EVENT_CLICKED, nullptr);
    pump(2, 50);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* cancel = lv_obj_find_by_name(dialog, "btn_secondary");
    REQUIRE(cancel != nullptr);
    lv_obj_send_event(cancel, LV_EVENT_CLICKED, nullptr);
    pump(2, 50);

    CHECK(s.get_jog_distance(JogMode::Fine, false) == Catch::Approx(0.5f));
}

TEST_CASE_METHOD(MotionInteractionFixture,
                 "Motion: the layout and Z-movement dropdowns store the picked entry",
                 "[motion_settings][ui_interaction][panel_interaction]") {
    pick("row_motion_layout", 3);
    CHECK(static_cast<int>(SettingsManager::instance().get_motion_layout()) == 3);

    pick("row_z_movement_style", 2);
    CHECK(SettingsManager::instance().get_z_movement_style() == ZMovementStyle::NOZZLE_MOVES);
}
