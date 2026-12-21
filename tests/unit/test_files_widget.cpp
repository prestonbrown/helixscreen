// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_obj_flags.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl/lvgl.h"
#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/files_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

class FilesTileFixture : public LVGLUITestFixture {
  public:
    FilesTileFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        auto& nav = NavigationManager::instance();
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        for (auto id : {PanelId::Home, PanelId::PrintSelect})
            panels[static_cast<int>(id)] = lv_obj_create(test_screen());
        nav.set_panels(panels);
        nav.set_active(PanelId::Home);
        drain();
        // The app's own registration list is what wires the tile's tap.
        init_widget_registrations();
    }

    ~FilesTileFixture() override {
        auto& nav = NavigationManager::instance();
        nav.set_active(PanelId::Home);
        drain();
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        nav.set_panels(panels);
        drain();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(FilesTileFixture, "Files tile opens the print files panel",
                 "[panel_widget][files_tile]") {
    // Built the way the manager builds a compact tile on the main page.
    FilesWidget widget("files");
    auto* tile = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), widget.get_component_name().c_str(), widget.xml_attrs()));
    REQUIRE(tile != nullptr);
    helix::ui::obj_set_flags(tile, kPanelWidgetTileFlag, true);
    widget.attach_tile(tile, test_screen());
    widget.set_page_placement(0, false);
    widget.notify_size_changed(2, 2, 160, 160);
    drain();
    REQUIRE_FALSE(full_page_for(kFilesFunction).has_value());
    lv_obj_t* button = lv_obj_find_by_name(tile, "files_button_home");
    REQUIRE(button != nullptr);
    REQUIRE(NavigationManager::instance().get_active() == PanelId::Home);

    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
    drain();

    CHECK(NavigationManager::instance().get_active() == PanelId::PrintSelect);
    widget.detach_tile();
}
