// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: the code under test is the XML engine in lib/helix-xml, which is not under
// include/ or src/; the test drives it through the real engine build.

/**
 * @file test_xml_subject_events.cpp
 * @brief The XML write events (<subject_*_event>) change a subject declared in
 *        the same component when their widget is triggered.
 *
 * These live here rather than in lib/helix-xml/tests because that suite builds
 * standalone against pristine upstream LVGL; the events are exercised through
 * the application's own engine build instead.
 */

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

constexpr const char* kComponent = "test_subject_events_host";

struct SubjectEventFixture : public XMLTestFixture {
    lv_obj_t* host = nullptr;

    SubjectEventFixture() {
        lv_xml_component_unregister(kComponent);
        REQUIRE(lv_xml_register_component_from_data(
                    kComponent,
                    "<component>"
                    "<subjects>"
                    "<subject name=\"tse_flag\" type=\"int\" value=\"0\"/>"
                    "<subject name=\"tse_level\" type=\"int\" value=\"0\"/>"
                    "<subject name=\"tse_text\" type=\"string\" value=\"before\"/>"
                    "<subject name=\"tse_ratio\" type=\"float\" value=\"0\"/>"
                    "<subject name=\"tse_press\" type=\"int\" value=\"0\"/>"
                    "<subject name=\"tse_tab\" type=\"int\" value=\"0\"/>"
                    "</subjects>"
                    "<view extends=\"lv_obj\">"
                    "<lv_obj name=\"toggle\"><subject_toggle_event subject=\"tse_flag\"/></lv_obj>"
                    "<lv_obj name=\"set_int\">"
                    "<subject_set_int_event subject=\"tse_level\" value=\"7\"/></lv_obj>"
                    "<lv_obj name=\"set_string\">"
                    "<subject_set_string_event subject=\"tse_text\" value=\"after\"/></lv_obj>"
                    "<lv_obj name=\"set_float\">"
                    "<subject_set_float_event subject=\"tse_ratio\" value=\"2.5\"/></lv_obj>"
                    "<lv_obj name=\"on_press\">"
                    "<subject_set_int_event subject=\"tse_press\" trigger=\"pressed\" "
                    "value=\"1\"/></lv_obj>"
                    "<lv_obj name=\"increment\">"
                    "<subject_increment_event subject=\"tse_tab\" step=\"1\" min_value=\"0\" "
                    "max_value=\"2\" rollover=\"true\"/></lv_obj>"
                    "</view></component>") == LV_RESULT_OK);
        host = create_component(kComponent);
        REQUIRE(host != nullptr);
    }

    ~SubjectEventFixture() override {
        lv_obj_delete(host);
        lv_xml_component_unregister(kComponent);
    }

    lv_subject_t* subject(const char* name) {
        lv_subject_t* s = lv_xml_find_subject(lv_xml_component_get_scope(kComponent), name);
        REQUIRE(s != nullptr);
        return s;
    }

    void fire(const char* widget, lv_event_code_t code = LV_EVENT_CLICKED) {
        lv_obj_t* w = lv_obj_find_by_name(host, widget);
        REQUIRE(w != nullptr);
        lv_obj_send_event(w, code, nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(SubjectEventFixture, "subject_toggle_event flips the subject on each click",
                 "[xml][subject_events]") {
    lv_subject_t* flag = subject("tse_flag");
    REQUIRE(lv_subject_get_int(flag) == 0);
    fire("toggle");
    CHECK(lv_subject_get_int(flag) == 1);
    fire("toggle");
    CHECK(lv_subject_get_int(flag) == 0);
}

TEST_CASE_METHOD(SubjectEventFixture, "subject_set_int_event writes its value on click",
                 "[xml][subject_events]") {
    lv_subject_t* level = subject("tse_level");
    REQUIRE(lv_subject_get_int(level) == 0);
    fire("set_int");
    CHECK(lv_subject_get_int(level) == 7);
}

TEST_CASE_METHOD(SubjectEventFixture, "subject_set_string_event writes its text on click",
                 "[xml][subject_events]") {
    lv_subject_t* text = subject("tse_text");
    REQUIRE(std::string(lv_subject_get_string(text)) == "before");
    fire("set_string");
    CHECK(std::string(lv_subject_get_string(text)) == "after");
}

TEST_CASE_METHOD(SubjectEventFixture, "subject_set_float_event writes its value on click",
                 "[xml][subject_events]") {
    lv_subject_t* ratio = subject("tse_ratio");
    REQUIRE(lv_subject_get_float(ratio) == Catch::Approx(0.0f));
    fire("set_float");
    CHECK(lv_subject_get_float(ratio) == Catch::Approx(2.5f));
}

TEST_CASE_METHOD(SubjectEventFixture, "a subject write event fires on its trigger, not on click",
                 "[xml][subject_events]") {
    lv_subject_t* press = subject("tse_press");
    fire("on_press", LV_EVENT_CLICKED);
    CHECK(lv_subject_get_int(press) == 0);
    fire("on_press", LV_EVENT_PRESSED);
    CHECK(lv_subject_get_int(press) == 1);
}

TEST_CASE_METHOD(SubjectEventFixture, "subject_increment_event steps and rolls over at its max",
                 "[xml][subject_events]") {
    lv_subject_t* tab = subject("tse_tab");
    REQUIRE(lv_subject_get_int(tab) == 0);
    fire("increment");
    CHECK(lv_subject_get_int(tab) == 1);
    fire("increment");
    CHECK(lv_subject_get_int(tab) == 2);
    fire("increment");
    CHECK(lv_subject_get_int(tab) == 0);
}
