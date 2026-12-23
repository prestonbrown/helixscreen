// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../../include/prerender_size_class.h"
#include "../../include/splash_asset_choice.h"
#include "splash_status.h"

#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "catch_amalgamated.hpp"

using helix::splash::compose_splash_status;
using helix::splash::parse_meminfo_available_kb;
using helix::splash::sanitize_splash_message;
using helix::splash::splash_memory_ok;
using helix::splash::splash_should_continue;
using helix::splash::SplashLifetimePolicy;
using namespace helix;

// Unit tests for the boot-splash lifetime/status policy (include/splash_status.h).
// Pure logic — no LVGL, no fbdev, no filesystem.

TEST_CASE("splash lifetime: 30s without a heartbeat, the backstop with one", "[splash][lifetime]") {
    SplashLifetimePolicy p; // 30 / 180
    const long start = 1000;
    struct Row {
        long age;
        long beat; // seconds after start, -1: none ever seen
        bool keep;
    };
    const Row rows[] = {
        {0, -1, true},
        {29, -1, true},
        {30, -1, false},
        {45, 45, true},
        // Once a heartbeat was seen, a stale one still holds the splash: helix-screen
        // renders nothing until the splash exits, which takes ~20s after the last beat.
        {150, 56, true},
        {179, 179, true},
        {180, 180, false},
        {200, 56, false},
    };
    for (const Row& r : rows) {
        CAPTURE(r.age, r.beat);
        CHECK(splash_should_continue(p, start, start + r.age, r.beat < 0 ? -1 : start + r.beat) ==
              r.keep);
    }
}

TEST_CASE("parse_meminfo_available_kb extracts MemAvailable", "[splash][memory]") {
    REQUIRE(parse_meminfo_available_kb("MemTotal: 107264 kB\nMemAvailable:      34216 kB\n"
                                       "Buffers: 1024 kB\n") == 34216);
    REQUIRE(parse_meminfo_available_kb("MemAvailable:\t8192 kB\n") == 8192);
    // Absent field: -1, so no floor is enforced on an unknown value.
    REQUIRE(parse_meminfo_available_kb("MemTotal: 107264 kB\nMemFree: 4096 kB\n") == -1);
}

TEST_CASE("splash_memory_ok enforces the floor only when both values are known",
          "[splash][memory]") {
    REQUIRE(splash_memory_ok(1024, 0));  // floor disabled
    REQUIRE(splash_memory_ok(-1, 8192)); // unknown reading
    REQUIRE(splash_memory_ok(8192, 8192));
    REQUIRE_FALSE(splash_memory_ok(8191, 8192));
}

TEST_CASE("sanitize_splash_message trims and clamps", "[splash][status]") {
    REQUIRE(sanitize_splash_message("Starting Klipper… 40s\n") == "Starting Klipper… 40s");
    REQUIRE(sanitize_splash_message("  spaced  \t\n") == "  spaced");
    // Only the first line survives (mtime is the heartbeat, line 1 is the message).
    REQUIRE(sanitize_splash_message("line one\nline two\n") == "line one");
    REQUIRE(sanitize_splash_message("") == "");

    std::string long_msg(200, 'x');
    REQUIRE(sanitize_splash_message(long_msg).size() == 96);
}

TEST_CASE("compose_splash_status appends the splash-owned counter", "[splash][status]") {
    // Label + rising seconds: the splash owns the count so it keeps climbing
    // even after the gate hands off and stops writing the file.
    REQUIRE(compose_splash_status("Starting Klipper…", 0) == "Starting Klipper… 0s");
    REQUIRE(compose_splash_status("Starting Klipper…", 28) == "Starting Klipper… 28s");
    REQUIRE(compose_splash_status("Starting HelixScreen…", 45) == "Starting HelixScreen… 45s");

    // Empty label -> empty line (no bare counter before there's any status).
    REQUIRE(compose_splash_status("", 12) == "");

    // Negative elapsed is clamped to 0 (defensive; clock should never go back).
    REQUIRE(compose_splash_status("Starting Klipper…", -5) == "Starting Klipper… 0s");
}

