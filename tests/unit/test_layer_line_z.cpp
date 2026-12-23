// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_layer_line_z.cpp
 * @brief Which Z height the print status layer line shows (#2055).
 *
 * Run with: ./build/bin/helix-tests "[layer_line_z]"
 *
 * The numbers model a 6-layer print, 0.25mm first layer and 0.2mm layers
 * (top 1.25mm), whose cancel parks the head at 110.2mm.
 */

#include "layer_line_z.h"

#include "../catch_amalgamated.hpp"

using helix::layer_line_z_centimm;

namespace {
constexpr int kParkZ = 11020;
constexpr double kFirst = 0.25;
constexpr double kHeight = 0.2;
} // namespace

TEST_CASE("Layer line Z: live Z while printing, the layer's height once ended", "[layer_line_z]") {
    struct Row {
        const char* name;
        bool printing;
        int z;
        int layer;
        double first;
        double height;
        int want;
    };
    const Row rows[] = {
        {"printing", true, 65, 3, kFirst, kHeight, 65},
        {"Z-hop is still live Z", true, 105, 3, kFirst, kHeight, 105},
        {"printing, geometry unknown", true, 65, 3, 0.0, 0.0, 65},
        {"cancelled on layer 1", false, kParkZ, 1, kFirst, kHeight, 25},
        {"cancelled on layer 4", false, kParkZ, 4, kFirst, kHeight, 85},
        {"complete: the model's top", false, kParkZ, 6, kFirst, kHeight, 125},
        {"first layer height unknown", false, kParkZ, 4, 0.0, kHeight, 80},
        {"ended, geometry unknown", false, kParkZ, 3, 0.0, 0.0, 0},
        {"ended, no layer reached", false, kParkZ, 0, kFirst, kHeight, 0},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(layer_line_z_centimm(r.printing, r.z, r.layer, r.first, r.height) == r.want);
    }
}
