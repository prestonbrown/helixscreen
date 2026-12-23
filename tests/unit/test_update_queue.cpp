// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/widget_in_tree.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "lvgl_test_fixture.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/update_queue_test_access.h"

#include <functional>
#include <memory>
#include <system_error>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;
using helix::ui::UpdateQueueTestAccess;

TEST_CASE_METHOD(LVGLTestFixture, "ScopedFreeze buffers, splices on release", "[update_queue]") {
    auto& q = UpdateQueue::instance();
    bool a = false;
    bool b = false;

    {
        auto freeze = q.scoped_freeze();
        q.queue("a-buffered", [&a]() { a = true; });
        q.queue("b-buffered", [&b]() { b = true; });
        // Drain inside freeze is a no-op for buffered work.
        q.drain();
        REQUIRE_FALSE(a);
        REQUIRE_FALSE(b);
    }
    // Freeze released → buffer spliced into pending_. Drain fires both.
    q.drain();
    REQUIRE(a);
    REQUIRE(b);
}

// observe<int> defers its initial callback via queue_update(), so an observer made
// during a freeze fires on the first drain after it.

namespace {
struct FakePanel {
    int observed_value = -1;
};

// The demangled name of a std type depends on the standard library's inline
// namespace: libc++ names it std::__1::X, libstdc++ names it std::X.
bool logs_std_type(const helix::TextLogCapture& capture, const std::string& name) {
    return capture.contains("std::" + name) || capture.contains("std::__1::" + name);
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "observe<int> initial callback is buffered during ScopedFreeze",
                 "[update_queue][observer]") {
    auto& q = UpdateQueue::instance();
    FakePanel panel;

    helix::Subject subject;
    subject.init_int(42);

    // Guard must outlive the freeze. In real code the guard is a member of
    // the widget that registered it; destroying it before the buffered initial
    // fire is drained expires its alive shared_ptr, and the deferred body's
    // weak_alive check skips the handler.
    ObserverGuard guard;
    {
        auto freeze = q.scoped_freeze();

        // Create observer while frozen — the initial fire is queued via
        // queue_update(), goes into frozen_buffer_.
        guard = helix::ui::observe<int>(
            &subject, &panel, [](FakePanel* p, int value) { p->observed_value = value; },
            subject_never_freed());

        // Drain inside freeze is a no-op — buffer has not been spliced yet.
        q.drain();
        REQUIRE(panel.observed_value == -1);
    }

    // After thaw, the buffered initial fire is in pending_. Drain delivers it.
    q.drain();
    REQUIRE(panel.observed_value == 42);

    guard.reset();
}

TEST_CASE_METHOD(LVGLTestFixture, "current_callback_tag names only a running tagged callback",
                 "[update_queue]") {
    auto& q = UpdateQueue::instance();
    std::string tagged;
    const char* untagged = reinterpret_cast<const char*>(0x1); // sentinel

    q.queue("TestTag::my_callback", [&tagged]() { tagged = UpdateQueue::current_callback_tag(); });
    q.queue([&untagged]() { untagged = UpdateQueue::current_callback_tag(); });
    q.drain();

    CHECK(tagged == "TestTag::my_callback");
    CHECK(untagged == nullptr);
    CHECK(UpdateQueue::current_callback_tag() == nullptr);
}

// The drain timer is what decides how often the whole main loop wakes up:
// lv_timer_handler() returns the shortest time until any live timer is due, and
// the main loop sleeps for that answer. A sub-frame period therefore pins the
// loop at its 5 ms floor — ~200 wakeups a second on a machine with nothing to
// do — and each one pays clock reads, a notification-queue lock, and a drain.
// Draining once per refresh period is as often as the UI can use.
TEST_CASE_METHOD(LVGLTestFixture, "drain timer does not wake the main loop faster than a frame",
                 "[update_queue][1440]") {
    auto& q = UpdateQueue::instance();
    REQUIRE(q.timer() != nullptr);

    INFO("drain timer period = " << UpdateQueueTestAccess::timer_period(q) << " ms");
    CHECK(UpdateQueueTestAccess::timer_period(q) >= LV_DEF_REFR_PERIOD);
}

// A soft restart shuts the queue down and initializes it again in a live LVGL.
// Each cycle must leave exactly one drain timer, not one more than the last.
TEST_CASE_METHOD(LVGLTestFixture, "init and shutdown cycles leave one drain timer",
                 "[update_queue]") {
    auto count_timers = [] {
        int n = 0;
        for (lv_timer_t* t = lv_timer_get_next(nullptr); t; t = lv_timer_get_next(t)) {
            ++n;
        }
        return n;
    };
    auto& q = UpdateQueue::instance();
    const int before = count_timers();
    for (int i = 0; i < 5; ++i) {
        q.shutdown();
        q.init();
    }
    CHECK(count_timers() == before);
}

// The early-out that skips building a local queue when nothing is pending must
// not swallow work: a drain that finds the queue empty has to leave frozen
// callbacks buffered, and the next drain has to run everything that arrived in
// between — including callbacks enqueued from inside another callback.
TEST_CASE_METHOD(LVGLTestFixture, "empty drain leaves buffered and later work intact",
                 "[update_queue][1440]") {
    auto& q = UpdateQueue::instance();
    bool frozen_ran = false;
    bool nested_ran = false;

    {
        auto freeze = q.scoped_freeze();
        q.queue("frozen", [&frozen_ran]() { frozen_ran = true; });
        // pending_ is empty here — the work went to the frozen buffer.
        q.drain();
        CHECK_FALSE(frozen_ran);
    }

    q.queue("nests",
            [&q, &nested_ran]() { q.queue("nested", [&nested_ran]() { nested_ran = true; }); });
    q.drain_until_empty();

    CHECK(frozen_ran);
    CHECK(nested_ran);
}

// A callback that throws must not take the drain batch with it, and the log must
// identify the producer and the exception: the tag (or the enqueue site), the type,
// and for std::system_error the numeric code both ways.
TEST_CASE_METHOD(LVGLTestFixture, "a throwing callback is contained and identified",
                 "[update_queue]") {
    struct Row {
        const char* name;
        void (*enqueue)(UpdateQueue&);
        const char* std_type; // nullptr = not a std type
        std::vector<const char*> logged;
    };
    const Row rows[] = {
        {"system_error",
         [](UpdateQueue& q) {
             // A pointer-shaped code: no real errno is anywhere near this large.
             q.queue("ThrowingProducer::boom", []() {
                 throw std::system_error(static_cast<int>(0xB338C5C0u), std::generic_category());
             });
         },
         "system_error",
         {"[ThrowingProducer::boom]", "-1288124992", "b338c5c0", "Unknown error -1288124992"}},
        // The untagged enqueue records this file as its call site.
        {"untagged",
         [](UpdateQueue& q) { q.queue([]() { throw std::runtime_error("boom"); }); },
         "runtime_error",
         {"boom", "test_update_queue.cpp"}},
        {"not a std exception",
         [](UpdateQueue& q) { q.queue("IntThrower::raw", []() { throw 42; }); },
         nullptr,
         {"IntThrower::raw", "int", "(no message)"}},
    };
    auto& q = UpdateQueue::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        const auto before = UpdateQueueTestAccess::callback_exception_count();
        bool ran_after_throw = false;
        helix::TextLogCapture capture;

        row.enqueue(q);
        q.queue("AfterThrow::still_runs", [&ran_after_throw]() { ran_after_throw = true; });
        q.drain_until_empty();

        CHECK(UpdateQueueTestAccess::callback_exception_count() == before + 1);
        CHECK(ran_after_throw);
        if (row.std_type) {
            CHECK(logs_std_type(capture, row.std_type));
        }
        for (const char* text : row.logged) {
            CHECK(capture.contains(text));
        }
    }
}

