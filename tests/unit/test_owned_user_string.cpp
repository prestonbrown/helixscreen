// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_owned_user_string.cpp
 * @brief set_owned_user_string / get_owned_user_string: a string owned by lv_obj user_data.
 */

#include "ui_utils.h"

#include "../test_fixtures.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "../catch_amalgamated.hpp"

using helix::ui::get_owned_user_string;
using helix::ui::set_owned_user_string;

TEST_CASE_METHOD(LVGLTestFixture, "set_owned_user_string stores and replaces its own copy",
                 "[ui_utils][l069]") {
    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    // A view into a larger buffer: size() bytes are copied and terminated.
    const std::string backing = "prefix|payload|suffix";
    REQUIRE(set_owned_user_string(obj, std::string_view(backing.data() + 7, 7)));
    REQUIRE(get_owned_user_string(obj) != nullptr);
    CHECK(std::string(get_owned_user_string(obj)) == "payload");

    // The cleanup handler is registered once, or teardown would free twice.
    const uint32_t events = lv_obj_get_event_count(obj);
    REQUIRE(set_owned_user_string(obj, "second-and-longer"));
    CHECK(std::string(get_owned_user_string(obj)) == "second-and-longer");
    CHECK(lv_obj_get_event_count(obj) == events);

    REQUIRE(set_owned_user_string(obj, ""));
    REQUIRE(get_owned_user_string(obj) != nullptr); // owned and empty, not absent
    CHECK(std::string(get_owned_user_string(obj)).empty());
    lv_obj_delete(obj);
}

TEST_CASE_METHOD(LVGLTestFixture, "owned user string never touches a slot it does not own",
                 "[ui_utils][l069]") {
    CHECK(get_owned_user_string(nullptr) == nullptr);
    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    CHECK(get_owned_user_string(obj) == nullptr); // slot empty

    int foreign = 42; // stands in for a widget's own data struct
    lv_obj_set_user_data(obj, &foreign);
    CHECK(get_owned_user_string(obj) == nullptr);
    CHECK_FALSE(set_owned_user_string(obj, "mine"));
    CHECK(lv_obj_get_user_data(obj) == &foreign);
    lv_obj_set_user_data(obj, nullptr); // don't let teardown free a stack int
    lv_obj_delete(obj);
}

TEST_CASE_METHOD(LVGLTestFixture, "set_owned_user_string refuses what it cannot store",
                 "[ui_utils][l069]") {
    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    const char* never_read = reinterpret_cast<const char*>(0x1000);
    constexpr size_t kMax = std::numeric_limits<size_t>::max();
    struct Row {
        const char* name;
        lv_obj_t* target;
        std::string_view value;
    };
    const Row rows[] = {
        {"allocation fails", obj, {never_read, kMax - 1}},
        {"len + 1 wraps to 0", obj, {never_read, kMax}},
        {"null object", nullptr, "anything"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK_FALSE(set_owned_user_string(row.target, row.value));
        CHECK(lv_obj_get_user_data(obj) == nullptr); // slot untouched
    }
    lv_obj_delete(obj);
}

TEST_CASE_METHOD(LVGLTestFixture, "owned user string is released when the object dies",
                 "[ui_utils][l069]") {
    lv_obj_t* obj = lv_obj_create(lv_screen_active());
    REQUIRE(set_owned_user_string(obj, "released-on-delete"));

    // The cleanup handler must null the slot as well as free it, so a second
    // DELETE pass (LVGL delivers DELETE to the subtree) cannot double-free.
    lv_obj_send_event(obj, LV_EVENT_DELETE, nullptr);
    REQUIRE(lv_obj_get_user_data(obj) == nullptr);
    REQUIRE(get_owned_user_string(obj) == nullptr);

    lv_obj_delete(obj); // real delete: handler runs again, must be a no-op
}
