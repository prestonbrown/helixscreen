// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "flush_stride.h"

#include <lvgl/lvgl.h>

#include "../catch_amalgamated.hpp"

// helix::flush_px_map_stride: the one dbuf-stride-or-fallback rule every flush-path px_map
// consumer derives its row pitch from (prestonbrown/helixscreen#1610).

TEST_CASE("flush_px_map_stride takes the buffer's pitch, else computes one", "[display][1610]") {
    // A 100px XRGB8888 row is 400 bytes tight; a DRM dumb buffer hands back 832.
    lv_draw_buf_t dbuf{};
    dbuf.header.stride = 832;
    CHECK(helix::flush_px_map_stride(&dbuf, 100, LV_COLOR_FORMAT_XRGB8888) == 832);
    CHECK(helix::flush_px_map_stride(nullptr, 40, LV_COLOR_FORMAT_XRGB8888) ==
          lv_draw_buf_width_to_stride(40, LV_COLOR_FORMAT_XRGB8888));
    // A zero stride is an untrustworthy header: stepping 0 bytes per row recolors one row.
    dbuf.header.stride = 0;
    CHECK(helix::flush_px_map_stride(&dbuf, 30, LV_COLOR_FORMAT_RGB565) ==
          lv_draw_buf_width_to_stride(30, LV_COLOR_FORMAT_RGB565));
}
