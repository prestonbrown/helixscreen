// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_streaming_config.cpp
 * @brief Unit tests for G-code streaming configuration and the low-RAM threshold cap
 */

#include "config.h"
#include "gcode_streaming_config.h"
#include "memory_utils.h"

#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Helper to create MemoryInfo with specific total RAM (in KB)
static MemoryInfo make_mem(size_t total_kb, size_t available_kb = 0) {
    MemoryInfo mem;
    mem.total_kb = total_kb;
    mem.available_kb = available_kb;
    mem.free_kb = available_kb;
    return mem;
}

static constexpr size_t KB = 1024;
static constexpr size_t MB = 1024 * 1024;
static constexpr size_t kGbKb = 1024ULL * 1024; // 1GB in KB

TEST_CASE("is_low_ram_device is the 2GB-and-under tier", "[gcode]") {
    const std::pair<size_t, bool> rows[] = {
        {1 * kGbKb, true},  {2 * kGbKb, true},  {2 * kGbKb + 1, false},
        {4 * kGbKb, false}, {8 * kGbKb, false}, {16 * kGbKb, false},
        {0, false}, // unknown
    };
    for (const auto& [total_kb, low] : rows) {
        CAPTURE(total_kb);
        CHECK(make_mem(total_kb).is_low_ram_device() == low);
    }
}

TEST_CASE("should_use_gcode_streaming: a file that does not fit the parse streams", "[gcode]") {
    // A low-RAM board gets a smaller share of available memory, a fit check and not a
    // force: a Pi 3B (856MB, ~600MB free) must load 3D for a Benchy. Unknown available
    // memory falls back to a 2MB rule.
    struct Row {
        size_t total_kb, available_kb, file;
        bool stream;
    };
    const Row rows[] = {
        {2 * kGbKb, 512 * KB, 100 * KB, false},
        {856 * 1024, 600 * 1024, 2970 * KB, false},
        {856 * 1024, 600 * 1024, 45 * MB, true},
        {856 * 1024, 200 * 1024, 2970 * KB, true}, // memory collapsed
        {8 * kGbKb, 4 * kGbKb, 1 * MB, false},
        {8 * kGbKb, 4 * kGbKb, 200 * MB, true},
        {8 * kGbKb, 0, 1 * MB, false},
        {8 * kGbKb, 0, 3 * MB, true},
    };
    for (const auto& r : rows) {
        CAPTURE(r.total_kb, r.available_kb, r.file);
        CHECK(should_use_gcode_streaming(r.file, make_mem(r.total_kb, r.available_kb)) == r.stream);
    }
}
