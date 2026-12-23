// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// async_d / sync_d crumbs carry "<class>:<name>" (#960). Apart from
// test_crash_handler.cpp because a named widget needs LVGL up.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/breadcrumb_capture.h"
#include "system/crash_handler.h"

#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Fill the 256-slot ring so the crumb under test is unambiguously last.
void drain_ring() {
    for (int i = 0; i < 256; ++i) {
        crash_handler::breadcrumb::note("drain", "drain");
    }
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Crash: delete crumbs name a widget that has a name",
                 "[telemetry][crash][960]") {
    drain_ring();
    lv_obj_t* named = lv_obj_create(lv_screen_active());
    lv_obj_set_name(named, "print_card_thumb");
    lv_obj_t* anon = lv_obj_create(lv_screen_active());

    helix_crash_note_async_del(named, "lv_obj");
    auto lines = helix::capture_breadcrumb_lines();
    REQUIRE_FALSE(lines.empty());
    CHECK(lines.back().find("async_d") != std::string::npos);
    CHECK(lines.back().find("lv_obj:print_card_thumb") != std::string::npos);

    // Unnamed: the bare class, with no dangling ":".
    helix_crash_note_sync_del(anon, "lv_obj");
    lines = helix::capture_breadcrumb_lines();
    REQUIRE_FALSE(lines.empty());
    CHECK(lines.back().find("sync_d") != std::string::npos);
    CHECK(lines.back().find("lv_obj") != std::string::npos);
    CHECK(lines.back().find("lv_obj:") == std::string::npos);

    lv_obj_delete(anon);
    lv_obj_delete(named);
}

TEST_CASE_METHOD(LVGLTestFixture, "Crash: an over-long widget name cannot overrun the crumb slot",
                 "[telemetry][crash][960]") {
    // Subject is a fixed 60-byte slot. "<class>:<name>" is assembled by hand,
    // so an unbounded name is exactly where a buffer overrun would land — in
    // the crash handler, which is the worst place to have one.
    drain_ring();

    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    REQUIRE(obj != nullptr);
    const std::string huge(400, 'N');
    lv_obj_set_name(obj, huge.c_str());

    helix_crash_note_async_del(obj, "lv_obj");

    auto lines = helix::capture_breadcrumb_lines();
    REQUIRE_FALSE(lines.empty());
    const std::string& last = lines.back();

    // Format: "crumb:<ms> <cat> <subj> <detail>". Subject must be truncated to
    // the slot and still null-terminated (garbage would leak neighbouring bytes).
    CHECK(last.find("async_d") != std::string::npos);
    CHECK(last.find("lv_obj:N") != std::string::npos);
    CHECK(last.size() < 200);

    lv_obj_delete(obj);
}
