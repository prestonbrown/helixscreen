// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// LVGL's deferred object deletes, run on demand.
//
// lv_obj_delete_async() queues the delete as an lv_async_call(), and those run
// when lv_timer_handler() next finds their timer. The XML engine leans on it: a
// rebuilt <if> or <repeat> parks its outgoing branch under a hidden object on
// lv_layer_top() and defers that object's delete. A teardown that pumps no tick
// keeps every such branch for the rest of the process, and every later layout,
// refresh and subject change walks them all.
//
// lv_timer_handler() would free them, and fire every other due timer with them,
// a timer of a widget the case left behind included. This runs the deferred
// deletes and nothing else.
//
// LVGL gives no handle on that queue, so its shape is read at run time and
// never assumed: one lv_async_call() and one lv_obj_delete_async() of this
// helper's own show which callback the async timers share and which payload is
// the delete, and a timer is touched only when both match. Should LVGL move
// either out of reach, nothing runs and the answer is 0.

#include "lvgl/lvgl.h"
#include "lvgl/lvgl_private.h"

namespace helix::test {

namespace detail {

/// What lv_async_call() gives its timer as user data: the callback, then its
/// argument.
struct AsyncCall {
    void (*cb)(void*);
    void* argument;
};

/// Which of LVGL's timers are deferred deletes: read once, from probes of ours.
struct DeferredDeleteShape {
    lv_timer_cb_t async_timer_cb = nullptr;
    void (*delete_cb)(void*) = nullptr;
    bool read = false;
};

inline lv_ll_t* lv_timer_list() {
    return &LV_GLOBAL_DEFAULT()->timer_state.timer_ll;
}

inline lv_timer_t* lv_timer_after(lv_timer_t* timer) {
    return static_cast<lv_timer_t*>(lv_ll_get_next(lv_timer_list(), timer));
}

inline lv_timer_t* lv_first_timer() {
    return static_cast<lv_timer_t*>(lv_ll_get_head(lv_timer_list()));
}

/// The payload of the newest timer, which a timer created a moment ago is.
/// False when there is none.
inline bool lv_newest_async_call(AsyncCall& call) {
    const lv_timer_t* newest = lv_first_timer();
    if (newest == nullptr) {
        return false;
    }
    call = *static_cast<const AsyncCall*>(newest->user_data);
    return true;
}

inline DeferredDeleteShape read_deferred_delete_shape() {
    DeferredDeleteShape shape;
    // One async call that is no delete: its timer shows the callback they share.
    auto probe = [](void* seen) { *static_cast<bool*>(seen) = true; };
    bool seen = false;
    if (lv_async_call(probe, &seen) != LV_RESULT_OK) {
        return shape;
    }
    AsyncCall call{};
    if (lv_newest_async_call(call) && call.cb == probe && call.argument == &seen) {
        shape.async_timer_cb = lv_first_timer()->timer_cb;
    }
    lv_async_call_cancel(probe, &seen);
    if (shape.async_timer_cb == nullptr) {
        return shape;
    }

    // One deferred delete of a scratch object: its payload shows the callback a
    // delete is.
    lv_obj_t* scratch = lv_obj_create(lv_layer_top());
    lv_obj_delete_async(scratch);
    if (lv_newest_async_call(call) && lv_first_timer()->timer_cb == shape.async_timer_cb &&
        call.argument == scratch) {
        shape.delete_cb = call.cb;
    }
    // Deleting it takes the deferred delete with it.
    lv_obj_delete(scratch);
    shape.read = shape.delete_cb != nullptr;
    return shape;
}

} // namespace detail

/// Runs the object deletes LVGL holds for its next tick, and nothing else.
/// Returns how many ran: 0 with LVGL not up, or with nothing deferred.
inline int run_pending_object_deletes() {
    if (!lv_is_initialized()) {
        return 0;
    }
    static detail::DeferredDeleteShape shape;
    if (!shape.read) {
        shape = detail::read_deferred_delete_shape();
    }
    if (!shape.read) {
        return 0;
    }
    int ran = 0;
    // A delete can defer another, a widget's delete handler deferring a child,
    // and that timer lands at the head of the list: pass until none is left.
    for (;;) {
        int pass = 0;
        for (lv_timer_t* timer = detail::lv_first_timer(); timer != nullptr;) {
            lv_timer_t* next = detail::lv_timer_after(timer);
            const auto* call = static_cast<const detail::AsyncCall*>(timer->user_data);
            if (timer->timer_cb == shape.async_timer_cb && call->cb == shape.delete_cb) {
                // The async callback deletes its own timer first, then runs the
                // delete.
                timer->timer_cb(timer);
                ++pass;
            }
            timer = next;
        }
        ran += pass;
        if (pass == 0) {
            return ran;
        }
    }
}

} // namespace helix::test