// The unique_ptr forms own their payload even when the queue drops the
// callback unrun (shutdown, a test fixture discarding the queue).
TEST_CASE_METHOD(LVGLTestFixture, "queue_update frees its payload when the callback is dropped",
                 "[update_queue]") {
    auto alive = std::make_shared<int>(0);
    std::weak_ptr<int> probe = alive;
    auto widget = lv_obj_create(lv_screen_active());

    helix::ui::queue_update<std::shared_ptr<int>>(std::make_unique<std::shared_ptr<int>>(alive),
                                                  [](std::shared_ptr<int>*) {});
    helix::ui::queue_update(widget, std::make_unique<std::shared_ptr<int>>(alive),
                            [](lv_obj_t*, std::shared_ptr<int>*) {});
    alive.reset();
    REQUIRE_FALSE(probe.expired());

    (void)helix::ui::UpdateQueueTestAccess::discard_pending(helix::ui::UpdateQueue::instance());
    REQUIRE(probe.expired());
    lv_obj_delete(widget);
}

TEST_CASE_METHOD(LVGLTestFixture, "drain_until_empty follows queued work up to its pass cap",
                 "[update_queue]") {
    auto& q = UpdateQueue::instance();
    int ran = 0;
    std::function<void(int)> chain = [&](int hops) {
        q.queue("chain", [&, hops]() {
            ++ran;
            if (hops > 1) {
                chain(hops - 1);
            }
        });
    };

    SECTION("drain alone stops at the first hop") {
        chain(2);
        q.drain();
        CHECK(ran == 1);
    }
    SECTION("the default cap covers ten hops and stops short of an eleventh") {
        chain(10);
        q.drain_until_empty();
        CHECK(ran == 10);
        CHECK(UpdateQueueTestAccess::queue_empty(q));

        ran = 0;
        chain(11);
        q.drain_until_empty();
        CHECK(ran == 10);
        CHECK_FALSE(UpdateQueueTestAccess::queue_empty(q));
    }
    SECTION("an explicit cap leaves the rest queued") {
        chain(5);
        q.drain_until_empty(2);
        CHECK(ran == 2);
        CHECK_FALSE(UpdateQueueTestAccess::queue_empty(q));
    }
    // Nothing queued may outlive the captures above.
    q.drain_until_empty();
}

