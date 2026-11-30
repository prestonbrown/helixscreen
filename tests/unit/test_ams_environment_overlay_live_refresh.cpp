// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_environment_overlay_live_refresh.cpp
 * @brief The environment overlay's unit art glows while its unit dries.
 *
 * Live readings following the printer are covered with the zone scope in
 * test_ams_environment_overlay_zones.cpp.
 */

#include "ui_ams_environment_overlay.h"
#include "ui_dryer_halo.h"
#include "ui_unit_art.h"

#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"

#include <lvgl/lvgl.h>

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture, "The dryer page's halo breathes only while its unit dries",
                 "[ams][unit-art][glow][dryer_halo]") {
    using helix::ui::get_ams_environment_overlay;
    auto& display = DisplaySettingsManager::instance();
    const bool prev_animations = display.get_animations_enabled();
    display.set_animations_enabled(true);

    auto mock = std::make_unique<AmsBackendMock>(4);
    mock->set_ace_identity();
    mock->set_dryer_enabled(true);
    mock->set_environment_mode("dryer");
    REQUIRE(mock->start().success());
    auto* backend = mock.get();
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    auto& overlay = get_ams_environment_overlay();
    overlay.init_subjects();
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* art = lv_obj_find_by_name(root, "unit_art_picture");
    REQUIRE(art != nullptr);
    const auto& halo = overlay.dryer_halo();
    // Shown, as a push leaves it: the halo runs nothing on a hidden page.
    lv_obj_set_hidden(root, false);

    const auto drain = [this]() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
    };
    // The halo replaces the drawing's own pulsing glow on this page.
    const auto art_glow_on = [art]() {
        lv_obj_t* glow = helix::ui::unit_art_glow_obj(art);
        return glow && !lv_obj_is_hidden(glow);
    };

    overlay.on_activate();
    drain();
    CHECK_FALSE(halo.animating());
    CHECK(halo.opacity() == LV_OPA_TRANSP);

    REQUIRE(backend->start_drying(55.0f, 240, -1, 0).success());
    overlay.refresh();
    drain();
    CHECK(halo.animating());
    CHECK(halo.opacity() > LV_OPA_TRANSP);
    CHECK_FALSE(art_glow_on());

    // Animations off: drawn once, no timer.
    display.set_animations_enabled(false);
    overlay.refresh(); // the setting applies at the next publish
    drain();
    CHECK_FALSE(halo.animating());
    CHECK(halo.opacity() > LV_OPA_TRANSP);
    display.set_animations_enabled(true);
    overlay.refresh();
    drain();
    CHECK(halo.animating());

    // A hidden picture runs nothing.
    lv_obj_t* stage = lv_obj_find_by_name(root, "dryer_art_stage");
    REQUIRE(stage != nullptr);
    lv_obj_set_hidden(stage, true);
    overlay.refresh();
    drain();
    CHECK_FALSE(halo.animating());
    lv_obj_set_hidden(stage, false);
    overlay.refresh();
    drain();
    CHECK(halo.animating());

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    drain();
    CHECK_FALSE(halo.animating());
    overlay.refresh(); // select_zone() and the keypad still publish on a closed overlay
    CHECK_FALSE(halo.animating());

    overlay.on_activate();
    drain();
    REQUIRE(halo.animating());
    REQUIRE(backend->stop_drying(0).success());
    overlay.refresh();
    drain();
    CHECK_FALSE(halo.animating());
    CHECK(halo.opacity() == LV_OPA_TRANSP);

    // Destroying the widgets while drying leaves no timer behind.
    REQUIRE(backend->start_drying(55.0f, 240, -1, 0).success());
    overlay.refresh();
    drain();
    REQUIRE(halo.animating());
    lv_obj_delete(root);
    drain();
    CHECK_FALSE(halo.animating());

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    drain();
    AmsState::instance().set_backend(nullptr);
    display.set_animations_enabled(prev_animations);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "With no loaded material the dryer fields follow the shown preset",
                 "[ams][dryer]") {
    using helix::ui::get_ams_environment_overlay;
    auto mock = std::make_unique<AmsBackendMock>(4);
    mock->set_ace_identity();
    mock->set_dryer_enabled(true);
    mock->set_environment_mode("dryer");
    REQUIRE(mock->start().success());
    for (int i = 0; i < 4; ++i) {
        SlotInfo empty = mock->get_slot_info(i);
        empty.material.clear();
        REQUIRE(mock->apply_user_edit(i, empty).success());
    }
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    auto& overlay = get_ams_environment_overlay();
    overlay.init_subjects();
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "preset_dropdown");
    lv_obj_t* temp = lv_obj_find_by_name(root, "temp_input");
    REQUIRE(dropdown != nullptr);
    REQUIRE(temp != nullptr);
    const auto shown_preset = [dropdown]() {
        char buf[64];
        lv_dropdown_get_selected_str(dropdown, buf, sizeof(buf));
        return std::string(buf);
    };
    const auto temp_text = [temp]() { return std::string(lv_textarea_get_text(temp)); };

    overlay.on_activate();
    overlay.refresh();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_dropdown_get_option_count(dropdown) > 1);
    // "PLA · 45°C · 4h": the field holds the same temperature the label names.
    CHECK(shown_preset().find(" " + temp_text()) != std::string::npos);

    // A refresh keeps the preset the user picked.
    lv_dropdown_set_selected(dropdown, 1);
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    overlay.refresh();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_dropdown_get_selected(dropdown) == 1);
    CHECK(shown_preset().find(" " + temp_text()) != std::string::npos);

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    AmsState::instance().clear_backends();
}
