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
// either out of reach, the process stops with the reason: quietly running
// nothing would hand every parked branch back unnoticed.

#include "lvgl/lvgl.h"
#include "lvgl/lvgl_private.h"

#include <cstdio>
#include <cstdlib>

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

/// The payload of the newest timer, once it is known to be an async call's.
/// False when there is none or it carries nothing.
inline bool lv_newest_async_call(lv_timer_cb_t async_timer_cb, AsyncCall& call) {
    const lv_timer_t* newest = lv_first_timer();
    if (newest == nullptr || newest->timer_cb != async_timer_cb || newest->user_data == nullptr) {
        return false;
    }
    call = *static_cast<const AsyncCall*>(newest->user_data);
    return true;
}

/// LVGL moved its deferred deletes out of this helper's reach. Nothing waits
/// that would tell anyone, so the process ends here, with the reason on
/// stderr: the test process's default logger drops what no capture holds.
[[noreturn]] inline void fail_unreadable() {
    std::fputs("pending_object_deletes.h cannot find LVGL's deferred object deletes: "
               "lv_async_call() or lv_obj_delete_async() changed. Parked XML branches stay "
               "on the top layer until this helper follows them.\n",
               stderr);
    std::abort();
}

inline DeferredDeleteShape read_deferred_delete_shape() {
    DeferredDeleteShape shape;
    // One async call that is no delete. A timer made now is the newest, so its
    // callback is the one every async timer shares, and its payload shows the
    // order the callback and its argument sit in.
    auto probe = [](void* seen) { *static_cast<bool*>(seen) = true; };
    bool seen = false;
    if (lv_async_call(probe, &seen) != LV_RESULT_OK) {
        return shape;
    }
    const lv_timer_t* probe_timer = lv_first_timer();
    if (probe_timer == nullptr) {
        lv_async_call_cancel(probe, &seen);
        return shape;
    }
    shape.async_timer_cb = probe_timer->timer_cb;
    AsyncCall call{};
    const bool laid_out_as_expected = lv_newest_async_call(shape.async_timer_cb, call) &&
                                      call.cb == probe && call.argument == &seen;
    lv_async_call_cancel(probe, &seen);
    if (shape.async_timer_cb == nullptr || !laid_out_as_expected) {
        shape.async_timer_cb = nullptr;
        return shape;
    }

    // One deferred delete of a scratch object: its payload shows the callback a
    // delete is.
    lv_obj_t* scratch = lv_obj_create(lv_layer_top());
    lv_obj_delete_async(scratch);
    if (lv_newest_async_call(shape.async_timer_cb, call) && call.argument == scratch) {
        shape.delete_cb = call.cb;
    }
    // Deleting it takes the deferred delete with it.
    lv_obj_delete(scratch);
    shape.read = shape.delete_cb != nullptr;
    return shape;
}

/// The first of LVGL's timers that is a deferred object delete, or null.
inline lv_timer_t* first_deferred_delete(const DeferredDeleteShape& shape) {
    for (lv_timer_t* timer = lv_first_timer(); timer != nullptr; timer = lv_timer_after(timer)) {
        // The payload is read only once the timer is known to be an async
        // call's: any other timer's user data is whatever its owner gave it.
        if (timer->timer_cb != shape.async_timer_cb || timer->user_data == nullptr) {
            continue;
        }
        const auto* call = static_cast<const AsyncCall*>(timer->user_data);
        if (call->cb == shape.delete_cb) {
            return timer;
        }
    }
    return nullptr;
}

} // namespace detail

/// Runs the object deletes LVGL holds for its next tick, and nothing else.
/// Returns how many ran: 0 with LVGL not up, with no display (no object, so
/// no delete, exists without one), or with nothing deferred.
inline int run_pending_object_deletes() {
    if (!lv_is_initialized() || lv_display_get_next(nullptr) == nullptr) {
        return 0;
    }
    static detail::DeferredDeleteShape shape;
    if (!shape.read) {
        shape = detail::read_deferred_delete_shape();
        if (!shape.read) {
            detail::fail_unreadable();
        }
    }
    // Each delete frees an object tree whose delete handlers delete timers of
    // their own, whichever of LVGL's timers those are. So the list is read
    // again after every delete, never walked on from a pointer saved before
    // one. A handler can defer another delete too, which lands at the head of
    // the list: the next lookup takes it.
    int ran = 0;
    while (lv_timer_t* timer = detail::first_deferred_delete(shape)) {
        // LVGL's async callback deletes its own timer first, then runs the
        // delete.
        timer->timer_cb(timer);
        ++ran;
    }
    return ran;
}

} // namespace helix::test
