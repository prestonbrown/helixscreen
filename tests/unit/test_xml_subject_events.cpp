// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: the code under test is the XML engine in lib/helix-xml, which is not under
// include/ or src/; the test drives it through the real engine build.

/**
 * @file test_xml_subject_events.cpp
 * @brief The XML write events (<subject_*_event>), driven through the application's engine
 *        build; lib/helix-xml/tests builds against pristine upstream LVGL.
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

TEST_CASE_METHOD(SubjectEventFixture, "subject write events change their subject on their trigger",
                 "[xml][subject_events]") {
    struct Row {
        const char* widget;
        lv_event_code_t code;
        const char* subject;
        int value;
    };
    // One walk: each row starts from what the rows above it left.
    const Row rows[] = {
        {"toggle", LV_EVENT_CLICKED, "tse_flag", 1},
        {"toggle", LV_EVENT_CLICKED, "tse_flag", 0},
        {"set_int", LV_EVENT_CLICKED, "tse_level", 7},
        {"on_press", LV_EVENT_CLICKED, "tse_press", 0},
        {"on_press", LV_EVENT_PRESSED, "tse_press", 1},
        {"increment", LV_EVENT_CLICKED, "tse_tab", 1},
        {"increment", LV_EVENT_CLICKED, "tse_tab", 2},
        {"increment", LV_EVENT_CLICKED, "tse_tab", 0}, // rolls over at its max
    };
    for (const auto& row : rows) {
        CAPTURE(row.widget, row.value);
        fire(row.widget, row.code);
        CHECK(lv_subject_get_int(subject(row.subject)) == row.value);
    }

    CHECK(std::string(lv_subject_get_string(subject("tse_text"))) == "before");
    fire("set_string");
    CHECK(std::string(lv_subject_get_string(subject("tse_text"))) == "after");

    CHECK(lv_subject_get_float(subject("tse_ratio")) == Catch::Approx(0.0f));
    fire("set_float");
    CHECK(lv_subject_get_float(subject("tse_ratio")) == Catch::Approx(2.5f));
}
