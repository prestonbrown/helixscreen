// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/armed_timers.h"
#include "core/operation_timeout_guard.h"
#include "subject_managed_panel.h"

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Number of timers currently linked into LVGL's timer list.
int count_lvgl_timers() {
    int n = 0;
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
        n++;
    }
    return n;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "OperationTimeoutGuard: begin and end track the active state",
                 "[operation_timeout_guard]") {
    for (const bool with_subject : {false, true}) {
        CAPTURE(with_subject);
        OperationTimeoutGuard guard;
        SubjectManager subjects;
        if (with_subject) {
            guard.init_subject("test_guard_subject", subjects);
        }
        REQUIRE((guard.subject() != nullptr) == with_subject);
        auto check = [&](bool active) {
            CHECK(guard.is_active() == active);
            if (with_subject) {
                CHECK(lv_subject_get_int(guard.subject()) == (active ? 1 : 0));
            }
        };

        check(false);
        guard.end(); // without a begin
        check(false);
        guard.begin(30000, [] {});
        check(true);
        guard.begin(30000, [] {}); // replaces the timer
        check(true);
        guard.end();
        check(false);
        guard.end(); // twice
        check(false);
    }
}

// A leaked lv_timer comes due and reads the freed guard through its user_data. The
// dangling-pointer count is checked before any pumping, so a leak fails cleanly.

TEST_CASE_METHOD(LVGLTestFixture,
                 "OperationTimeoutGuard: destructor cancels the timer when a subject is bound",
                 "[operation_timeout_guard]") {
    auto fired = std::make_shared<bool>(false);
    const int timers_before = count_lvgl_timers();
    const void* guard_addr = nullptr;
    int pointing_before = 0;

    {
        // subjects must deinit while the guard, which owns subject_, is still alive.
        // Nothing is torn down by hand: the destructor is under test.
        OperationTimeoutGuard guard;
        SubjectManager subjects;
        guard.init_subject("test_guard_dtor_subject", subjects);
        guard.begin(20, [fired] { *fired = true; });
        guard_addr = &guard;

        REQUIRE(guard.is_active());
        REQUIRE(lv_subject_get_int(guard.subject()) == 1);
        REQUIRE(count_lvgl_timers() == timers_before + 1);
        pointing_before = helix::test::armed_timer_count(guard_addr);
        REQUIRE(pointing_before >= 1);
    }

    REQUIRE(helix::test::armed_timer_count(guard_addr) == pointing_before - 1);
    REQUIRE(count_lvgl_timers() == timers_before);

    process_lvgl(200);
    REQUIRE_FALSE(*fired);
}

// LVGL dispatch canaries. process_lvgl() runs due one-shots itself and never
// enters LVGL's dispatch loop, so these call lv_timer_handler() directly, with
// every timer they did not create paused so the pass runs theirs alone.

namespace {

bool timer_linked(const lv_timer_t* timer) {
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
        if (t == timer) {
            return true;
        }
    }
    return false;
}

/// One lv_timer_handler() pass over @p ours alone.
void run_handler_over(std::initializer_list<lv_timer_t*> ours) {
    std::vector<lv_timer_t*> paused_here;
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
        if (std::find(ours.begin(), ours.end(), t) == ours.end() && !lv_timer_get_paused(t)) {
            lv_timer_pause(t);
            paused_here.push_back(t);
        }
    }

    lv_tick_inc(50);
    lv_timer_handler();

    for (lv_timer_t* t : paused_here) {
        lv_timer_resume(t);
    }
}

} // namespace

// Canary for OperationTimeoutGuard::cancel_timer(). lv_timer_create() inserts at
// the head, so a one-shot created after the guard's timer runs first with the
// guard's timer as the handler's saved next. Ending the guard from that callback
// deletes the saved next, which is safe only because lv_timer_handler() restarts
// its walk once state.timer_deleted is set. Losing the restart is a use-after-free
// that a plain build need not notice; AddressSanitizer does.
TEST_CASE_METHOD(LVGLTestFixture, "OperationTimeoutGuard: another timer's callback ends the guard",
                 "[operation_timeout_guard]") {
    const int timers_before = count_lvgl_timers();
    auto fired = std::make_shared<bool>(false);
    auto guard = std::make_unique<OperationTimeoutGuard>();
    guard->begin(60000, [fired] { *fired = true; });
    lv_timer_t* guard_timer = guard->pending_timer();
    REQUIRE(guard_timer != nullptr);

    lv_timer_t* ender = lv_timer_create(
        [](lv_timer_t* t) {
            static_cast<std::unique_ptr<OperationTimeoutGuard>*>(lv_timer_get_user_data(t))
                ->reset();
        },
        0, &guard);
    lv_timer_set_repeat_count(ender, 1);
    // It points at this frame's guard, so it must not outlive a failed check.
    const bool guard_timer_next = lv_timer_get_next(ender) == guard_timer;
    if (!guard_timer_next) {
        lv_timer_delete(ender);
    }
    REQUIRE(guard_timer_next);

    run_handler_over({ender, guard_timer});

    // The restart is also the pass that retires the spent one-shot, so it must
    // be gone here; it points at this frame's guard, so it never outlives it.
    const bool ender_left = timer_linked(ender);
    if (ender_left) {
        lv_timer_delete(ender);
    }
    REQUIRE_FALSE(ender_left);
    REQUIRE(guard == nullptr);
    REQUIRE_FALSE(*fired);
    REQUIRE(count_lvgl_timers() == timers_before);
}
