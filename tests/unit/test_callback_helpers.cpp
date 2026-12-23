// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_callback_helpers.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"

#include <spdlog/spdlog.h>

#include <stdexcept>

#include "../catch_amalgamated.hpp"

// Test Callbacks (static functions matching lv_event_cb_t signature)

static int g_callback_a_count = 0;
static int g_callback_b_count = 0;

static void test_callback_a(lv_event_t* /*e*/) {
    g_callback_a_count++;
}

static void test_callback_b(lv_event_t* /*e*/) {
    g_callback_b_count++;
}

// A name registered again must bind the later handler: a first-write-wins registry hands one
// owner's widgets to another owner's callback, which reads the wrong user_data type.
TEST_CASE_METHOD(LVGLTestFixture,
                 "shared callback name: later registration wins at widget bind time",
                 "[callback_helpers][regression][bundle_SSHGTVZQ]") {
    g_callback_a_count = 0;
    g_callback_b_count = 0;

    lv_xml_register_event_cb(nullptr, "shared_click_cb", test_callback_a);
    REQUIRE(lv_xml_get_event_cb(nullptr, "shared_click_cb") == test_callback_a);

    lv_xml_register_event_cb(nullptr, "shared_click_cb", test_callback_b);

    // The XML parser does this lookup-and-bind pair when it creates a widget.
    lv_obj_t* item = lv_obj_create(test_screen());
    lv_event_cb_t bound = lv_xml_get_event_cb(nullptr, "shared_click_cb");
    REQUIRE(bound == test_callback_b);
    lv_obj_add_event_cb(item, bound, LV_EVENT_CLICKED, nullptr);

    lv_obj_send_event(item, LV_EVENT_CLICKED, nullptr);

    REQUIRE(g_callback_b_count == 1);
    REQUIRE(g_callback_a_count == 0);
}

// Table lambdas: the exception guard and the event readers

TEST_CASE_METHOD(LVGLTestFixture, "two lambda entries in one table each run their own body",
                 "[callback_helpers]") {
    static int first_hits = 0;
    static int second_hits = 0;
    first_hits = 0;
    second_hits = 0;
    register_xml_callbacks({
        {"test_cb_lambda_first", [](lv_event_t*) { ++first_hits; }},
        {"test_cb_lambda_second", [](lv_event_t*) { ++second_hits; }},
    });

    lv_obj_t* btn = lv_obj_create(test_screen());
    lv_obj_add_event_cb(btn, lv_xml_get_event_cb(nullptr, "test_cb_lambda_first"), LV_EVENT_CLICKED,
                        nullptr);
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    CHECK(first_hits == 1);
    CHECK(second_hits == 0);

    lv_obj_t* other = lv_obj_create(test_screen());
    lv_obj_add_event_cb(other, lv_xml_get_event_cb(nullptr, "test_cb_lambda_second"),
                        LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(other, LV_EVENT_CLICKED, nullptr);
    CHECK(first_hits == 1);
    CHECK(second_hits == 1);
}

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
