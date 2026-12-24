// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_nav.h"

#include "../ui_test_utils.h"
#include "lvgl.h"

namespace helix::test {

/// The open head picker panel, or nullptr, once the push has settled.
inline lv_obj_t* open_head_picker() {
    UITest::advance_ms(50);
    return lv_obj_find_by_name(lv_screen_active(), "head_picker_overlay");
}

/// Back out of the picker as the user does, and let the slide-out finish.
inline void back_out_of_head_picker() {
    helix::nav::go_back();
    UITest::advance_ms(200);
}

} // namespace helix::test
