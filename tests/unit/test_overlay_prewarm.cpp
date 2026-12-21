// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_overlay_prewarm.cpp
 * @brief The idle prewarm builds one screen per quiet moment, never while busy
 *
 * Run with: ./build/bin/helix-tests "[overlay_prewarm]"
 */

#include "overlay_prewarm.h"

#include "../catch_amalgamated.hpp"

using helix::ui::kPrewarmIdleMs;
using helix::ui::OverlayPrewarm;
using helix::ui::PrewarmConditions;

namespace {

PrewarmConditions quiet() {
    PrewarmConditions c;
    c.klippy_ready = true;
    c.printing = false;
    c.screen_busy = false;
    c.idle_ms = kPrewarmIdleMs;
    c.memory_allows = true;
    return c;
}

} // namespace

TEST_CASE("prewarm runs only in a quiet moment", "[overlay_prewarm]") {
    CHECK(helix::ui::prewarm_may_run(quiet()));

    auto c = quiet();
    SECTION("not while printing or starting a print") {
        c.printing = true;
    }
    SECTION("not under memory pressure") {
        c.memory_allows = false;
    }
    SECTION("not before Klipper is ready") {
        c.klippy_ready = false;
    }
    SECTION("not with an overlay or modal open") {
        c.screen_busy = true;
    }
    SECTION("not within the idle time of a touch") {
        c.idle_ms = kPrewarmIdleMs - 1;
    }
    CHECK_FALSE(helix::ui::prewarm_may_run(c));
}

TEST_CASE("prewarm builds one queued screen per tick, in order", "[overlay_prewarm]") {
    auto& prewarm = OverlayPrewarm::instance();
    prewarm.stop();
    std::string built;
    prewarm.add("a", [&] { built += "a"; });
    prewarm.add("b", [&] { built += "b"; });

    auto printing = quiet();
    printing.printing = true;
    CHECK_FALSE(prewarm.tick(printing));
    auto pressure = quiet();
    pressure.memory_allows = false;
    CHECK_FALSE(prewarm.tick(pressure));
    CHECK(built.empty());
    CHECK(prewarm.pending() == 2);

    CHECK(prewarm.tick(quiet()));
    CHECK(built == "a");
    CHECK(prewarm.tick(quiet()));
    CHECK(built == "ab");
    CHECK_FALSE(prewarm.tick(quiet()));
    prewarm.stop();
}
