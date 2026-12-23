// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_multiselect.cpp
 * @brief Unit tests for UiMultiselect widget
 */

#include "ui_multiselect.h"

#include "../lvgl_ui_test_fixture.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

// The app's own XML and theme registration, so multiselect_row builds with the
// widgets and tokens it builds with on screen.
using MultiSelectTestFixture = LVGLUITestFixture;

// Basic Lifecycle Tests

TEST_CASE_METHOD(MultiSelectTestFixture,
                 "UiMultiselect: a container deleted first leaves it detached, its rows dropped",
                 "[multiselect]") {
    // A modal's tree can die before the modal instance that owns the multiselect.
    UiMultiselect ms;
    lv_obj_t* container = lv_obj_create(test_screen());
    ms.attach(container);
    ms.set_items({{"a", "Alpha"}, {"b", "Beta"}});
    REQUIRE(ms.is_attached());

    lv_obj_delete(container);
    CHECK_FALSE(ms.is_attached());

    // Detaching (as its destructor does) must not reach into the freed container.
    ms.detach();
    CHECK(ms.item_count() == 0);
}

// Item Management

TEST_CASE_METHOD(MultiSelectTestFixture, "UiMultiselect: set_items builds keys and ticks",
                 "[multiselect]") {
    UiMultiselect ms;
    lv_obj_t* container = lv_obj_create(test_screen());
    ms.attach(container);
    auto ticked = [&](const std::string& key) {
        lv_obj_t* row = lv_obj_find_by_name(container, ("item_" + key).c_str());
        REQUIRE(row != nullptr);
        return lv_obj_has_state(lv_obj_find_by_name(row, "check"), LV_STATE_CHECKED);
    };

    ms.set_items({{"a", "Alpha", true}, {"b", "Beta", false}, {"c", "Charlie", true}});
    REQUIRE(ms.item_count() == 3);
    CHECK(ms.get_items()[1].label == "Beta");
    CHECK(ms.get_selected_keys() == std::vector<std::string>{"a", "c"});
    CHECK(ticked("a"));
    CHECK_FALSE(ticked("b"));
    CHECK(ticked("c"));

    // A replacement list starts from its own ticks: the new first row takes the old
    // row's subject. An empty key uses the label.
    ms.set_items({{"x", "Xray", false}, {"y", "Yankee", true}, {"", "Fallback"}});
    REQUIRE(ms.item_count() == 3);
    CHECK(ms.get_items()[2].key == "Fallback");
    CHECK(ms.get_selected_keys() == std::vector<std::string>{"y"});
    CHECK_FALSE(ticked("x"));
    CHECK(ticked("y"));
}

// Selection Operations

TEST_CASE_METHOD(MultiSelectTestFixture, "UiMultiselect: selection changes fire the callback once",
                 "[multiselect]") {
    UiMultiselect ms;
    lv_obj_t* container = lv_obj_create(test_screen());
    ms.attach(container);
    ms.set_items({{"a", "Alpha"}, {"b", "Beta"}, {"c", "Charlie"}});

    std::string last_key;
    bool last_selected = false;
    int calls = 0;
    ms.set_on_change([&](const std::string& key, bool selected) {
        last_key = key;
        last_selected = selected;
        ++calls;
    });

    REQUIRE(ms.set_selected("b", true));
    CHECK(calls == 1);
    CHECK(last_key == "b");
    CHECK(last_selected);
    CHECK(ms.get_selected_keys() == std::vector<std::string>{"b"});

    // The same state again succeeds without a callback; an unknown key fails.
    REQUIRE(ms.set_selected("b", true));
    REQUIRE_FALSE(ms.set_selected("nonexistent", true));
    CHECK(calls == 1);

    ms.select_all(); // b is already selected
    CHECK(ms.get_selected_count() == 3);
    CHECK(calls == 3);
    ms.deselect_all();
    CHECK(ms.get_selected_count() == 0);
    CHECK(calls == 6);
    CHECK_FALSE(last_selected);
}

// Move Semantics

