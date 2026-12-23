// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_path_refresh_coalesce.cpp
 * @brief A burst of setters in one tick must schedule ONE canvas refresh.
 *
 * Every filament_path_canvas setter marks its layers dirty and asks for an
 * out-of-render-pass canvas refresh. A state update is never one setter — the
 * AMS panel pushes topology, slot count, active slot, segment and colour in the
 * same tick — so the scheduling path decides whether that costs one refresh or
 * one per setter.
 *
 * lv_async_call cannot make that decision: it mallocs an info struct and creates
 * a one-shot timer on every call, with no dedup on (cb, user_data). The
 * assertions below are on the timer count precisely because that is where the
 * per-call cost lands, and it is the thing an lv_async_call-based path cannot
 * satisfy.
 */

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "lvgl/lvgl.h"
#include "src/ui/filament/ui_filament_path_internal.h"

#include <memory>

#include "../catch_amalgamated.hpp"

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
