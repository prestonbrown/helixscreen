// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/armed_timers.h"
#include "core/coalesced_timer.h"
#include "lvgl/lvgl.h"
#include "src/ui/filament/ui_filament_path_internal.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

TEST_CASE_METHOD(LVGLTestFixture, "CoalescedTimer: destructor cancels pending timer",
                 "[coalesced_timer]") {
    // A destructor that leaves the timer armed fires timer_cb() into a callback
    // whose storage is gone - a live main-thread crash source. The flag below is
    // held in a shared_ptr so it outlives the timer and can be read afterwards.
    auto fired = std::make_shared<bool>(false);
    const void* timer_addr = nullptr;
    int pointing_before = 0;

    {
        CoalescedTimer timer(20);
        timer.schedule([fired]() { *fired = true; });
        REQUIRE(timer.pending());

        timer_addr = &timer;
        pointing_before = helix::test::armed_timer_count(timer_addr);
        REQUIRE(pointing_before >= 1); // our own armed timer, at least
    } // destructor must cancel()

    // Checked before pumping, and by pointer comparison only: cancel() nulls the
    // timer's user_data, so a destructor that skips it shows up here cleanly
    // instead of by running the leaked callback into freed memory.
    //
    // There is no timer-count check to pair with this. cancel() routes through
    // lv_timer_cancel_safe(), which neuters the timer and leaves lv_timer_handler
    // to reap it, so the timer is still linked at this point either way.
    REQUIRE(helix::test::armed_timer_count(timer_addr) == pointing_before - 1);

    // Well past the 20ms period.
    process_lvgl(200);
    REQUIRE_FALSE(*fired);
}

TEST_CASE_METHOD(LVGLTestFixture, "CoalescedTimer: move transfers pending timer",
                 "[coalesced_timer]") {
    int call_count = 0;
    CoalescedTimer timer1(10);
    timer1.schedule([&call_count]() { call_count++; });
    REQUIRE(timer1.pending());

    CoalescedTimer timer2(std::move(timer1));
    REQUIRE_FALSE(timer1.pending());
    REQUIRE(timer2.pending());

    process_lvgl(50);
    REQUIRE(call_count == 1);
}

// schedule_once(), leading-edge coalescing
//
// The premise case comes first: lv_async_call() does not collapse repeat
// (cb, user_data) pairs, which a render-path caller might assume; that is why
// schedule_once() exists.

// A burst of setters in one tick must schedule ONE canvas refresh.
//
// Every filament_path_canvas setter marks its layers dirty and asks for an
// out-of-render-pass canvas refresh. A state update is never one setter, the
// AMS panel pushes topology, slot count, active slot, segment and colour in the
// same tick, so the scheduling path decides whether that costs one refresh or
// one per setter.
//
// lv_async_call cannot make that decision: it mallocs an info struct and creates
// a one-shot timer on every call, with no dedup on (cb, user_data). The
// assertions below are on the timer count precisely because that is where the
// per-call cost lands, and it is the thing an lv_async_call-based path cannot
// satisfy.

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: deleting the widget cancels a pending refresh",
                 "[filament_path][coalesced_timer]") {
    // The refresh callback reaches back through the widget pointer into
    // FilamentPathData, which the delete event frees. A refresh still pending at
    // that point must be retracted, not left to fire on the next tick.
    //
    // Asserted through the widget's own scheduling seam rather than a timer
    // count: cancel() routes through lv_timer_cancel_safe(), which neuters a
    // timer and leaves lv_timer_handler to reap it, so the entry is still linked
    // either way (same reason test_coalesced_timer.cpp compares pointers, not
    // counts). The flag is held in a shared_ptr so it outlives the widget.
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    process_lvgl(60);

    auto* data = helix::ui::fpath::get_data(path);
    REQUIRE(data != nullptr);

    auto fired = std::make_shared<bool>(false);
    data->layers.refresh_timer.schedule_once([fired]() { *fired = true; });
    REQUIRE(data->layers.refresh_timer.pending());

    lv_obj_delete(path);
    REQUIRE(helix::ui::fpath::get_data(path) == nullptr); // data freed

    process_lvgl(100);
    REQUIRE_FALSE(*fired);
}