// The boot splash and the app splash must choose the same artwork
//
// `helix-splash` and `show_splash_screen()` draw on the same display within a
// second of each other. A disagreement between them is not a subtle bug: it is
// the picture visibly changing under the user at handoff. Both call
// choose_splash_asset(), so these tests are what stands behind that.
//
// The function is pure and takes its resolver, so every branch is reachable by
// saying which files exist - no filesystem, no LVGL, no display.

namespace {

/// A resolver over a fixed set of "files that exist". Records what was asked for
/// so a test can assert the order of the search, not just its result.
class FakeAssets {
  public:
    explicit FakeAssets(std::set<std::string> present) : present_(std::move(present)) {}

    SplashAssetResolver resolver() {
        return [this](const std::string& rel) -> std::string {
            asked_.push_back(rel);
            return present_.count(rel) ? "A:" + rel : std::string();
        };
    }

    const std::vector<std::string>& asked() const {
        return asked_;
    }

  private:
    std::set<std::string> present_;
    std::vector<std::string> asked_;
};

std::string canvas(const std::string& mode, const std::string& cls) {
    return "assets/images/prerendered/splash-3d-" + mode + "-" + cls + ".bin";
}
std::string logo(const std::string& cls) {
    return "assets/images/prerendered/splash-logo-" + cls + ".bin";
}
const char* kPng3dDark = "assets/images/helixscreen-logo-3d-dark.png";
const char* kLogoPng = "assets/images/helixscreen-logo.png";

} // namespace

TEST_CASE("the tiny fallback is only offered to a small panel", "[splash][assets]") {
    // A medium panel with no medium canvas must not quietly take the tiny one;
    // that would be a 480x320 image on an 800x480 screen.
    FakeAssets fs({canvas("dark", "tiny"), kLogoPng});
    const SplashChoice c = choose_splash_asset(800, 480, true, fs.resolver());

    REQUIRE(c.kind == SplashAssetKind::LogoPng);
    REQUIRE(c.size_class == "medium");
}

TEST_CASE("a canvas wider than the panel is refused", "[splash][assets]") {
    // Every canvas is landscape. On a portrait panel the narrow axis picks the
    // class, so the canvas fits the height and runs past both sides (#2072).
    struct Portrait {
        int w, h;
        const char* cls;
    };
    const Portrait panels[] = {
        {480, 800, "medium"}, {600, 1024, "large"}, {720, 1280, "xlarge"},
        {272, 480, "micro"},  {320, 480, "tiny"},
    };

    for (const Portrait& p : panels) {
        INFO(p.w << "x" << p.h << " class " << p.cls);
        REQUIRE(get_splash_3d_target_width(p.cls) > p.w);

        FakeAssets fs({canvas("dark", p.cls), kPng3dDark});
        const SplashChoice c = choose_splash_asset(p.w, p.h, true, fs.resolver());

        REQUIRE(c.size_class == p.cls);
        REQUIRE(c.canvas_does_not_fit);
        REQUIRE(c.kind == SplashAssetKind::Source3DPng);
        REQUIRE(c.path == std::string("A:") + kPng3dDark);
    }
}

TEST_CASE("the logo lookup uses the class the canvas search settled on", "[splash][assets]") {
    // With no canvas the class stays small, which has no splash logo.
    FakeAssets none({logo("tiny"), kLogoPng});
    const SplashChoice kept = choose_splash_asset(480, 400, true, none.resolver());
    CHECK(kept.size_class == "small");
    CHECK(kept.kind == SplashAssetKind::LogoPng);

    // 480x310 is tiny class; its 320px canvas is refused and the logo of that class is used.
    FakeAssets refused({canvas("dark", "tiny"), logo("tiny"), kLogoPng});
    const SplashChoice c = choose_splash_asset(480, 310, true, refused.resolver());
    CHECK(c.canvas_does_not_fit);
    CHECK(c.size_class == "tiny");
    CHECK(c.kind == SplashAssetKind::LogoBin);
    CHECK(c.path == "A:" + logo("tiny"));
}
