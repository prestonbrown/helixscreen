// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_callback_helpers.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"

#include <spdlog/spdlog.h>

#include <stdexcept>

#include "../catch_amalgamated.hpp"

// Table lambdas: the exception guard and the event readers

TEST_CASE_METHOD(LVGLTestFixture, "a throwing lambda entry logs its callback name and returns",
                 "[callback_helpers]") {
    register_xml_callbacks({
        {"test_cb_throwing_entry",
         [](lv_event_t*) { throw std::runtime_error("boom from the handler"); }},
    });
    lv_obj_t* btn = lv_obj_create(test_screen());
    lv_obj_add_event_cb(btn, lv_xml_get_event_cb(nullptr, "test_cb_throwing_entry"),
                        LV_EVENT_CLICKED, nullptr);

    helix::LogCapture log;
    REQUIRE_NOTHROW(lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr));
    CHECK(log.has_line_with({"test_cb_throwing_entry", "boom from the handler"}));
}
