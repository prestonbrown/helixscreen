// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl_assert_handler.h"

namespace helix::test {

/// Counts the LVGL asserts that fire while it lives (a layout that never settles, an
/// invalidate during render), and puts the previous handler back when it ends.
class LvglAssertCount {
  public:
    LvglAssertCount() : prev_(g_helix_assert_cpp_callback) {
        fired() = 0;
        g_helix_assert_cpp_callback = &LvglAssertCount::count;
    }
    ~LvglAssertCount() {
        g_helix_assert_cpp_callback = prev_;
    }
    LvglAssertCount(const LvglAssertCount&) = delete;
    LvglAssertCount& operator=(const LvglAssertCount&) = delete;

    int count() const {
        return fired();
    }

  private:
    static int& fired() {
        static int n = 0;
        return n;
    }
    static void count(const char*, int, const char*) {
        ++fired();
    }
    helix_assert_callback_t prev_;
};

} // namespace helix::test
