// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Connection page's API Key row. Row callbacks are checked for every settings
// page in test_settings_page_rows.cpp.

#include "ui_panel_settings.h"
#include "ui_settings_connection.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

struct ConnectionCallbacksFixture : LVGLUITestFixture {
    lv_obj_t* root_ = nullptr;
    lv_obj_t* panel_stub_ = nullptr;
    helix::Config* config_ = helix::Config::get_instance();

    ConnectionCallbacksFixture() {
        SettingsManager::instance().init_subjects();
        auto& panel = get_global_settings_panel();
        panel.init_subjects();
        panel_stub_ = lv_obj_create(test_screen());
        panel.setup(panel_stub_, test_screen());

        auto& overlay = helix::settings::get_connection_settings_overlay();
        overlay.init_subjects();
        overlay.register_callbacks();
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "settings_connection_overlay", nullptr));
        REQUIRE(root_ != nullptr);
        overlay.on_activate();
        process_lvgl(5);
    }

    ~ConnectionCallbacksFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        if (panel_stub_ && helix::test::widget_in_tree(panel_stub_)) {
            lv_obj_delete(panel_stub_);
        }
        helix::ui::UpdateQueue::instance().drain();
        get_global_settings_panel().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(ConnectionCallbacksFixture,
                 "Connection page: the API Key row says whether a key is set, never the key",
                 "[settings][connection_callbacks][api-key]") {
    const std::string key_path = config_->df() + "moonraker_api_key";
    const nlohmann::json* before = config_->try_get_json(key_path);
    const nlohmann::json saved = before ? *before : nlohmann::json(false);
    lv_obj_t* row = lv_obj_find_by_name(root_, "row_printer_api_key");
    REQUIRE(row != nullptr);
    lv_obj_t* description = lv_obj_find_by_name(row, "status");
    REQUIRE(description != nullptr);

    config_->set(key_path, false);
    helix::settings::get_connection_settings_overlay().on_activate();
    const std::string unset_text = lv_label_get_text(description);
    CHECK_FALSE(unset_text.empty());

    const std::string key = "0123456789abcdef0123456789abcdef";
    config_->set(key_path, key);
    helix::settings::get_connection_settings_overlay().on_activate();
    const std::string set_text = lv_label_get_text(description);
    CHECK_FALSE(set_text.empty());
    CHECK(set_text != unset_text);
    CHECK(set_text.find(key) == std::string::npos);
    CHECK(set_text.find(key.substr(0, 8)) == std::string::npos);

    config_->set(key_path, saved);
}
