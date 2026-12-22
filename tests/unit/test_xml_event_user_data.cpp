// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// An empty user_data is what a component prop left at its "" default produces.
//
// TEST_MIRROR_OK: exercises the XML engine in lib/helix-xml, which ships no header under include/

#include "../lvgl_ui_test_fixture.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

int g_calls = 0;
const void* g_user_data = reinterpret_cast<const void*>(0x1);

void record_user_data(lv_event_t* e) {
    ++g_calls;
    g_user_data = lv_event_get_user_data(e);
}

lv_obj_t* make_button(const char* component, const char* user_data_attr) {
    lv_xml_register_event_cb(nullptr, "test_record_user_data", record_user_data);
    const std::string xml =
        std::string("<component><view extends=\"lv_button\">"
                    "<event_cb trigger=\"clicked\" callback=\"test_record_user_data\" ") +
        user_data_attr + "/></view></component>";
    lv_xml_register_component_from_data(component, xml.c_str());
    return static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), component, nullptr));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "event_cb: user_data reaches the callback as its string, NULL when empty",
                 "[xml][event_cb]") {
    lv_obj_t* empty = make_button("test_empty_user_data_btn", "user_data=\"\"");
    REQUIRE(empty != nullptr);
    lv_obj_send_event(empty, LV_EVENT_CLICKED, nullptr);
    REQUIRE(g_calls == 1);
    CHECK(g_user_data == nullptr);

    lv_obj_t* named = make_button("test_named_user_data_btn", "user_data=\"go:3\"");
    REQUIRE(named != nullptr);
    lv_obj_send_event(named, LV_EVENT_CLICKED, nullptr);
    REQUIRE(g_calls == 2);
    REQUIRE(g_user_data != nullptr);
    CHECK(std::string(static_cast<const char*>(g_user_data)) == "go:3");
}
