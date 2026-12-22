// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_splash_asset_choice.cpp
 * @brief The boot splash and the app splash must choose the same artwork
 *
 * `helix-splash` and `show_splash_screen()` draw on the same display within a
 * second of each other. A disagreement between them is not a subtle bug: it is
 * the picture visibly changing under the user at handoff. Both call
 * choose_splash_asset(), so these tests are what stands behind that.
 *
 * The function is pure and takes its resolver, so every branch is reachable by
 * saying which files exist - no filesystem, no LVGL, no display.
 */

#include "../../include/prerender_size_class.h"
#include "../../include/splash_asset_choice.h"

#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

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

TEST_CASE("dark and light pick different files", "[splash][assets]") {
    FakeAssets dark({canvas("dark", "medium")});
    FakeAssets light({canvas("light", "medium")});

    REQUIRE(choose_splash_asset(800, 480, true, dark.resolver()).path ==
            "A:" + canvas("dark", "medium"));
    REQUIRE(choose_splash_asset(800, 480, false, light.resolver()).path ==
            "A:" + canvas("light", "medium"));

    FakeAssets only_dark({canvas("dark", "medium"), kLogoPng});
    REQUIRE(choose_splash_asset(800, 480, false, only_dark.resolver()).kind ==
            SplashAssetKind::LogoPng);
}

TEST_CASE("the tiny fallback is only offered to a small panel", "[splash][assets]") {
    // A medium panel with no medium canvas must not quietly take the tiny one;
    // that would be a 480x320 image on an 800x480 screen.
    FakeAssets fs({canvas("dark", "tiny"), kLogoPng});
    const SplashChoice c = choose_splash_asset(800, 480, true, fs.resolver());

    REQUIRE(c.kind == SplashAssetKind::LogoPng);
    REQUIRE(c.size_class == "medium");
}

TEST_CASE("a canvas taller than the panel is refused", "[splash][assets]") {
    // 480x300 still selects tiny (narrow axis 300 <= 390), which composites
    // at 320 - taller than the 300px panel.
    REQUIRE(std::string(get_splash_3d_size_name(480, 300)) == "tiny");
    REQUIRE(get_splash_3d_target_height("tiny") == 320);

    FakeAssets fs({canvas("dark", "tiny"), kPng3dDark});
    const SplashChoice c = choose_splash_asset(480, 300, true, fs.resolver());

    REQUIRE(c.canvas_does_not_fit);
    REQUIRE(c.kind == SplashAssetKind::Source3DPng);
    REQUIRE(c.path == std::string("A:") + kPng3dDark);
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

TEST_CASE("a small panel falls back to the tiny canvas and moves its class with it",
          "[splash][assets]") {
    // 480x400 selects small. With no small canvas but a tiny one present, the
    // class must become tiny: the height check and the logo lookup that follow
    // both have to ask about the canvas actually in hand.
    FakeAssets fs({canvas("dark", "tiny")});
    const SplashChoice c = choose_splash_asset(480, 400, true, fs.resolver());

    REQUIRE(c.kind == SplashAssetKind::FullScreen3DBin);
    REQUIRE(c.size_class == "tiny");
    REQUIRE(c.path == "A:" + canvas("dark", "tiny"));
    // tiny composites at 320, which fits a 400px panel - so it is NOT discarded.
    REQUIRE_FALSE(c.canvas_does_not_fit);
}

TEST_CASE("with no canvas at all the ladder walks down", "[splash][assets]") {
    struct Row {
        std::set<std::string> present;
        SplashAssetKind kind;
        std::string path;
    };
    const Row rows[] = {
        {{kPng3dDark, logo("medium"), kLogoPng},
         SplashAssetKind::Source3DPng,
         std::string("A:") + kPng3dDark},
        {{logo("medium"), kLogoPng}, SplashAssetKind::LogoBin, "A:" + logo("medium")},
        {{kLogoPng}, SplashAssetKind::LogoPng, std::string("A:") + kLogoPng},
        {{}, SplashAssetKind::Nothing, ""},
    };
    for (const Row& r : rows) {
        INFO(r.path);
        FakeAssets fs(r.present);
        const SplashChoice c = choose_splash_asset(800, 480, true, fs.resolver());
        CHECK(c.kind == r.kind);
        CHECK(c.path == r.path);
        if (r.kind == SplashAssetKind::LogoPng) {
            // Canvas, 3D source, logo bin, logo source, in that order.
            CHECK(fs.asked() == std::vector<std::string>{canvas("dark", "medium"), kPng3dDark,
                                                         logo("medium"), kLogoPng});
        }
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

TEST_CASE("a landscape panel takes the canvas of its class", "[splash][assets]") {
    // Portrait canvases sit in the same directory on a Pi and are never asked for.
    const std::set<std::string> everything = {
        canvas("light", "micro"),          canvas("light", "tiny"),
        canvas("light", "medium"),         canvas("light", "large"),
        canvas("light", "xlarge"),         canvas("light", "medium-portrait"),
        canvas("light", "large-portrait"), canvas("light", "xlarge-portrait"),
    };
    struct Panel {
        int w, h;
        const char* cls;
        bool fits; ///< the class canvas is no larger than the panel
    };
    const Panel panels[] = {{480, 272, "micro", true},   {480, 320, "tiny", true},
                            {800, 480, "medium", true},  {1024, 600, "large", true},
                            {1280, 720, "xlarge", true}, {700, 700, "large", false}};
    for (const Panel& p : panels) {
        INFO(p.w << "x" << p.h);
        FakeAssets fs(everything);
        const SplashChoice c = choose_splash_asset(p.w, p.h, false, fs.resolver());
        CHECK(c.size_class == p.cls);
        if (p.fits) {
            CHECK(c.kind == SplashAssetKind::FullScreen3DBin);
            CHECK_FALSE(c.canvas_does_not_fit);
        }
        CHECK(fs.asked().front() == canvas("light", p.cls));
    }
}

TEST_CASE("a portrait panel takes its portrait canvas", "[splash][assets]") {
    struct Portrait {
        int w, h;
        const char* tier;
        const char* portrait;
    };
    const Portrait panels[] = {
        {480, 800, "medium", "medium-portrait"},
        {600, 1024, "large", "large-portrait"},
        {720, 1280, "xlarge", "xlarge-portrait"},
    };

    for (const Portrait& p : panels) {
        INFO(p.w << "x" << p.h);
        // A Pi package carries both shapes; the portrait one is the one that fits.
        FakeAssets fs({canvas("dark", p.tier), canvas("dark", p.portrait), kPng3dDark});
        const SplashChoice c = choose_splash_asset(p.w, p.h, true, fs.resolver());

        REQUIRE(c.kind == SplashAssetKind::FullScreen3DBin);
        REQUIRE(c.size_class == p.portrait);
        REQUIRE(c.path == "A:" + canvas("dark", p.portrait));
        REQUIRE_FALSE(c.canvas_does_not_fit);
        REQUIRE(fs.asked().size() == 1);
    }

    SECTION("a larger portrait panel takes the largest canvas that fits") {
        FakeAssets fs({canvas("dark", "medium-portrait"), canvas("dark", "large-portrait")});
        const SplashChoice c = choose_splash_asset(600, 960, true, fs.resolver());
        REQUIRE(c.size_class == "medium-portrait");
        REQUIRE(c.kind == SplashAssetKind::FullScreen3DBin);
    }
}
