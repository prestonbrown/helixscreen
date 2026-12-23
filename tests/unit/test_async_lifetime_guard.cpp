// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_next_tick.h"

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "async_lifetime_guard.h"

#include <atomic>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Drop what a previous test left in the skip-counter store.
void drain_skip_counters() {
    (void)helix::async_lifetime::take_snapshot();
}

} // namespace

TEST_CASE("Tokens expire together on invalidate, and a new one is valid", "[lifetime_guard]") {
    AsyncLifetimeGuard guard;
    for (int generation = 0; generation < 2; ++generation) {
        CAPTURE(generation);
        const auto first = guard.token();
        const auto second = guard.token();
        REQUIRE_FALSE(first.expired());
        REQUIRE(static_cast<bool>(second));
        guard.invalidate();
        REQUIRE(first.expired());
        REQUIRE(second.expired());
        REQUIRE_FALSE(static_cast<bool>(second));
    }
    guard.invalidate(); // with nothing outstanding
    REQUIRE_FALSE(guard.token().expired());
}

TEST_CASE_METHOD(LVGLTestFixture, "Guard defer runs only while its generation is alive",
                 "[lifetime_guard]") {
    bool valid = false, invalidated = false, next_generation = false, destroyed = false;
    AsyncLifetimeGuard guard;
    guard.defer([&]() { valid = true; });
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(valid);

    guard.defer("test::tagged", [&]() { invalidated = true; });
    guard.invalidate();
    guard.defer([&]() { next_generation = true; });
    {
        AsyncLifetimeGuard short_lived;
        short_lived.defer([&]() { destroyed = true; });
    }
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(invalidated);
    CHECK_FALSE(destroyed);
    CHECK(next_generation);
}

TEST_CASE_METHOD(LVGLTestFixture, "Token defer runs only while its generation is alive",
                 "[lifetime_guard]") {
    bool valid = false, queued_first = false, queued_after = false, destroyed = false,
         renewed = false;
    AsyncLifetimeGuard guard;
    const auto first = guard.token();
    first.defer([&]() { valid = true; });
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(valid);

    first.defer([&]() { queued_first = true; }); // queued, then invalidated before the drain
    guard.invalidate();
    first.defer("test::tagged", [&]() { queued_after = true; });
    guard.token().defer([&]() { renewed = true; });
    // A token outlives its guard.
    auto owner = std::make_unique<AsyncLifetimeGuard>();
    const auto orphan = owner->token();
    owner.reset();
    orphan.defer([&]() { destroyed = true; });

    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(queued_first);
    CHECK_FALSE(queued_after);
    CHECK_FALSE(destroyed);
    CHECK(renewed);
}

// Strict mode aborts on a bg-thread expired(); this turns it off for a test that makes one.
struct BgDetectorFixture {
    BgDetectorFixture() {
        helix::internal::set_strict_bg_check(false);
    }
    ~BgDetectorFixture() {
        helix::internal::set_strict_bg_check(true);
    }
};

TEST_CASE_METHOD(BgDetectorFixture, "expired() and expired_no_lvgl() answer right on both threads",
                 "[lifetime_guard][bg_detector]") {
    helix::internal::set_main_thread_id();
    REQUIRE(helix::internal::on_main_thread());
    AsyncLifetimeGuard guard;
    const auto alive = guard.token();
    CHECK_FALSE(alive.expired());
    CHECK_FALSE(alive.expired_no_lvgl());

    bool bg_on_main = true;
    int wrong = 0;
    std::thread([&]() {
        bg_on_main = helix::internal::on_main_thread();
        // The same callsite firing many times stays quiet and correct.
        for (int i = 0; i < 1000; ++i) {
            wrong += alive.expired() ? 1 : 0;
        }
    }).join();
    CHECK_FALSE(bg_on_main);
    CHECK(wrong == 0);

    // Strict mode on: a call that reaches the bg detector aborts the process.
    helix::internal::set_strict_bg_check(true);
    bool saw_alive = false;
    std::thread([&]() { saw_alive = !alive.expired_no_lvgl(); }).join();
    CHECK(saw_alive);

    guard.invalidate();
    const auto renewed = guard.token();
    CHECK(alive.expired());
    CHECK(alive.expired_no_lvgl());
    CHECK_FALSE(renewed.expired_no_lvgl());
    bool saw_expired = false;
    std::thread([&]() { saw_expired = alive.expired_no_lvgl(); }).join();
    CHECK(saw_expired);
    helix::internal::set_strict_bg_check(false);
    std::thread([&]() { saw_expired = alive.expired(); }).join();
    CHECK(saw_expired);
}

