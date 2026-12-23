// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_ref.cpp
 * @brief WidgetRef clears itself on the widget's own delete, and leaves no
 *        hook behind when it lets go first (prestonbrown/helixscreen#1298)
 */

#include "ui_ams_detail.h"
#include "ui_bypass_spool_widget.h"
#include "ui_effects.h"
#include "ui_utils.h"
#include "ui_widget_ref.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "core/update_queue.h"

#include <algorithm>
#include <memory>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::WidgetRef;
using namespace helix::ui;

TEST_CASE_METHOD(LVGLTestFixture, "WidgetRef clears itself however its widget is deleted",
                 "[widget_ref]") {
    lv_obj_t* direct = lv_obj_create(test_screen());
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_t* child = lv_obj_create(parent);
    lv_obj_t* deferred = lv_obj_create(test_screen());

    WidgetRef direct_ref(direct);
    WidgetRef child_ref;
    child_ref = child;
    WidgetRef deferred_ref(deferred);
    REQUIRE(direct_ref.get() == direct);
    REQUIRE(direct_ref);
    REQUIRE(child_ref.get() == child);

    lv_obj_delete(direct);
    CHECK(direct_ref.get() == nullptr);
    CHECK_FALSE(direct_ref);

    lv_obj_delete(parent);
    CHECK(child_ref.get() == nullptr);

    lv_obj_delete_async(deferred);
    REQUIRE(deferred_ref.get() == deferred); // alive until the async call runs
    process_lvgl(20);
    CHECK(deferred_ref.get() == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "WidgetRef cleared from another delete handler on its widget",
                 "[widget_ref]") {
    // An owner whose own LV_EVENT_DELETE handler lets go of the handle while
    // LVGL is still walking that widget's event list.
    struct Owner {
        WidgetRef ref;
        int fired = 0;
    } owner;

    lv_obj_t* obj = lv_obj_create(test_screen());
    lv_obj_add_event_cb(
        obj,
        [](lv_event_t* e) {
            auto* o = static_cast<Owner*>(lv_event_get_user_data(e));
            o->ref = nullptr;
            ++o->fired;
        },
        LV_EVENT_DELETE, &owner);
    owner.ref = obj;

    lv_obj_delete(obj);

    CHECK(owner.fired == 1);
    CHECK(owner.ref.get() == nullptr);
}

// WeakWidget

using helix::ui::WeakWidget;

TEST_CASE_METHOD(LVGLTestFixture, "WeakWidget reads nullptr once its widget dies", "[widget_ref]") {
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_t* child = lv_obj_create(parent);
    lv_obj_t* obj = lv_obj_create(test_screen());
    auto original = std::make_unique<WeakWidget>(obj);
    const WeakWidget copy = *original;
    const WeakWidget of_child(child);
    const auto captured = [weak = WeakWidget(obj)]() -> lv_obj_t* { return weak; };
    original.reset();
    REQUIRE(copy.get() == obj);
    REQUIRE(captured() == obj);
    REQUIRE(of_child.get() == child);

    lv_obj_delete(obj);
    lv_obj_delete(parent);

    CHECK(copy.get() == nullptr);
    CHECK_FALSE(copy);
    CHECK(captured() == nullptr);
    CHECK(of_child.get() == nullptr);

    // The allocator is free to hand the address back, the case a tree search cannot
    // tell apart. Whatever it does here, the handle stays null.
    std::vector<lv_obj_t*> churn;
    for (int i = 0; i < 16; ++i) {
        churn.push_back(lv_obj_create(test_screen()));
    }
    CHECK(copy.get() == nullptr);
    for (lv_obj_t* o : churn) {
        lv_obj_delete(o);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "WeakWidget made off the LVGL thread is empty and hooks nothing",
                 "[widget_ref]") {
    lv_obj_t* obj = lv_obj_create(test_screen());
    const uint32_t base = lv_obj_get_event_count(obj);

    WeakWidget made;
    std::thread([&] { made = WeakWidget(obj); }).join();

    CHECK(made.get() == nullptr);
    CHECK(lv_obj_get_event_count(obj) == base);
    lv_obj_delete(obj);
}

TEST_CASE_METHOD(LVGLTestFixture, "WeakWidget copied and destroyed off the LVGL thread stays good",
                 "[widget_ref]") {
    lv_obj_t* obj = lv_obj_create(test_screen());
    WeakWidget weak(obj);

    WeakWidget back;
    std::thread([&] {
        WeakWidget local = weak;
        back = std::move(local);
    }).join();

    CHECK(back.get() == obj);
    lv_obj_delete(obj);
    CHECK(back.get() == nullptr);
}

// Shared helpers take handles, so their callers need no check

TEST_CASE_METHOD(LVGLTestFixture, "Widget-guarded updates run for a live widget, skip a dead one",
                 "[widget_ref]") {
    lv_obj_t* live = lv_obj_create(test_screen());
    lv_obj_t* dead = lv_obj_create(test_screen());
    lv_obj_t* got = nullptr;
    bool dead_ran = false;
    auto data = std::make_shared<int>(1);

    helix::ui::queue_widget_update(live, [&](lv_obj_t* w) { got = w; });
    helix::ui::queue_widget_update(WeakWidget(dead), [&](lv_obj_t*) { dead_ran = true; });
    helix::ui::queue_update<std::shared_ptr<int>>(
        dead, std::make_unique<std::shared_ptr<int>>(data),
        [&](lv_obj_t*, std::shared_ptr<int>*) { dead_ran = true; });
    lv_obj_delete(dead);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(got == live);
    CHECK_FALSE(dead_ran);
    CHECK(data.use_count() == 1); // the queued data was freed with the skipped update
}

TEST_CASE_METHOD(LVGLTestFixture, "queue_widget_update off the LVGL thread needs a handle",
                 "[widget_ref]") {
    lv_obj_t* obj = lv_obj_create(test_screen());
    const uint32_t base = lv_obj_get_event_count(obj);
    const WeakWidget weak(obj);
    bool raw_ran = false;
    bool handle_ran = false;

    std::thread([&] {
        helix::ui::queue_widget_update(obj, [&](lv_obj_t*) { raw_ran = true; });
        helix::ui::queue_widget_update(weak, [&](lv_obj_t*) { handle_ran = true; });
    }).join();
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(raw_ran); // the raw pointer could not be hooked off-thread
    CHECK(handle_ran);
    CHECK(lv_obj_get_event_count(obj) == base + 1);
}

// The captions extend text_body, which only XMLTestFixture registers.
TEST_CASE_METHOD(XMLTestFixture, "bypass spool visibility skips parts that died",
                 "[widget_handles][ams]") {
    BypassSpoolWidgets w = bypass_spool_create(test_screen(), nullptr, nullptr);
    REQUIRE(w.valid());
    REQUIRE(w.bypass_label != nullptr);

    lv_obj_delete(w.material_label);
    lv_obj_delete(w.box);

    bypass_spool_set_visible(w, false);
    CHECK(lv_obj_is_hidden(w.bypass_label));
    bypass_spool_set_visible(w, true);
    CHECK_FALSE(lv_obj_is_hidden(w.bypass_label));

    bypass_spool_destroy(w);
}

TEST_CASE_METHOD(LVGLTestFixture, "AMS detail teardown skips a slot that died",
                 "[widget_handles][ams]") {
    AmsDetailWidgets w;
    WidgetRef slots[2];
    slots[0] = lv_obj_create(test_screen());
    slots[1] = lv_obj_create(test_screen());
    lv_obj_t* kept = slots[1];
    int count = 2;

    lv_obj_delete(slots[0]);
    REQUIRE(slots[0].get() == nullptr);

    ams_detail_destroy_slots(w, slots, count);

    CHECK(count == 0);
    CHECK(slots[1].get() == nullptr);
    // The survivor went to the condemned container rather than staying on screen.
    CHECK(lv_obj_get_parent(kept) != test_screen());
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "WidgetRef names_dying answers inside the owner's delete callback",
                 "[widget_ref]") {
    struct Owner {
        WidgetRef ref;
        bool plain_compare = true;
        bool named = false;
    } owner;
    lv_obj_t* obj = lv_obj_create(test_screen());
    owner.ref = obj; // assigned first, so its hook runs before the callback below
    lv_obj_add_event_cb(
        obj,
        [](lv_event_t* e) {
            auto* o = static_cast<Owner*>(lv_event_get_user_data(e));
            o->plain_compare = o->ref == lv_event_get_target_obj(e);
            o->named = o->ref.names_dying(lv_event_get_target_obj(e));
        },
        LV_EVENT_DELETE, &owner);
    lv_obj_t* other = lv_obj_create(test_screen());

    CHECK_FALSE(owner.ref.names_dying(other));
    lv_obj_delete(obj);

    CHECK_FALSE(owner.plain_compare);
    CHECK(owner.named);
    owner.ref = nullptr;
    CHECK_FALSE(owner.ref.names_dying(obj)); // letting go forgets the address
}