TEST_CASE_METHOD(LVGLTestFixture, "is_draining holds through nested drains and ends with them",
                 "[update_queue][lifecycle]") {
    auto& q = UpdateQueue::instance();
    REQUIRE_FALSE(q.is_draining());

    bool in_outer = false;
    bool in_inner = false;
    bool after_inner = false;
    q.queue("outer", [&]() {
        in_outer = q.is_draining();
        q.queue("inner", [&]() { in_inner = q.is_draining(); });
        q.drain();
        after_inner = q.is_draining();
    });
    q.drain();

    CHECK(in_outer);
    CHECK(in_inner);
    CHECK(after_inner);
    CHECK_FALSE(q.is_draining());

    // A callback that throws still ends its drain.
    q.queue("throws", []() { throw std::runtime_error("boom"); });
    q.drain();
    CHECK_FALSE(q.is_draining());
}

TEST_CASE_METHOD(LVGLTestFixture, "both widget-safe queue forms run for a live widget",
                 "[widget_safe][async]") {
    lv_obj_t* widget = lv_obj_create(test_screen());
    int fired = 0;

    helix::ui::queue_update<int>(widget, std::make_unique<int>(42), [&fired](lv_obj_t* w, int* d) {
        CHECK(helix::test::widget_in_tree(w));
        CHECK(*d == 42);
        ++fired;
    });
    helix::ui::queue_widget_update(widget, [&fired](lv_obj_t* w) {
        CHECK(helix::test::widget_in_tree(w));
        ++fired;
    });

    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(fired == 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "both widget-safe queue forms skip a deleted widget",
                 "[widget_safe][async]") {
    lv_obj_t* widget = lv_obj_create(test_screen());
    int fired = 0;
    auto data = std::make_shared<int>(0);
    std::weak_ptr<int> probe = data;

    helix::ui::queue_update<std::shared_ptr<int>>(
        widget, std::make_unique<std::shared_ptr<int>>(std::move(data)),
        [&fired](lv_obj_t*, std::shared_ptr<int>*) { ++fired; });
    helix::ui::queue_widget_update(widget, [&fired](lv_obj_t*) { ++fired; });
    lv_obj_delete(widget);

    helix::ui::UpdateQueue::instance().drain();
    CHECK(fired == 0);
    CHECK(probe.expired()); // the payload is freed even when skipped
}
