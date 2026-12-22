// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_overlay_prewarm.cpp
 * @brief The idle prewarm builds one screen per quiet moment, never while busy
 *
 * Run with: ./build/bin/helix-tests "[overlay_prewarm]"
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/kept_overlay_trees.h"
#include "overlay_prewarm.h"
#include "overlay_retention.h"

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
    struct Row {
        const char* name;
        void (*disturb)(PrewarmConditions&);
    };
    const Row rows[] = {
        {"printing or starting a print", [](auto& c) { c.printing = true; }},
        {"memory pressure", [](auto& c) { c.memory_allows = false; }},
        {"Klipper not ready", [](auto& c) { c.klippy_ready = false; }},
        {"an overlay or modal open", [](auto& c) { c.screen_busy = true; }},
        {"a recent touch", [](auto& c) { c.idle_ms = kPrewarmIdleMs - 1; }},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto c = quiet();
        row.disturb(c);
        CHECK_FALSE(helix::ui::prewarm_may_run(c));
    }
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

TEST_CASE("a board that keeps no closed trees runs no prewarm", "[overlay_prewarm]") {
    SECTION("below the good RAM tier, retention is never possible") {
        helix::MemoryInfo small;
        small.total_kb = 110 * 1024;
        small.available_kb = small.free_kb = 60 * 1024;
        CHECK_FALSE(helix::ui::overlay_retention_possible(small));
        helix::MemoryInfo k2;
        k2.total_kb = 493 * 1024;
        k2.available_kb = k2.free_kb = 40 * 1024; // low now, but not for good
        CHECK(helix::ui::overlay_retention_possible(k2));
    }
    SECTION("start() with retention off drops the steps and polls nothing") {
        auto& prewarm = OverlayPrewarm::instance();
        prewarm.stop();
        REQUIRE_FALSE(helix::ui::OverlayRetention::instance().may_ever_retain());
        prewarm.add("a", [] {});
        prewarm.start();
        CHECK_FALSE(prewarm.polling());
        CHECK(prewarm.pending() == 0);
        prewarm.stop();
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a board that keeps closed trees polls for a quiet moment",
                 "[overlay_prewarm]") {
    helix::test::KeptOverlayTrees kept;
    auto& prewarm = OverlayPrewarm::instance();
    prewarm.stop();
    prewarm.add("a", [] {});
    prewarm.start();
    CHECK(prewarm.polling());
    CHECK(prewarm.pending() == 1);
    prewarm.stop();
    CHECK_FALSE(prewarm.polling());
}
