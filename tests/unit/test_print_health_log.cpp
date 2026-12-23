// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "print_health_log.h"

#include "../catch_amalgamated.hpp"

using helix::format_print_health;
using helix::PrintHealthLog;
using helix::PrintHealthSample;

TEST_CASE("PrintHealthLog logs once per interval, and only during a print", "[print_health]") {
    int samples = 0;
    PrintHealthLog log([&samples] {
        ++samples;
        PrintHealthSample s;
        s.wall_ns = static_cast<uint64_t>(samples) * 60'000'000'000ULL;
        s.process_cpu_ns = static_cast<uint64_t>(samples) * 6'000'000'000ULL;
        return s;
    });
    const uint32_t interval = PrintHealthLog::kIntervalMs;

    SECTION("nothing is sampled or logged while idle") {
        CHECK_FALSE(log.tick(0, false));
        CHECK_FALSE(log.tick(interval * 2, false));
        CHECK(samples == 0);
    }

    SECTION("the first active tick is a baseline, and each interval gives one line") {
        CHECK_FALSE(log.tick(1000, true));
        CHECK(samples == 1);
        CHECK_FALSE(log.tick(1000 + interval - 1, true));
        CHECK(samples == 1); // not due, so nothing is read
        const auto line = log.tick(1000 + interval, true);
        REQUIRE(line);
        CHECK(line->rfind("cpu=10.0%", 0) == 0);
        CHECK_FALSE(log.tick(1000 + interval + 1, true));
    }

    SECTION("time between prints is never measured") {
        CHECK_FALSE(log.tick(0, true));
        CHECK_FALSE(log.tick(1000, false));
        CHECK_FALSE(log.tick(interval * 5, true)); // a new baseline, not a line
        CHECK(log.tick(interval * 6, true));
    }

    SECTION("the tick counter wrapping does not stop the log") {
        const uint32_t near_wrap = UINT32_MAX - 1000;
        CHECK_FALSE(log.tick(near_wrap, true));
        CHECK(log.tick(near_wrap + interval, true));
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "print health frames count renders, not refresh ticks",
                 "[print_health]") {
    lv_display_t* display = lv_display_get_default();
    REQUIRE(display != nullptr);
    helix::attach_print_health_counters(display);
    lv_refr_now(display); // settle anything already invalid
    const auto settled = helix::read_print_health_sample(display);

    lv_refr_now(display); // a refresh with nothing to draw
    CHECK(helix::read_print_health_sample(display).frames == settled.frames);

    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(display);
    const auto drawn = helix::read_print_health_sample(display);
    CHECK(drawn.frames == settled.frames + 1);
    CHECK(drawn.render_ns > settled.render_ns);
}
