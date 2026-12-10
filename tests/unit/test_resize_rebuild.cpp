// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_resize_rebuild.cpp
 * @brief A runtime resize rebuilds the views it would leave stale (#1214)
 *
 * Widgets keep the tokens they were built with. A resize across a tier rebuilds
 * the shown panel and closed overlays once nothing is in use, and every other
 * main panel the next time it is shown; a resize inside a tier rebuilds nothing.
 */

#include "ui_effects.h"
#include "ui_key_nav.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_panel_base.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "layout_manager.h"
#include "lvgl/src/themes/lv_theme_private.h"
#include "overlay_base.h"
#include "theme_manager.h"

#include <cstdlib>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::PanelId;

namespace {

class CountingPanel : public PanelBase {
  public:
    CountingPanel(helix::PrinterState& state, MoonrakerAPI* api) : PanelBase(state, api) {
        subjects_initialized_ = true;
    }

    void init_subjects() override {}

    const char* get_name() const override {
        return "CountingPanel";
    }

    const char* get_xml_component_name() const override {
        return "resize_rebuild_panel";
    }

    void on_activate() override {
        ++activations;
    }
    bool rebuild_safe() const override {
        return safe;
    }

    int activations = 0;
    bool safe = true;
};

class RebuiltOverlay : public OverlayBase {
  public:
    void init_subjects() override {
        subjects_initialized_ = true;
    }

    lv_obj_t* create(lv_obj_t* parent) override {
        parent_screen_ = parent;
        overlay_root_ = lv_obj_create(parent);
        lv_obj_set_hidden(overlay_root_, true);
        return overlay_root_;
    }

    const char* get_name() const override {
        return "RebuiltOverlay";
    }
    // A closed overlay that keeps its tree is the one these rebuilds reach.
    bool destroy_on_close() const override {
        return false;
    }
    bool rebuild_safe() const override {
        return true;
    }
    void on_ui_destroyed() override {
        ++trees_destroyed;
    }

    int trees_destroyed = 0;
};

void count_event(lv_event_t* e) {
    ++*static_cast<int*>(lv_event_get_user_data(e));
}

/// An open view a user has worked in: a scrolled list, a typed field, a focused
/// button, and two lists that share a name.
class WorkedOverlay : public OverlayBase {
  public:
    void init_subjects() override {
        subjects_initialized_ = true;
    }

    lv_obj_t* create(lv_obj_t* parent) override {
        parent_screen_ = parent;
        overlay_root_ = lv_obj_create(parent);
        lv_obj_set_size(overlay_root_, 300, 300);
        lv_obj_set_name(overlay_root_, "worked_root");
        for (const char* name : {"worked_list", "worked_dup", "worked_dup"}) {
            lv_obj_t* list = lv_obj_create(overlay_root_);
            lv_obj_set_name(list, name);
            lv_obj_set_size(list, 100, 50);
            lv_obj_t* tall = lv_obj_create(list);
            lv_obj_set_size(tall, 50, 400);
        }
        lv_obj_t* field = lv_textarea_create(overlay_root_);
        lv_obj_set_name(field, "worked_field");
        field_edits = 0;
        lv_obj_add_event_cb(field, count_event, LV_EVENT_VALUE_CHANGED, &field_edits);
        lv_obj_t* button = lv_button_create(overlay_root_);
        lv_obj_set_name(button, "worked_button");
        lv_obj_set_hidden(overlay_root_, true);
        return overlay_root_;
    }

    const char* get_name() const override {
        return "WorkedOverlay";
    }
    bool rebuild_safe() const override {
        return safe;
    }

    bool safe = true;
    int field_edits = 0; ///< VALUE_CHANGED events the current tree's field has had
};

/// Two main panels, Home shown, built from one stub component.
class ResizeRebuildFixture : public MoonrakerTestFixture {
  protected:
    CountingPanel home{state(), &api()};
    CountingPanel controls{state(), &api()};
    lv_obj_t* panels[kUiPanelCount] = {nullptr};

    ResizeRebuildFixture() {
        lv_xml_register_component_from_data(
            "resize_rebuild_panel",
            "<component><view extends=\"lv_obj\" width=\"100\" height=\"100\"/></component>");
        auto& nav = NavigationManager::instance();
        nav.init();
        for (PanelId id : {PanelId::Home, PanelId::Controls}) {
            panels[static_cast<int>(id)] = static_cast<lv_obj_t*>(
                lv_xml_create(test_screen(), "resize_rebuild_panel", nullptr));
        }
        lv_obj_set_hidden(panels[static_cast<int>(PanelId::Controls)], true);
        nav.set_panels(panels);
        home.setup(panels[static_cast<int>(PanelId::Home)], test_screen());
        controls.setup(panels[static_cast<int>(PanelId::Controls)], test_screen());
        nav.register_panel_instance(PanelId::Home, &home);
        nav.register_panel_instance(PanelId::Controls, &controls);
    }

    ~ResizeRebuildFixture() override {
        auto& nav = NavigationManager::instance();
        nav.set_active(PanelId::Home);
        nav.register_panel_instance(PanelId::Home, nullptr);
        nav.register_panel_instance(PanelId::Controls, nullptr);
        lv_obj_t* null_panels[kUiPanelCount] = {nullptr};
        nav.set_panels(null_panels);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(50);
        nav.deinit_subjects();
    }

    lv_obj_t* shown_home() {
        return NavigationManager::instance().get_panel_widget(PanelId::Home);
    }
};

class KeptModal : public Modal {
  public:
    const char* get_name() const override {
        return "KeptModal";
    }
    const char* component_name() const override {
        return "resize_rebuild_panel";
    }
    void on_hide() override {
        ++hides;
    }

    int hides = 0;
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a resize reports moved tokens only across a tier",
                 "[resize][theme][1214]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    theme_manager_refresh_layout_constants(disp);

    {
        // Same tiers on every ladder: only the overlay widths follow the pixels.
        ScopedResolution nudged(disp, 820, 490);
        CHECK_FALSE(theme_manager_refresh_layout_constants(disp));
    }
    CHECK_FALSE(theme_manager_refresh_layout_constants(disp));

    {
        // Breakpoints unchanged: only nav_width's own ladder steps up.
        ScopedResolution wider(disp, 1000, 480);
        CHECK(theme_manager_refresh_layout_constants(disp));
    }
    CHECK(theme_manager_refresh_layout_constants(disp));

    // Labels without a font of their own follow the theme's, which moves with the
    // tier. Nothing else of LVGL's default theme moves, though a light/dark switch
    // since startup left it behind the active mode.
    const lv_font_t* theme_font = lv_theme_get_font_normal(test_screen());
    const lv_theme_t* base = lv_theme_default_get();
    REQUIRE(base != nullptr);
    const uint32_t base_flags = base->flags;
    const lv_color_t base_primary = base->color_primary;
    theme_manager_toggle_dark_mode();
    {
        ScopedResolution micro(disp, 480, 272);
        CHECK(theme_manager_refresh_layout_constants(disp));
        CHECK_FALSE(theme_manager_refresh_layout_constants(disp));
        CHECK(lv_theme_get_font_normal(test_screen()) != theme_font);
        CHECK(base->flags == base_flags);
        CHECK(lv_color_eq(base->color_primary, base_primary));
    }
    CHECK(theme_manager_refresh_layout_constants(disp));
    CHECK(lv_theme_get_font_normal(test_screen()) == theme_font);
    theme_manager_toggle_dark_mode();
}

TEST_CASE_METHOD(ResizeRebuildFixture,
                 "a layout change waits for an open modal, then rebuilds; a hidden panel "
                 "rebuilds once, when shown",
                 "[resize][navigation][1214]") {
    auto& nav = NavigationManager::instance();
    KeptModal modal;
    REQUIRE(modal.show(test_screen()));
    const int activations = home.activations;

    nav.rebuild_for_layout_change(helix::LayoutChange::Restyle);
    process_lvgl(600);

    // The modal's owner is neither rebuilt nor deactivated, so its confirm still answers.
    CHECK(shown_home() == panels[static_cast<int>(PanelId::Home)]);
    CHECK(home.activations == activations);
    CHECK(modal.hides == 0);

    modal.hide();
    process_lvgl(600);
    CHECK(shown_home() != panels[static_cast<int>(PanelId::Home)]);
    lv_obj_t* hidden_before = nav.get_panel_widget(PanelId::Controls);
    CHECK(hidden_before == panels[static_cast<int>(PanelId::Controls)]);
    CHECK(controls.activations == 0);

    nav.set_active(PanelId::Controls);
    lv_obj_t* shown = nav.get_panel_widget(PanelId::Controls);
    CHECK(shown != hidden_before);
    CHECK(controls.get_panel() == shown);
    CHECK_FALSE(lv_obj_is_hidden(shown));
    CHECK(controls.activations == 1);

    // Rebuilt once: showing it again keeps the same tree.
    nav.set_active(PanelId::Home);
    nav.set_active(PanelId::Controls);
    CHECK(nav.get_panel_widget(PanelId::Controls) == shown);
}

TEST_CASE_METHOD(ResizeRebuildFixture,
                 "a layout change waits for an open overlay and for its close animation",
                 "[resize][navigation][1214]") {
    auto& nav = NavigationManager::instance();
    RebuiltOverlay overlay;
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* open_root = overlay.get_root();

    nav.rebuild_for_layout_change(helix::LayoutChange::Restyle);
    process_lvgl(600);
    // A running measurement in the open overlay is left alone.
    CHECK(overlay.get_root() == open_root);
    CHECK(shown_home() == panels[static_cast<int>(PanelId::Home)]);

    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(nav.is_panel_in_stack(open_root));
    // Stands in for the slide-out, whose completion retires the overlay.
    lv_anim_t slide;
    lv_anim_init(&slide);
    lv_anim_set_var(&slide, open_root);
    lv_anim_set_values(&slide, 0, 100);
    lv_anim_set_duration(&slide, 400);
    lv_anim_set_exec_cb(&slide, [](void*, int32_t) {});
    lv_anim_start(&slide);
    process_lvgl(300);
    CHECK(overlay.get_root() == open_root);

    process_lvgl(600);
    CHECK(overlay.get_root() != open_root);
    CHECK(shown_home() != panels[static_cast<int>(PanelId::Home)]);
}

TEST_CASE_METHOD(ResizeRebuildFixture, "a layout change waits while text is being typed",
                 "[resize][navigation][1214]") {
    auto& keyboard = KeyboardManager::instance();
    keyboard.reset();
    keyboard.init(test_screen());
    lv_obj_t* field = lv_textarea_create(shown_home());
    keyboard.register_textarea(field);
    keyboard.show(field);
    REQUIRE(keyboard.is_visible());

    NavigationManager::instance().rebuild_for_layout_change(helix::LayoutChange::Restyle);
    process_lvgl(600);
    CHECK(shown_home() == panels[static_cast<int>(PanelId::Home)]);

    keyboard.hide();
    process_lvgl(600);
    CHECK(shown_home() != panels[static_cast<int>(PanelId::Home)]);
    keyboard.reset();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ResizeRebuildFixture,
                 "a hot-reload rebuild keeps the chrome above the rebuilt overlay",
                 "[resize][navigation][hot-reload][1214]") {
    auto& nav = NavigationManager::instance();
    lv_obj_t* chrome = lv_obj_create(test_screen());
    helix::ui::add_always_on_top(chrome);
    RebuiltOverlay overlay;
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* overlay_before = overlay.get_root();

    nav.rebuild_active_views();

    // The chrome (the E-stop) stays over the rebuilt overlay.
    REQUIRE(overlay.get_root() != overlay_before);
    CHECK(lv_obj_get_index(chrome) > lv_obj_get_index(overlay.get_root()));

    helix::ui::remove_always_on_top(chrome);
    lv_obj_delete(chrome);
    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ResizeRebuildFixture,
                 "a rotation rebuilds the open overlay in place and leaves the panel under it "
                 "inactive",
                 "[resize][navigation][runtime-rotation]") {
    auto& nav = NavigationManager::instance();
    RebuiltOverlay overlay;
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* open_root = overlay.get_root();
    REQUIRE(nav.is_panel_in_stack(open_root));
    const int activations = home.activations;

    nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
    process_lvgl(600);

    lv_obj_t* rebuilt = overlay.get_root();
    REQUIRE(rebuilt != open_root);
    // The subclass forgets the widgets it cached from the old tree.
    CHECK(overlay.trees_destroyed == 1);
    CHECK(nav.is_panel_in_stack(rebuilt));
    CHECK_FALSE(nav.is_panel_in_stack(open_root));
    CHECK_FALSE(lv_obj_is_hidden(rebuilt));
    // The panel under it is rebuilt too, but stays covered and inactive.
    CHECK(shown_home() != panels[static_cast<int>(PanelId::Home)]);
    CHECK(home.activations == activations);

    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(600);
}

TEST_CASE_METHOD(ResizeRebuildFixture,
                 "a rotation still waits for a modal, the keyboard and a busy view",
                 "[resize][navigation][runtime-rotation]") {
    auto& nav = NavigationManager::instance();
    WorkedOverlay overlay;
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* open_root = overlay.get_root();

    SECTION("a modal") {
        KeptModal modal;
        REQUIRE(modal.show(test_screen()));
        nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
        process_lvgl(600);
        CHECK(overlay.get_root() == open_root);
        modal.hide();
    }
    SECTION("the keyboard") {
        auto& keyboard = KeyboardManager::instance();
        keyboard.reset();
        keyboard.init(test_screen());
        lv_obj_t* field = lv_obj_find_by_name(open_root, "worked_field");
        REQUIRE(field != nullptr);
        keyboard.register_textarea(field);
        keyboard.show(field);
        REQUIRE(keyboard.is_visible());
        nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
        process_lvgl(600);
        CHECK(overlay.get_root() == open_root);
        keyboard.hide();
        process_lvgl(600);
        keyboard.reset();
        helix::ui::UpdateQueue::instance().drain();
    }
    SECTION("an open view that does not say it is rebuild-safe") {
        overlay.safe = false;
        nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
        process_lvgl(600);
        CHECK(overlay.get_root() == open_root);
        overlay.safe = true;
    }

    process_lvgl(600);
    CHECK(overlay.get_root() != open_root);

    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(600);
}

TEST_CASE_METHOD(ResizeRebuildFixture,
                 "a rotation waits for an open view with no lifecycle and for an unsafe main panel",
                 "[resize][navigation][runtime-rotation]") {
    auto& nav = NavigationManager::instance();

    SECTION("a raw stack entry such as the numeric keypad") {
        RebuiltOverlay overlay;
        REQUIRE(overlay.show(test_screen()));
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_t* open_root = overlay.get_root();
        lv_obj_t* keypad = lv_obj_create(test_screen());
        nav.register_overlay_instance(keypad, nullptr);
        nav.push_overlay(keypad);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(600);
        REQUIRE(nav.is_panel_in_stack(keypad));

        nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
        process_lvgl(600);
        CHECK(overlay.get_root() == open_root);

        nav.go_back();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(1200);
        CHECK(overlay.get_root() != open_root);

        nav.go_back();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(600);
    }
    SECTION("the main panel") {
        home.safe = false;
        nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
        process_lvgl(600);
        CHECK(shown_home() == panels[static_cast<int>(PanelId::Home)]);

        home.safe = true;
        process_lvgl(600);
        CHECK(shown_home() != panels[static_cast<int>(PanelId::Home)]);
    }
}

TEST_CASE_METHOD(ResizeRebuildFixture, "a press held on an open view is let go by its rebuild",
                 "[resize][navigation][runtime-rotation]") {
    auto& nav = NavigationManager::instance();
    helix_test::ScopedPointerIndev indev;
    WorkedOverlay overlay;
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(600);
    lv_obj_t* open_root = overlay.get_root();
    lv_obj_t* button = lv_obj_find_by_name(open_root, "worked_button");
    REQUIRE(button != nullptr);
    lv_obj_update_layout(open_root);
    lv_area_t area;
    lv_obj_get_coords(button, &area);
    indev.press((area.x1 + area.x2) / 2, (area.y1 + area.y2) / 2);
    REQUIRE(indev.indev()->pointer.act_obj == button);

    // The rebuild runs at once: nothing holds it.
    nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
    REQUIRE(overlay.get_root() != open_root);
    CHECK(indev.indev()->pointer.act_obj != button);

    indev.release((area.x1 + area.x2) / 2, (area.y1 + area.y2) / 2);
    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(600);
}

TEST_CASE_METHOD(ResizeRebuildFixture,
                 "a rotation keeps an open view's scroll, typed text and focus by widget name",
                 "[resize][navigation][runtime-rotation]") {
    auto& nav = NavigationManager::instance();
    auto& keynav = helix::ui::KeyNavigator::instance();
    WorkedOverlay overlay;
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* open_root = overlay.get_root();
    lv_obj_update_layout(open_root);

    lv_obj_t* list = lv_obj_find_by_name(open_root, "worked_list");
    lv_obj_t* dup = lv_obj_find_by_name(open_root, "worked_dup");
    lv_obj_t* field = lv_obj_find_by_name(open_root, "worked_field");
    lv_obj_t* button = lv_obj_find_by_name(open_root, "worked_button");
    REQUIRE((list && dup && field && button));
    lv_obj_scroll_to_y(list, 40, LV_ANIM_OFF);
    lv_obj_scroll_to_y(dup, 30, LV_ANIM_OFF);
    REQUIRE(lv_obj_get_scroll_y(list) == 40);
    REQUIRE(lv_obj_get_scroll_y(dup) == 30);
    lv_textarea_set_text(field, "printer-lan");
    keynav.remember_focus(open_root, button);

    nav.rebuild_for_layout_change(helix::LayoutChange::Rotation);
    process_lvgl(600);

    lv_obj_t* rebuilt = overlay.get_root();
    REQUIRE(rebuilt != open_root);
    lv_obj_t* new_list = lv_obj_find_by_name(rebuilt, "worked_list");
    lv_obj_t* new_field = lv_obj_find_by_name(rebuilt, "worked_field");
    lv_obj_t* new_button = lv_obj_find_by_name(rebuilt, "worked_button");
    REQUIRE((new_list && new_field && new_button));
    CHECK(lv_obj_get_scroll_y(new_list) == 40);
    CHECK(std::string(lv_textarea_get_text(new_field)) == "printer-lan");
    // Putting the text back is no edit: a search box does not search again.
    CHECK(overlay.field_edits == 0);
    CHECK(keynav.remembered_focus(rebuilt) == new_button);
    // A shared name cannot say which widget it was, so neither twin is scrolled.
    for (uint32_t i = 0; i < lv_obj_get_child_count(rebuilt); ++i) {
        lv_obj_t* child = lv_obj_get_child(rebuilt, i);
        const char* name = lv_obj_get_name(child);
        if (name && std::string(name) == "worked_dup") {
            CHECK(lv_obj_get_scroll_y(child) == 0);
        }
    }

    nav.go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(600);
}

TEST_CASE_METHOD(XMLTestFixture, "a built widget sized by a style token follows a token change",
                 "[resize][theme][runtime-rotation]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    theme_manager_refresh_layout_constants(disp);
    lv_xml_register_component_from_data(
        "resize_token_strip", "<component><styles><style name=\"strip\" width=\"#nav_width\"/>"
                              "</styles><view extends=\"lv_obj\" height=\"40\">"
                              "<style name=\"strip\"/></view></component>");
    auto* strip =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "resize_token_strip", nullptr));
    REQUIRE(strip != nullptr);
    lv_obj_update_layout(strip);
    const std::string before = lv_xml_get_const(nullptr, "nav_width");
    CHECK(lv_obj_get_width(strip) == std::atoi(before.c_str()));

    {
        // nav_width's own ladder steps up here (see the tier test above).
        ScopedResolution wider(disp, 1000, 480);
        REQUIRE(theme_manager_refresh_layout_constants(disp));
        const std::string after = lv_xml_get_const(nullptr, "nav_width");
        REQUIRE(after != before);
        lv_obj_update_layout(strip);
        CHECK(lv_obj_get_width(strip) == std::atoi(after.c_str()));
    }
    theme_manager_refresh_layout_constants(disp);
    lv_obj_delete(strip);
    lv_xml_component_unregister("resize_token_strip");
}
