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

TEST_CASE("A configured threshold below 15 is honoured on a low-RAM board", "[gcode][streaming]") {
    // The 15% low-RAM share is a cap on big configured values, not a floor on
    // small ones: a user's 10 must stay 10, or a memory-starved board silently
    // full-parses files the smaller ceiling was meant to stream.
    const char* key = "/gcode_viewer/streaming_threshold_percent";
    helix::Config* config = helix::Config::get_instance();
    const int original = config->get<int>(key, 40);
    struct Restore {
        helix::Config* config;
        const char* key;
        int value;
        ~Restore() {
            config->set<int>(key, value);
        }
    } restore{config, key, original};

    config->set<int>(key, 10);
    REQUIRE(get_streaming_threshold_percent() == 10);

    // 2GB board, 512MB available: 10% of it over the 15x expansion is a
    // ~3.4MB ceiling; the 15% cap would give ~5.1MB. A 4.5MB file sits between
    // the two, so it streams only while the configured 10 is in force.
    auto mem = make_mem(2 * kGbKb, 512 * KB);
    REQUIRE(mem.is_low_ram_device());
    REQUIRE(should_use_gcode_streaming(size_t(4.5 * MB), mem));
    REQUIRE_FALSE(should_use_gcode_streaming(3 * MB, mem));
}

// The "streaming" config section feeds the same decision

namespace {
template <typename T> struct ScopedConfigValue {
    const char* key;
    T original;
    ScopedConfigValue(const char* k, T value)
        : key(k), original(helix::Config::get_instance()->get<T>(k, T{})) {
        helix::Config::get_instance()->set<T>(key, value);
    }
    ~ScopedConfigValue() {
        helix::Config::get_instance()->set<T>(key, original);
    }
};
} // namespace

TEST_CASE("force_streaming in the streaming section forces streaming mode", "[gcode][streaming]") {
    ScopedConfigValue<std::string> mode("/gcode_viewer/streaming_mode", "auto");
    ScopedConfigValue<bool> force("/streaming/force_streaming", true);
    CHECK(get_gcode_streaming_mode() == GCodeStreamingMode::ON);
}

TEST_CASE("threshold_mb streams files above it even when RAM would allow a full load",
          "[gcode][streaming]") {
    ScopedConfigValue<int> threshold("/streaming/threshold_mb", 2);
    auto mem = make_mem(8 * kGbKb, 4 * kGbKb); // RAM alone would full-load ~109MB
    CHECK(should_use_gcode_streaming(3 * MB, mem));
    CHECK_FALSE(should_use_gcode_streaming(1 * MB, mem));
}

TEST_CASE("gcode_viewer_should_stream: the opt-out counts only for a 3D parse that fits",
          "[gcode][streaming]") {
    // The full parse has no memory budget of its own, so this is what stands between a
    // large file and an OOM kill. Without the opt-out the size rule decides alone, and the
    // opt-out never forces streaming.
    for (const bool opted_out : {false, true}) {
        for (const bool renders_3d : {false, true}) {
            for (const bool fits : {false, true}) {
                CAPTURE(opted_out, renders_3d, fits);
                CHECK(helix::gcode_viewer_should_stream(opted_out, renders_3d, fits, true) ==
                      !(opted_out && renders_3d && fits));
                CHECK_FALSE(helix::gcode_viewer_should_stream(opted_out, renders_3d, fits, false));
            }
        }
    }
}