TEST_CASE_METHOD(MultiSelectTestFixture, "UiMultiselect: move constructor", "[multiselect]") {
    UiMultiselect ms;
    lv_obj_t* container = lv_obj_create(test_screen());
    ms.attach(container);
    ms.set_items({{"a", "Alpha", true}, {"b", "Beta"}});

    UiMultiselect ms2(std::move(ms));
    REQUIRE(ms2.is_attached());
    REQUIRE(ms2.item_count() == 2);
    REQUIRE(ms2.get_selected_count() == 1);
    REQUIRE_FALSE(ms.is_attached()); // NOLINT - testing moved-from state
}

TEST_CASE_METHOD(MultiSelectTestFixture,
                 "UiMultiselect: rows and checkboxes are addressable by name", "[multiselect]") {
    UiMultiselect ms;
    lv_obj_t* container = lv_obj_create(test_screen());
    ms.attach(container);

    ms.set_items({{"lane_a", "Lane A"}, {"lane_b", "Lane B"}});

    // The row carries the key in its name so remote control and tests can
    // reach it without knowing child indices.
    lv_obj_t* row_a = lv_obj_find_by_name(container, "item_lane_a");
    lv_obj_t* row_b = lv_obj_find_by_name(container, "item_lane_b");
    REQUIRE(row_a != nullptr);
    REQUIRE(row_b != nullptr);
    REQUIRE(row_a != row_b);

    lv_obj_t* check_a = lv_obj_find_by_name(row_a, "check");
    REQUIRE(check_a != nullptr);
    REQUIRE_FALSE(lv_obj_has_state(check_a, LV_STATE_CHECKED));

    // The checkbox itself is not clickable; the row click toggles it.
    lv_obj_send_event(row_a, LV_EVENT_CLICKED, nullptr);

    REQUIRE(lv_obj_has_state(check_a, LV_STATE_CHECKED));
    const auto keys = ms.get_selected_keys();
    REQUIRE(std::find(keys.begin(), keys.end(), "lane_a") != keys.end());
    REQUIRE(ms.get_selected_count() == 1);
}

TEST_CASE_METHOD(MultiSelectTestFixture, "UiMultiselect: an All row toggles every enabled row",
                 "[multiselect][batch]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    UiMultiselect ms;
    ms.attach(container);
    ms.set_select_all_label("All");
    lv_obj_t* all = nullptr;
    auto all_checked = [&] {
        all = lv_obj_find_by_name(container, "item_all");
        REQUIRE(all != nullptr);
        lv_obj_t* check = lv_obj_find_by_name(all, "check");
        REQUIRE(check != nullptr);
        return lv_obj_has_state(check, LV_STATE_CHECKED);
    };

    // All starts checked only when every enabled row arrives selected.
    ms.set_items({{"0", "T0", true}, {"1", "T1", true}, {"2", "T2", false, false}});
    CHECK(all_checked());
    ms.set_items({{"0", "T0", true}, {"1", "T1", false}});
    CHECK_FALSE(all_checked());

    ms.set_items({{"0", "T0"}, {"1", "T1"}, {"2", "T2"}, {"3", "T3", false, false}});
    CHECK_FALSE(all_checked());
    // The All row is not an item: counts and keys see only the tools.
    REQUIRE(ms.item_count() == 4);
    lv_obj_t* row3 = lv_obj_find_by_name(container, "item_3");
    REQUIRE(row3 != nullptr);
    CHECK_FALSE(lv_obj_is_clickable(row3));
    CHECK(lv_obj_has_state(lv_obj_find_by_name(row3, "check"), LV_STATE_DISABLED));

    lv_obj_send_event(all, LV_EVENT_CLICKED, nullptr);
    CHECK(ms.get_selected_keys() == std::vector<std::string>{"0", "1", "2"});
    CHECK(all_checked());

    // Unchecking one tool unchecks All, rechecking it checks All again.
    lv_obj_t* row1 = lv_obj_find_by_name(container, "item_1");
    lv_obj_send_event(row1, LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(all_checked());
    CHECK(ms.get_selected_count() == 2);
    lv_obj_send_event(row1, LV_EVENT_CLICKED, nullptr);
    CHECK(all_checked());

    // All again clears every row.
    lv_obj_send_event(all, LV_EVENT_CLICKED, nullptr);
    CHECK(ms.get_selected_count() == 0);
    CHECK_FALSE(all_checked());
}
