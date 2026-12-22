// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_context_menu_kind_tag.cpp
 * @brief ContextMenu::active_as<T>() resolves the live menu without RTTI.
 *
 * XML callbacks downcast through it, so the menu on screen answers to its own
 * type and not to a sibling's.
 */

#include "ui_ams_context_menu.h"
#include "ui_ams_selector_menu.h"
#include "ui_context_menu.h"
#include "ui_printer_switch_menu.h"

#include "../test_fixtures.h"
#include "ams_state.h"
#include "helix_type_tag.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Two menus that differ only in type. Both render the AMS card because it is the
// component the other base-class tests already register; nothing here depends on
// its contents, only on which C++ object the base's active() is pointing at.
class MenuAlpha : public helix::ui::ContextMenu {
    HELIX_CONTEXT_MENU_KIND(MenuAlpha)

  protected:
    const char* xml_component_name() const override {
        return "ams_context_menu";
    }
};

class MenuBeta : public helix::ui::ContextMenu {
    HELIX_CONTEXT_MENU_KIND(MenuBeta)

  protected:
    const char* xml_component_name() const override {
        return "ams_context_menu";
    }
};

void show(helix::ui::ContextMenu& menu, lv_obj_t* screen) {
    menu.set_click_point({100, 100});
    REQUIRE(menu.show_near_widget(screen, 0, screen));
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "context menu: active_as resolves the live menu by kind",
                 "[ui][context_menu][type_tag]") {
    REQUIRE(register_component("ams_context_menu"));
    AmsState::instance().init_subjects(true);

    using helix::ui::ContextMenu;

    SECTION("the live menu answers to its own type and not to a sibling's") {
        MenuAlpha alpha;
        show(alpha, test_screen());

        CHECK(ContextMenu::active() == &alpha);
        CHECK(ContextMenu::active_as<MenuAlpha>() == &alpha);
        CHECK(ContextMenu::active_as<MenuBeta>() == nullptr);

        alpha.hide();
        process_lvgl(50);
        CHECK(ContextMenu::active_as<MenuAlpha>() == nullptr);
    }

    SECTION("raising the sibling flips which type resolves") {
        MenuAlpha alpha;
        show(alpha, test_screen());
        alpha.hide();

        // Raised before the outgoing backdrop's deferred delete lands; that delete
        // must spare it.
        MenuBeta beta;
        show(beta, test_screen());
        process_lvgl(50);

        CHECK(ContextMenu::active_as<MenuBeta>() == &beta);
        CHECK(ContextMenu::active_as<MenuAlpha>() == nullptr);

        beta.hide();
        process_lvgl(50);
    }

    SECTION("a backdrop deleted without hide() leaves no active menu") {
        MenuAlpha alpha;
        show(alpha, test_screen());
        REQUIRE(ContextMenu::active() == &alpha);

        lv_obj_delete(lv_obj_get_child(test_screen(), -1));

        CHECK(ContextMenu::active() == nullptr);
        CHECK_FALSE(alpha.is_visible());
    }
}
