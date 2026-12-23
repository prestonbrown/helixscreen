// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_canvas.h"
#include "screensaver_hyperspace.h"
#include "screensaver_hyperspace_sim.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_registry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::non_opaque_pixels;
using helix::test::TestFrame;
using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::HyperspaceSim;
using helix::ui::kHyperspaceDoneDriftSpeed;
using helix::ui::kHyperspaceLevelCount;
using helix::ui::PixelFormat;
using helix::ui::PixelWriter;
using helix::ui::Rgb;

namespace {

constexpr uint32_t W = 320;
constexpr uint32_t H = 200;
constexpr uint32_t kFrameMs = 33;

/// A sim and its frame, stepped at kFrameMs, reading `reading` (no print unless set).
struct Flight : helix::test::SimRun<HyperspaceSim> {
    Flight(uint32_t seed, size_t level, PixelFormat format = PixelFormat::XRGB8888, uint32_t w = W,
           uint32_t h = H, const ClockReading& start = {})
        : SimRun(seed, w, h, format), reading(start) {
        init(level, reading);
    }

    void step(uint32_t dt_ms = kFrameMs) {
        SimRun::step(dt_ms, reading);
    }

    ClockReading reading;

    /// Steps until `done` holds or `limit_ms` of flight passes; true when `done` held.
    template <typename Done> bool run_until(Done&& done, uint32_t limit_ms) {
        for (uint32_t t = 0; t < limit_ms; t += kFrameMs) {
            step();
            if (done()) {
                return true;
            }
        }
        return false;
    }

    bool run_to_tunnel(uint32_t limit_ms = 90000) {
        return run_until([this] { return sim.tunnel_amount() == 255; }, limit_ms);
    }
    bool run_to_open_space(uint32_t limit_ms = 90000) {
        return run_until(
            [this] { return sim.tunnel_amount() == 0 && sim.burst_flares_alive() == 0; }, limit_ms);
    }
};

int max_channel(Rgb c) {
    return std::max({c.r, c.g, c.b});
}

} // namespace

// HyperspaceSim

TEST_CASE("an odd-sized hyperspace frame fills every pixel and never writes past a row",
          "[screensaver][hyperspace_sim]") {
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    const size_t level = GENERATE(size_t{0}, size_t{2}, size_t{4});
    CAPTURE(static_cast<int>(format), level);
    constexpr uint32_t OW = 321;
    constexpr uint32_t kOh = 203;
    constexpr uint8_t kSentinel = 0xA5;
    // Every byte starts as the sentinel, and the guard row past the frame catches a block
    // written below its last row.
    TestFrame frame(OW, kOh, format, 7, kSentinel, kSentinel);
    std::minstd_rand rng(43);
    HyperspaceSim sim;
    sim.init(frame.target, rng, level, ClockReading{});
    std::vector<DirtyRect> dirty;
    bool tunnel_seen = false;
    for (uint32_t t = 0; t < 30000 && !tunnel_seen; t += kFrameMs) {
        sim.step(kFrameMs, frame.target, rng, ClockReading{}, dirty);
        tunnel_seen = sim.tunnel_amount() == 255;
    }
    REQUIRE(tunnel_seen);

    CHECK(frame.padding_intact());
    if (format == PixelFormat::XRGB8888) {
        CHECK(non_opaque_pixels(frame.target) == 0);
    }
    // The last column and row, which a block only partly covers, are drawn too.
    const PixelWriter writer(frame.target);
    size_t edge_lit = 0;
    for (int32_t y = 0; y < static_cast<int32_t>(kOh); y++) {
        edge_lit += max_channel(writer.get(OW - 1, y)) > 0 ? 1 : 0;
    }
    for (int32_t x = 0; x < static_cast<int32_t>(OW); x++) {
        edge_lit += max_channel(writer.get(x, kOh - 1)) > 0 ? 1 : 0;
    }
    CHECK(edge_lit > (OW + kOh) / 2);
}

namespace {

ClockReading print_at(ClockMode mode, int32_t pct) {
    return helix::test::print_reading_for(mode, pct);
}

Flight print_flight(uint32_t seed, size_t level, const ClockReading& reading) {
    return Flight(seed, level, PixelFormat::XRGB8888, W, H, reading);
}

/// Pixels within `radius` of the vanishing point whose dimmest channel reaches `threshold`:
/// warm white light, where the saturated star and goo colours keep one channel low.
size_t white_near_vanishing_point(const Flight& flight, float radius, int threshold) {
    const PixelWriter writer(flight.frame.target);
    const float vx = static_cast<float>(W) / 2.0f + flight.sim.camera().drift_x;
    const float vy = static_cast<float>(H) / 2.0f + flight.sim.camera().drift_y;
    size_t n = 0;
    for (int32_t y = 0; y < static_cast<int32_t>(H); y++) {
        for (int32_t x = 0; x < static_cast<int32_t>(W); x++) {
            const float dx = static_cast<float>(x) - vx;
            const float dy = static_cast<float>(y) - vy;
            const Rgb c = writer.get(x, y);
            if (dx * dx + dy * dy <= radius * radius && std::min({c.r, c.g, c.b}) >= threshold) {
                n++;
            }
        }
    }
    return n;
}

} // namespace

