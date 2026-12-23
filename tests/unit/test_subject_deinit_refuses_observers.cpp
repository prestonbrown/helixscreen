// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_subject_deinit_refuses_observers.cpp
 * @brief A deinitialized subject refuses observers until it is initialized again.
 *
 * helix::Subject::reset() empties the observer list but leaves the subject's type
 * set, and every init_*() starts from a fresh list without freeing the old one. An observer
 * attached in between would be orphaned by the next init, along with the context its user_data owns
 * (prestonbrown/helixscreen#1279). The refusal is logged, so an attach in that window is visible
 * rather than silent.
 */

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/strict_anomalies.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "core/subject.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {

int g_refusal_lines = 0;

void refusal_log_cb(lv_log_level_t level, const char* buf) {
    if (level == LV_LOG_LEVEL_WARN &&
        std::string(buf).find("Subject is deinitialized; observer refused") != std::string::npos) {
        ++g_refusal_lines;
    }
}

// Registered for the test body only; nullptr restores LVGL's default print path.
class ScopedRefusalCounter {
  public:
    ScopedRefusalCounter() {
        g_refusal_lines = 0;
        lv_log_register_print_cb(refusal_log_cb);
    }
    ~ScopedRefusalCounter() {
        lv_log_register_print_cb(nullptr);
    }
    ScopedRefusalCounter(const ScopedRefusalCounter&) = delete;
    ScopedRefusalCounter& operator=(const ScopedRefusalCounter&) = delete;

    static int count() {
        return g_refusal_lines;
    }
};

int g_raw_calls = 0;
void counting_cb(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    ++g_raw_calls;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Deinitialized subject refuses a widget-bound observer",
                 "[observer][subject_lifetime][1279]") {
    helix::Subject subject;
    subject.init_int(0);
    subject.reset();

    lv_obj_t* obj = lv_obj_create(test_screen());
    const uint32_t events_before = lv_obj_get_event_count(obj);

    ScopedRefusalCounter refusals;
    lv_observer_t* observer = lv_subject_add_observer_obj(&subject, counting_cb, obj, nullptr);

    CHECK(observer == nullptr);
    CHECK(lv_ll_get_len(&subject.get()->subs_ll) == 0);
    // A refused bind must not leave an unsubscribe-on-delete callback on the widget.
    CHECK(lv_obj_get_event_count(obj) == events_before);
    CHECK(ScopedRefusalCounter::count() == 1);

    lv_obj_delete(obj);
}

// The binders own heap user data they hand to the observer; a refused attach must
// leave no NULL dereference, no applied style and no allocation behind.
TEST_CASE_METHOD(LVGLTestFixture, "Style and span binders survive a deinitialized subject",
                 "[observer][subject_lifetime][1279]") {
    // This case binds to a deinitialized subject on purpose.
    helix::test::AllowAnomaly refusal("observer_refused_deinit_subject");
    helix::Subject subject;
    subject.init_int(1);
    subject.reset();

    static lv_style_t style;
    lv_style_init(&style);
    lv_style_set_bg_opa(&style, 77);
    lv_obj_t* obj = lv_obj_create(test_screen());
    REQUIRE(lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) != 77);

    SECTION("lv_obj_bind_style") {
        CHECK(lv_obj_bind_style(obj, &style, LV_PART_MAIN, &subject, 1) == nullptr);
        CHECK(lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) != 77);
    }
    SECTION("lv_obj_bind_style_prop") {
        CHECK(lv_obj_bind_style_prop(obj, LV_STYLE_BG_OPA, LV_PART_MAIN, &subject) == nullptr);
    }
    SECTION("lv_obj_bind_flag_if_eq") {
        CHECK(lv_obj_bind_flag_if_eq(obj, &subject, LV_OBJ_FLAG_HIDDEN, 1) == nullptr);
        CHECK_FALSE(lv_obj_is_hidden(obj));
    }
    SECTION("lv_obj_bind_state_if_eq") {
        CHECK(lv_obj_bind_state_if_eq(obj, &subject, LV_STATE_DISABLED, 1) == nullptr);
        CHECK_FALSE(lv_obj_has_state(obj, LV_STATE_DISABLED));
    }
    SECTION("lv_obj_bind_checked") {
        const uint32_t events_before = lv_obj_get_event_count(obj);
        CHECK(lv_obj_bind_checked(obj, &subject) == nullptr);
        // No write-back handler into a subject the widget does not observe.
        CHECK(lv_obj_get_event_count(obj) == events_before);
    }
    SECTION("lv_spangroup_bind_span_text") {
        lv_obj_t* group = lv_spangroup_create(test_screen());
        lv_span_t* span = lv_spangroup_add_span(group);
        CHECK(lv_spangroup_bind_span_text(group, span, &subject, "%d") == nullptr);
        lv_obj_delete(group);
    }
    CHECK(lv_ll_get_len(&subject.get()->subs_ll) == 0);

    lv_obj_delete(obj);
    lv_style_reset(&style);
}

namespace {
helix::Subject& deinit_probe_subject() {
    static helix::Subject subject;
    static bool registered = false;
    if (!registered) {
        lv_xml_register_subject(nullptr, "deinit_probe_subject", &subject);
        registered = true;
    }
    return subject;
}

} // namespace
