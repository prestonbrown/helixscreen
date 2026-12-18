// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// This file includes the LVGL hook header and nothing that declares the hook,
// as a C++ source calling LV_HELIX_ASSERT_LVGL_THREAD() does. The header must
// give the declaration C linkage on its own: with C++ linkage the weak
// reference names a symbol nobody defines, resolves to null, and the check
// never runs.
// TEST_MIRROR_OK: including include/system/lvgl_thread_check.h would give the hook C linkage here
// and hide the fault
#include "lvgl/src/misc/lv_helix_thread_check.h"

#include "../catch_amalgamated.hpp"

static_assert(LV_HELIX_THREAD_CHECK, "the test build compiles the LVGL thread check in");

TEST_CASE("lvgl_thread_check hook resolves from a C++ file that includes only the LVGL header",
          "[lvgl_thread_check]") {
    REQUIRE(&helix_lvgl_thread_check != nullptr);
}
