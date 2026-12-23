// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: draws the shipped ui_xml

#include "../test_helpers/xml_stand_in_subject.h"
#include "../ui_test_utils.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "test_fixtures.h"

#include "../catch_amalgamated.hpp"

namespace {

lv_obj_t* make(lv_obj_t* parent, const char* component, const char** attrs) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, component, attrs));
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "status_pill: bind_text shows an int subject as a number",
                 "[status_pill]") {
    lv_subject_t* count = helix::test::xml_stand_in("status_pill_test_count", 0);
    lv_subject_set_int(count, 3);
    const char* attrs[] = {"bind_text", "status_pill_test_count", nullptr};
    lv_obj_t* pill = make(test_screen(), "status_pill", attrs);
    REQUIRE(pill != nullptr);
    CHECK(UITest::get_text(pill) == "3");

    lv_subject_set_int(count, 11);
    process_lvgl(10);
    CHECK(UITest::get_text(pill) == "11");
}

TEST_CASE_METHOD(XMLTestFixture,
                 "status_pill: the badges show only while their subject is non-zero",
                 "[status_pill]") {
    struct Row {
        const char* component;
        const char* attr;
        const char* subject;
        const char* text;
    };
    const Row row = GENERATE(values<Row>(
        {{"ams_disconnected_chip", "disconnected", "status_pill_test_offline", "Disconnected"},
         {"tag_badge", "subject", "status_pill_test_from_tag", "from tag"}}));
    CAPTURE(row.component);
    lv_subject_t* subject = helix::test::xml_stand_in(row.subject, 0);
    lv_subject_set_int(subject, 0);
    const char* attrs[] = {row.attr, row.subject, nullptr};
    lv_obj_t* badge = make(test_screen(), row.component, attrs);
    REQUIRE(badge != nullptr);
    CHECK(UITest::get_text(badge) == row.text);
    CHECK(lv_obj_is_hidden(badge));

    lv_subject_set_int(subject, 1);
    process_lvgl(10);
    CHECK_FALSE(lv_obj_is_hidden(badge));
}
