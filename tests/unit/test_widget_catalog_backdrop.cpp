// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_nav_manager.h"
#include "ui_widget_catalog_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "panel_widget_config.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

std::vector<lv_obj_t*> visible_children(lv_obj_t* parent) {
    std::vector<lv_obj_t*> out;
    for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
        lv_obj_t* c = lv_obj_get_child(parent, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(c))
            out.push_back(c);
    }
    return out;
}

} // namespace

// A close and a reopen inside one queue drain: only the reopened catalog's
// backdrop may land, whatever address its overlay got.
TEST_CASE_METHOD(LVGLUITestFixture, "widget catalog: a reopen in the same drain makes one backdrop",
                 "[widget_catalog]") {
    PanelWidgetConfig config("test_widget_catalog_backdrop", *Config::get_instance());
    config.load();
    auto full_screen_children = [this] {
        int n = 0;
        lv_obj_update_layout(test_screen());
        for (lv_obj_t* c : visible_children(test_screen()))
            if (lv_obj_get_width(c) == lv_obj_get_width(test_screen()) &&
                lv_obj_get_height(c) == lv_obj_get_height(test_screen()))
                ++n;
        return n;
    };
    const int before = full_screen_children();

    WidgetCatalogOverlay::show(test_screen(), config, [](const std::string&) {});
    WidgetCatalogOverlay::close();
    WidgetCatalogOverlay::show(test_screen(), config, [](const std::string&) {});
    process_lvgl(10);

    // Three full-screen backdrops land in this sequence; the closed opening's
    // queued backdrop would make a fourth, orphaned one that nothing deletes.
    CHECK(full_screen_children() == before + 3);

    NavigationManager::instance().go_back();
    process_lvgl(10);
}