TEST_CASE("the light at the end of the tunnel grows with the print",
          "[screensaver][hyperspace_sim]") {
    const size_t level = GENERATE(size_t{0}, kHyperspaceLevelCount - 1);
    CAPTURE(level);
    Flight none(53, level);
    Flight early = print_flight(53, level, print_at(ClockMode::COUNTDOWN, 20));
    Flight late = print_flight(53, level, print_at(ClockMode::COUNTDOWN, 80));
    for (int i = 0; i < 10; i++) {
        none.step();
        early.step();
        late.step();
    }
    CHECK(none.sim.light_radius() == 0.0f);
    const float side = static_cast<float>(std::min(W, H));
    const float end = (level == 0 ? 0.18f : 0.09f) * side;
    CHECK(early.sim.light_radius() == Catch::Approx(4.0f + (end - 4.0f) * 0.2f));
    CHECK(late.sim.light_radius() == Catch::Approx(4.0f + (end - 4.0f) * 0.8f));

    // The light is drawn: a white glow round the vanishing point, wider later in the print.
    const float reach = late.sim.light_radius();
    const size_t lit_none = white_near_vanishing_point(none, reach, 40);
    const size_t lit_early = white_near_vanishing_point(early, reach, 40);
    const size_t lit_late = white_near_vanishing_point(late, reach, 40);
    CAPTURE(lit_none, lit_early, lit_late);
    CHECK(lit_early > lit_none);
    CHECK(lit_late > 3 * lit_early);
}

TEST_CASE("a paused print slows the flight, a finished one drops out, a failed one closes the "
          "tunnel",
          "[screensaver][hyperspace_sim]") {
    Flight flying = print_flight(59, 0, print_at(ClockMode::COUNTDOWN, 40));
    Flight paused = print_flight(59, 0, print_at(ClockMode::COUNTDOWN, 40));
    paused.reading = print_at(ClockMode::PAUSED, 40);
    for (int i = 0; i < 90; i++) {
        flying.step();
        paused.step();
    }
    CHECK(paused.sim.speed_scale() == 0.25f);
    CHECK(paused.sim.camera().speed == Catch::Approx(flying.sim.camera().speed * 0.25f));

    // Finished, from the tunnel: the flight slows to a drift that keeps moving, with no more
    // bursts.
    Flight done = print_flight(61, 0, print_at(ClockMode::COUNTDOWN, 70));
    REQUIRE(done.run_to_tunnel());
    const float cruising = done.sim.camera().speed;
    done.reading = print_at(ClockMode::DONE, 100);
    const uint32_t bursts = done.sim.bursts_started();
    REQUIRE(done.run_until([&done] { return done.sim.speed_scale() == kHyperspaceDoneDriftSpeed; },
                           20000));
    CHECK(done.sim.camera().speed > 0.0f);
    CHECK(done.sim.camera().speed < cruising);
    CHECK(done.sim.tunnel_amount() == 0);
    CHECK(done.sim.light_radius() > 0.0f);
    const std::vector<uint8_t> earlier = done.frame.snapshot();
    for (int i = 0; i < 300; i++) {
        done.step();
        CHECK(done.dirty.size() == 1);
    }
    CHECK(helix::test::bytes_differing(earlier, done.frame.bytes) > 0);
    CHECK(done.sim.bursts_started() == bursts);
    // A new print takes off again.
    done.reading = print_at(ClockMode::PROGRESS, 0);
    for (int i = 0; i < 60; i++) {
        done.step();
    }
    CHECK(done.sim.speed_scale() == 1.0f);
    CHECK(done.sim.camera().speed > 0.0f);

    const ClockMode end = GENERATE(ClockMode::FAILED, ClockMode::CANCELLED);
    CAPTURE(static_cast<int>(end));
    Flight failed = print_flight(73, 0, print_at(ClockMode::COUNTDOWN, 60));
    REQUIRE(failed.run_to_tunnel());
    REQUIRE(failed.sim.light_radius() > 0.0f);
    failed.reading = print_at(end, 60);
    for (int i = 0; i < 20; i++) {
        failed.step();
    }
    CHECK(failed.sim.light_gain() > 0.0f);
    CHECK(failed.sim.light_gain() < 1.0f);
    for (int i = 0; i < 90; i++) {
        failed.step();
    }
    CHECK(failed.sim.light_radius() == 0.0f);
    CHECK(failed.sim.tunnel_amount() == 0);
    CHECK(failed.sim.camera().speed > 0.0f);
    CHECK(failed.dirty.size() == 1);

    // A flight started after the end opens on it.
    for (size_t level = 0; level < kHyperspaceLevelCount; level++) {
        CAPTURE(level);
        Flight late = print_flight(67, level, print_at(ClockMode::DONE, 100));
        late.step();
        CHECK(late.sim.tunnel_amount() == 0);
        CHECK(late.sim.speed_scale() == kHyperspaceDoneDriftSpeed);
        late.step();
        CHECK(late.dirty.size() == 1);
    }
    Flight late_failed = print_flight(79, 0, print_at(end, 60));
    uint8_t most = 0;
    for (uint32_t t = 0; t < 30000; t += kFrameMs) {
        late_failed.step();
        most = std::max(most, late_failed.sim.tunnel_amount());
    }
    CHECK(most == 0);
    CHECK(late_failed.sim.light_radius() == 0.0f);
}

#endif // HELIX_ENABLE_SCREENSAVER
