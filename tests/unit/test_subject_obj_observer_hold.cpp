// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_subject_obj_observer_hold.cpp
 * @brief Widget observers held while the display sleeps (prestonbrown/helixscreen#2037).
 *
 * lv_subject_hold_obj_observers() holds the notifications of observers bound to a widget
 * and leaves every other observer alone, so data consumers keep seeing each value while
 * nobody can see the widgets. The release brings every held widget to the subject's
 * current value, once.
 */

#include "../lvgl_test_fixture.h"
#include "core/subject.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Ends a hold a failing test left on, so the next test starts released.
struct HoldScope {
    HoldScope() {
        lv_subject_hold_obj_observers(true);
    }
    ~HoldScope() {
        lv_subject_hold_obj_observers(false);
    }
    HoldScope(const HoldScope&) = delete;
    HoldScope& operator=(const HoldScope&) = delete;
};

void record_cb(lv_observer_t* observer, lv_subject_t* subject) {
    static_cast<std::vector<int>*>(lv_observer_get_user_data(observer))
        ->push_back(lv_subject_get_int(subject));
}

std::string text_of(lv_obj_t* label) {
    return lv_label_get_text(label);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a widget deleted while held is not notified by the release",
                 "[observer_hold][sleep]") {
    helix::Subject subject;
    subject.init_int(0);
    lv_obj_t* kept = lv_label_create(test_screen());
    lv_obj_t* doomed = lv_label_create(test_screen());
    lv_label_bind_text(kept, &subject, "%d");
    std::vector<int> doomed_values;
    lv_subject_add_observer_obj(&subject, record_cb, doomed, &doomed_values);
    doomed_values.clear();

    {
        HoldScope hold;
        lv_subject_set_int(&subject, 9);
        REQUIRE(lv_subject_obj_observers_held_count() == 2);
        lv_obj_delete(doomed);
        CHECK(lv_subject_obj_observers_held_count() == 1);
    }

    CHECK(doomed_values.empty());
    CHECK(text_of(kept) == "9");
}
