// SPDX-License-Identifier: GPL-3.0-or-later
//
// subject_get_bool_or(): the guard that keeps a default-true setting from
// reporting false while its subject is still uninitialized
// (prestonbrown/helixscreen#1288).

#include "../lvgl_test_fixture.h"
#include "core/subject.h"
#include "system/subject_registry.h"

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture,
                 "subject_get_bool_or reads an initialized int subject, else the fallback",
                 "[subject][settings][defaults]") {
    // The fallback wins: a default-true setting must not read false just because nobody
    // has called init_subjects() yet.
    const auto falls_back = [](lv_subject_t& s) {
        return subject_get_bool_or(s, true) && !subject_get_bool_or(s, false);
    };
    const auto reads = [](lv_subject_t& s, bool value) {
        return subject_get_bool_or(s, true) == value && subject_get_bool_or(s, false) == value;
    };

    lv_subject_t zeroed{}; // SUBJECT_API_OK: the zeroed storage the guard must reject
    REQUIRE(zeroed.type == LV_SUBJECT_TYPE_INVALID);
    CHECK(falls_back(zeroed));

    // lv_subject_get_int() returns 0 for any non-int subject.
    helix::Subject pointer;
    pointer.init_pointer(nullptr);
    REQUIRE(pointer.get()->type != LV_SUBJECT_TYPE_INT);
    CHECK(falls_back(*pointer.get()));

    helix::Subject subject; // its node is an INT placeholder from construction
    REQUIRE(subject.get()->type == LV_SUBJECT_TYPE_INT);
    CHECK(falls_back(*subject.get()));

    subject.init_int(0);
    CHECK(reads(*subject.get(), false));
    lv_subject_set_int(&subject, 42);
    CHECK(reads(*subject.get(), true));
    subject.reset();
    CHECK(falls_back(*subject.get()));
}
