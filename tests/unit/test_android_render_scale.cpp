// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "android_render_scale.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("Android render scale picks the scale for each panel class", "[android][render_scale]") {
    struct Row {
        const char* name;
        int native_w;
        float ddpi;
        float scale;
    };
    const Row rows[] = {
        {"Fire HD 10 (hdpi)", 1920, 240.0f, 1.5f},
        {"Echo Show 5", 960, 195.0f, 1.0f},
        {"280 dpi phone", 2400, 280.0f, 2.0f},
        {"420 dpi phone", 2400, 420.0f, 2.0f},
        {"480 dpi phone, 3200 wide", 3200, 480.0f, 2.0f},
        {"2560-wide hdpi tablet", 2560, 240.0f, 1.5f},
        {"3000-wide hdpi tablet", 3000, 240.0f, 2.0f},
        {"unknown dpi", 1920, 0.0f, 2.0f},
        {"unknown dpi, wide", 4000, 0.0f, 3.0f},
        {"225 dpi boundary", 1600, 225.0f, 1.0f},
        {"just over 225 dpi", 1600, 226.0f, 1.5f},
        {"260 dpi boundary", 1920, 260.0f, 1.5f},
        {"just over 260 dpi", 1920, 261.0f, 2.0f},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(helix_android_render_scale(r.native_w, r.ddpi) == r.scale);
    }
}

TEST_CASE("Android logical size rounds to the nearest pixel", "[android][render_scale]") {
    CHECK(helix_android_logical_size(1920, 1.5f) == 1280);
    CHECK(helix_android_logical_size(1200, 1.5f) == 800);
    CHECK(helix_android_logical_size(2560, 1.5f) == 1707);
    CHECK(helix_android_logical_size(2400, 2.0f) == 1200);
    CHECK(helix_android_logical_size(1001, 2.0f) == 501);
}
