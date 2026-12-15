// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "subject_managed_panel.h"
#include "system/subject_registry.h"

#include "../catch_amalgamated.hpp"

// A caller that computes a default into the buffer and then registers the subject
// passes the buffer as its own initial value. snprintf() with overlapping source and
// destination is undefined behaviour and empties the buffer on glibc, so the seeded
// default is lost and the widget renders blank. The wizard's Moonraker host/port
// fields did exactly that: the localhost default was resolved correctly, then
// discarded, which also suppressed the localhost auto-probe that keys off it.
//
// Each published subject lives on the stack, so a SubjectManager declared after it
// withdraws its name and debug-registry entry before the storage goes away.
TEST_CASE_METHOD(LVGLTestFixture, "string subject keeps a pre-seeded buffer",
                 "[subjects][registry]") {
    helix::Subject subject;
    char buffer[32];

    snprintf(buffer, sizeof(buffer), "127.0.0.1");
    SubjectManager manager;
    UI_SUBJECT_INIT_AND_REGISTER_STRING(subject, buffer, buffer, "seed_self_ref");
    manager.register_subject(&subject, "seed_self_ref");

    CHECK(std::string(buffer) == "127.0.0.1");
    CHECK(std::string(lv_subject_get_string(&subject)) == "127.0.0.1");
}

// The ordinary case must keep working: a distinct initial value overwrites whatever
// the buffer happened to hold.
TEST_CASE_METHOD(LVGLTestFixture, "string subject adopts a distinct initial value",
                 "[subjects][registry]") {
    helix::Subject subject;
    char buffer[32];

    snprintf(buffer, sizeof(buffer), "stale");
    SubjectManager manager;
    UI_SUBJECT_INIT_AND_REGISTER_STRING(subject, buffer, "fresh", "seed_distinct");
    manager.register_subject(&subject, "seed_distinct");

    CHECK(std::string(buffer) == "fresh");
    CHECK(std::string(lv_subject_get_string(&subject)) == "fresh");
}

// Same two cases for the explicit-size variant used with std::array-backed buffers.
TEST_CASE_METHOD(LVGLTestFixture, "sized string subject keeps a pre-seeded buffer",
                 "[subjects][registry]") {
    helix::Subject subject;
    std::array<char, 32> buffer{};
    SubjectManager manager;

    snprintf(buffer.data(), buffer.size(), "7125");
    UI_SUBJECT_INIT_AND_REGISTER_STRING_N(subject, buffer.data(), buffer.size(), buffer.data(),
                                          "seed_self_ref_n");
    manager.register_subject(&subject, "seed_self_ref_n");

    CHECK(std::string(buffer.data()) == "7125");
    CHECK(std::string(lv_subject_get_string(&subject)) == "7125");
}

namespace {

void count_string_notifies(lv_observer_t* obs, lv_subject_t* /*subject*/) {
    auto* count = static_cast<int*>(lv_observer_get_user_data(obs));
    ++(*count);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "string subject suppresses notifies when set to unchanged text without prev_buf",
                 "[subjects][string_dedup]") {
    helix::Subject subject;
    char buf[8];
    subject.init_string(buf, nullptr, sizeof(buf), "hello");

    int notifies = 0;
    lv_observer_t* obs = lv_subject_add_observer(&subject, count_string_notifies, &notifies);
    REQUIRE(notifies == 1); // initial delivery on attach

    // Setting the exact same text through a distinct pointer must not notify.
    lv_subject_set_string(&subject, "hello");
    CHECK(notifies == 1);

    // Changing the text notifies once, then repeating the new text does not.
    lv_subject_set_string(&subject, "world");
    CHECK(notifies == 2);
    CHECK(std::string(lv_subject_get_string(&subject)) == "world");
    lv_subject_set_string(&subject, "world");
    CHECK(notifies == 2);

    // Truncating write: buf holds 7 chars + NUL ("abcdefg"); setting a longer
    // string differs from the stored value and must still notify so bound
    // text_input widgets write the clipped text back to the textarea.
    lv_subject_set_string(&subject, "abcdefg");
    CHECK(notifies == 3);
    lv_subject_set_string(&subject, "abcdefghijk");
    CHECK(notifies == 4);
    CHECK(std::string(lv_subject_get_string(&subject)) == "abcdefg");
    lv_subject_set_string(&subject, "abcdefX");
    CHECK(notifies == 5);

    // Explicit lv_subject_notify always fires even with unchanged text.
    lv_subject_notify(&subject);
    CHECK(notifies == 6);

    lv_observer_delete(obs);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "string subject still notifies when caller mutates its own buffer in place",
                 "[subjects][string_dedup]") {
    helix::Subject subject;
    char buf[32];
    subject.init_string(buf, nullptr, sizeof(buf), "initial");

    int notifies = 0;
    lv_observer_t* obs = lv_subject_add_observer(&subject, count_string_notifies, &notifies);
    REQUIRE(notifies == 1);

    // Legacy in-place pattern: snprintf into the subject's own buffer, then pass
    // that same pointer to lv_subject_set_string. Must still notify and keep data.
    std::snprintf(buf, sizeof(buf), "mutated");
    lv_subject_set_string(&subject, buf);
    CHECK(notifies == 2);
    CHECK(std::string(lv_subject_get_string(&subject)) == "mutated");

    // Works even if a prev_buf is attached (must not suppress in-place callers).
    helix::Subject with_prev;
    char buf2[32];
    char prev2[32];
    with_prev.init_string(buf2, prev2, sizeof(buf2), "first");
    int notifies2 = 0;
    lv_observer_t* obs2 = lv_subject_add_observer(&with_prev, count_string_notifies, &notifies2);
    REQUIRE(notifies2 == 1);
    std::snprintf(buf2, sizeof(buf2), "second");
    lv_subject_set_string(&with_prev, buf2);
    CHECK(notifies2 == 2);
    CHECK(std::string(lv_subject_get_string(&with_prev)) == "second");

    lv_observer_delete(obs);
    lv_observer_delete(obs2);
}
