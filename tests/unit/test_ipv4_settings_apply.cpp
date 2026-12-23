// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ipv4_settings_apply.cpp
 * @brief IPv4 settings' Apply in the header: its tap reaches the form check.
 */

#include "ui_nav_manager.h"
#include "ui_overlay_ipv4_settings.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../ui_test_utils.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "runtime_config.h"

#include <array>
#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

bool shown(lv_obj_t* obj) {
    for (lv_obj_t* p = obj; p != nullptr; p = lv_obj_get_parent(p)) {
        if (lv_obj_is_hidden(p)) {
            return false;
        }
    }
    return true;
}

class Ipv4ApplyFixture : public LVGLUITestFixture {
  protected:
    ScopedRuntimeConfig scoped_config_;

    Ipv4ApplyFixture() {
        get_runtime_config()->test_mode = true;
        get_runtime_config()->use_real_wifi = false;
        get_runtime_config()->use_real_ethernet = false;
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
    }

    ~Ipv4ApplyFixture() override {
        UITest::cleanup();
        close();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    void close() {
        for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
            lv_obj_delete(orphan);
        }
        settle();
    }

    lv_obj_t* find(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    lv_subject_t* subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return s;
    }

    /// Opens the Ethernet form and waits for the mock's settings to load.
    void open_form() {
        settings::get_ipv4_settings_overlay().open(lv_screen_active(), net::Ipv4Link::Ethernet,
                                                   "192.168.1.50");
        settle();
        REQUIRE(wait_until([this] { return lv_subject_get_int(subject("ipv4_busy")) == 0; }));
        settle();
        lv_obj_update_layout(lv_screen_active());
        UITest::init(lv_screen_active());
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(Ipv4ApplyFixture, "IPv4 Apply in the header is shown and its tap checks the form",
                 "[ipv4][save_header]") {
    open_form();
    lv_obj_t* apply = find("ipv4_apply_btn");
    CHECK(shown(apply));
    CHECK(shown(find("ipv4_dhcp_btn")));

    // A malformed address: the tap reaches the form check, which names it.
    lv_subject_set_string(subject("ipv4_address"), "999.1.1.1");
    REQUIRE(std::string(lv_subject_get_string(subject("ipv4_error"))).empty());
    REQUIRE(UITest::click(apply));
    settle();
    CHECK_FALSE(std::string(lv_subject_get_string(subject("ipv4_error"))).empty());
}
