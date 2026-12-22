// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixnet/link_liveness.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

#include "firmware/helixscreen-esp32/components/helixnet/link_liveness.h"

#include "../catch_amalgamated.hpp"

using helix::net::link_dead;

namespace {
constexpr int64_t S = 1000 * 1000;
constexpr int64_t kBound = 30 * S;
} // namespace

TEST_CASE("Link liveness: dead only with no PONG and no frame past the bound",
          "[esp32][transport]") {
    struct Row {
        const char* name;
        int64_t last_pong;
        int64_t last_frame;
        bool dead;
    };
    // At 100 s, with a 30 s bound.
    const Row rows[] = {
        {"frames flow while PONGs are late", 60 * S, 95 * S, false},
        {"neither", 60 * S, 65 * S, true},
        {"recent PONG on a silent link", 90 * S, 40 * S, false},
        {"before the first connect", 0, 0, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(link_dead(100 * S, row.last_pong, row.last_frame, kBound) == row.dead);
    }
}