TEST_CASE_METHOD(BgDetectorFixture, "Thread safety — concurrent token and invalidate",
                 "[lifetime_guard][slow]") {
    AsyncLifetimeGuard guard;
    std::atomic<bool> stop{false};
    std::atomic<int> token_count{0};
    std::atomic<int> invalidate_count{0};

    // Thread 1: repeatedly create tokens and check them
    std::thread reader([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            auto tok = guard.token();
            // Just exercise expired() — result may vary due to races, but must not crash
            (void)tok.expired();
            token_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Thread 2: repeatedly invalidate
    std::thread writer([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            guard.invalidate();
            invalidate_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    // Let them race for a short time
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true, std::memory_order_relaxed);

    reader.join();
    writer.join();

    // If we got here without crashing, the test passed
    REQUIRE(token_count.load() > 0);
    REQUIRE(invalidate_count.load() > 0);
}

// Skip-rate telemetry: the helix::async_lifetime counters

TEST_CASE("async_lifetime counts skips per tag and a snapshot releases the slots",
          "[lifetime_guard][telemetry]") {
    using helix::async_lifetime::note_skipped;
    using helix::async_lifetime::take_snapshot;
    drain_skip_counters();
    auto snap = take_snapshot();
    REQUIRE(snap.entries.empty());
    REQUIRE(snap.total == 0);
    REQUIRE(snap.other_count == 0);

    for (const char* tag : {"TagB", "TagA", "TagA", "TagA"}) {
        note_skipped(tag);
    }
    note_skipped(nullptr);
    note_skipped(nullptr);
    snap = take_snapshot();
    REQUIRE(snap.total == 6);
    REQUIRE(snap.entries.size() == 3);
    CHECK(snap.entries[0].tag == "TagA"); // sorted by count
    CHECK(snap.entries[0].count == 3);
    CHECK(snap.entries[1].tag == "(null)");
    CHECK(snap.entries[1].count == 2);
    CHECK(snap.entries[2].tag == "TagB");
    CHECK(snap.entries[2].count == 1);
    CHECK(snap.other_count == 0);
    CHECK(take_snapshot().total == 0);

    // Tags are interned by pointer: twice as many as there are slots overflow by half.
    const size_t slots = helix::async_lifetime::kMaxTrackedTags;
    std::vector<std::string> owners(2 * slots);
    for (size_t i = 0; i < owners.size(); ++i) {
        owners[i] = "overflow_tag_" + std::to_string(i);
        note_skipped(owners[i].c_str());
    }
    snap = take_snapshot();
    REQUIRE(snap.total == 2 * slots);
    REQUIRE(snap.other_count == slots);
    REQUIRE(snap.entries.size() == slots + 1);
    CHECK(snap.entries.front().tag == "(other)");
    CHECK(snap.entries.front().count == slots);

    // Every slot was handed back, so a producer hot only in a later window is still
    // named, and one hot in consecutive windows counts fresh.
    for (size_t i = 0; i + 1 < slots; ++i) {
        note_skipped(owners[i].c_str());
    }
    note_skipped("producer");
    REQUIRE(take_snapshot().other_count == 0);
    note_skipped("producer");
    snap = take_snapshot();
    CHECK(snap.total == 1);
    CHECK(snap.other_count == 0);
    REQUIRE(snap.entries.size() == 1);
    CHECK(snap.entries[0].tag == "producer");
    CHECK(snap.entries[0].count == 1);
}

// The skip rate only means something if no defer form escapes the counter.
TEST_CASE_METHOD(LVGLTestFixture, "Every skipped defer and bg_cb is counted under its tag",
                 "[lifetime_guard][telemetry]") {
    drain_skip_counters();
    AsyncLifetimeGuard guard;
    int ran = 0;
    guard.defer("test::runs", [&]() { ++ran; });
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(ran == 1);
    CHECK(helix::async_lifetime::take_snapshot().total == 0);

    const auto tok = guard.token();
    guard.defer([&]() { ++ran; });
    guard.defer("test::guard_tagged", [&]() { ++ran; });
    tok.defer([&]() { ++ran; });
    auto cb = guard.bg_cb("test::bg_cb", [&](int) { ++ran; });
    guard.invalidate();
    tok.defer("test::token_tagged", [&]() { ++ran; });
    cb(42); // queues; skips on the drain
    {
        AsyncLifetimeGuard short_lived;
        short_lived.defer("test::destroyed", [&]() { ++ran; });
    }
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(ran == 1);

    const auto snap = helix::async_lifetime::take_snapshot();
    CHECK(snap.total == 6);
    std::set<std::string> tags;
    for (const auto& e : snap.entries) {
        tags.insert(e.tag);
    }
    for (const char* tag :
         {"test::guard_tagged", "test::bg_cb", "test::token_tagged", "test::destroyed"}) {
        CAPTURE(tag);
        CHECK(tags.count(tag) == 1);
    }
}

// A bg_cb wrapper built on the main thread and invoked from a background
// thread runs its body on the main thread, with the argument copied across.
TEST_CASE_METHOD(LVGLTestFixture, "AsyncLifetimeGuard::bg_cb marshals a bg call to main",
                 "[lifetime_guard]") {
    AsyncLifetimeGuard guard;
    const auto main_id = std::this_thread::get_id();
    std::thread::id ran_on;
    std::string got;

    auto cb = guard.bg_cb("TestProducer::bg_marshal", [&](const std::string& v) {
        ran_on = std::this_thread::get_id();
        got = v;
    });
    std::thread([&cb] { cb(std::string("from-bg")); }).join();

    REQUIRE(got.empty());
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(got == "from-bg");
    REQUIRE(ran_on == main_id);
}

// run_next_tick

TEST_CASE_METHOD(LVGLTestFixture, "run_next_tick token form skips an invalidated owner",
                 "[lifetime_guard][next_tick]") {
    AsyncLifetimeGuard guard;
    bool ran = false;

    helix::ui::run_next_tick(guard.token(), [&ran]() { ran = true; });
    guard.invalidate();
    lv_timer_handler_safe();

    REQUIRE_FALSE(ran);
}

TEST_CASE_METHOD(LVGLTestFixture, "run_next_tick runs on the next tick, not inline",
                 "[lifetime_guard][next_tick]") {
    AsyncLifetimeGuard guard;
    int guarded = 0;
    int unowned = 0;

    helix::ui::run_next_tick(guard.token(), [&guarded]() { ++guarded; });
    helix::ui::run_next_tick([&unowned]() { ++unowned; });
    REQUIRE(guarded == 0);
    REQUIRE(unowned == 0);

    lv_timer_handler_safe();
    REQUIRE(guarded == 1);
    REQUIRE(unowned == 1);
}
