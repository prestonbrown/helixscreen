// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef __linux__

#include "../../include/fbdev_size_helper.h"

#include <linux/fb.h>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("fb_size_from_var_screeninfo: reports the physical size", "[fbdev_size]") {
    struct Row {
        const char* name;
        uint32_t xres, yres, yvirtual;
        bool valid;
    };
    const Row rows[] = {
        {"plain", 800, 480, 480, true},
        {"double-buffered", 1024, 600, 1200, true},
        {"zero", 0, 0, 0, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        struct fb_var_screeninfo v {};
        v.xres = row.xres;
        v.yres = row.yres;
        v.xres_virtual = row.xres;
        v.yres_virtual = row.yvirtual;
        const auto size = fb_size_from_var_screeninfo(v);
        CHECK(size.valid == row.valid);
        if (row.valid) {
            CHECK(size.width == static_cast<int>(row.xres));
            CHECK(size.height == static_cast<int>(row.yres));
        }
    }
}

#endif // __linux__
