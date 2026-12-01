// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_prerender_size_class.cpp
 * @brief The compiled size-class ladder must agree with the manifest's
 *
 * assets/config/platforms.json carries the pre-render size-class ladder as data,
 * and scripts/platform_manifest.py evaluates it to decide which splash classes a
 * package contains. src/content/prerender_size_class.cpp is the compiled copy the
 * app and the splash binary use at runtime, and it derives its answer from
 * breakpoint_for() in ui_breakpoint.h.
 *
 * That is three statements of one rule - JSON, C++ selector, breakpoint ladder -
 * and they agree by convention until they silently do not. These tests compare
 * all three: the selector against the JSON across a resolution grid, and the
 * JSON's thresholds against the UI_BREAKPOINT_*_MAX macros they were copied from.
 */

#include "../../include/prerender_size_class.h"
#include "../../include/ui_breakpoint.h"
#include "../test_helpers/sample_checks.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

json load_manifest() {
    std::filesystem::path path =
        std::filesystem::current_path() / "assets" / "config" / "platforms.json";
    INFO("manifest path: " << path.string());
    REQUIRE(std::filesystem::exists(path));
    std::ifstream f(path);
    REQUIRE(f.good());
    json j;
    f >> j;
    return j;
}

/// Evaluate the ladder from the manifest: first rule whose bounds all hold wins.
/// Mirrors _match/_first_match in scripts/platform_manifest.py.
template <typename T> T evaluate(const json& rules, int width, int height, const char* key) {
    const int narrow = std::min(width, height);
    for (const auto& rule : rules) {
        if (rule.contains("min_width") && width < rule["min_width"].get<int>())
            continue;
        if (rule.contains("max_width") && width > rule["max_width"].get<int>())
            continue;
        if (rule.contains("min_height") && height < rule["min_height"].get<int>())
            continue;
        if (rule.contains("max_height") && height > rule["max_height"].get<int>())
            continue;
        if (rule.contains("min_narrow") && narrow < rule["min_narrow"].get<int>())
            continue;
        if (rule.contains("max_narrow") && narrow > rule["max_narrow"].get<int>())
            continue;
        return rule[key].get<T>();
    }
    FAIL("no rule matched " << width << "x" << height << " - the ladder needs a catch-all");
    return T{};
}

/// Values that bracket every boundary the ladder names, plus a coarse sweep so a
/// rule reordering that misses the exact edges still shows up.
std::vector<int> probe_axis() {
    return {1,    100,  271,  272,  273,  319,  320,  321,  389,  390,  391,  439,  440,  441,
            459,  460,  461,  479,  480,  481,  499,  500,  501,  549,  550,  551,  599,  600,
            601,  699,  700,  701,  719,  720,  721,  799,  800,  801,  999,  1000, 1001, 1023,
            1024, 1025, 1099, 1100, 1101, 1279, 1280, 1281, 1439, 1920, 1921, 2560, 3840};
}

} // namespace

TEST_CASE("compiled splash ladder matches the manifest", "[assets][splash][manifest]") {
    const json manifest = load_manifest();
    const json& rules = manifest["size_classes"]["splash"];

    helix::test::SampleChecks samples;
    for (int w : probe_axis()) {
        for (int h : probe_axis()) {
            const std::string expected = evaluate<std::string>(rules, w, h, "class");
            INFO("resolution " << w << "x" << h);
            SAMPLE_REQUIRE(samples, std::string(get_splash_3d_size_name(w, h)) == expected,
                           w * 10000 + h);
            // The 2D logo uses the same ladder, so the two entry points must
            // never disagree about which class a panel is.
            SAMPLE_REQUIRE(samples, std::string(get_splash_size_name(w, h)) == expected,
                           w * 10000 + h);
        }
    }
    samples.done(2 * probe_axis().size() * probe_axis().size());
}

TEST_CASE("manifest thresholds still match the breakpoint ladder", "[assets][splash][manifest]") {
    const json manifest = load_manifest();

    // The classes are UiBreakpoint tiers, so the manifest's max_narrow bounds are
    // the UI_BREAKPOINT_*_MAX macros. Changing a tier boundary in the header
    // without the manifest would leave packaging selecting the old one.
    const std::vector<std::pair<std::string, int>> expected = {
        {"micro", UI_BREAKPOINT_MICRO_MAX}, {"tiny", UI_BREAKPOINT_TINY_MAX},
        {"small", UI_BREAKPOINT_SMALL_MAX}, {"medium", UI_BREAKPOINT_MEDIUM_MAX},
        {"large", UI_BREAKPOINT_LARGE_MAX},
    };

    for (const auto& [name, bound] : expected) {
        bool found = false;
        for (const auto& rule : manifest["size_classes"]["splash"]) {
            if (rule.value("class", "") != name)
                continue;
            found = true;
            INFO("class " << name);
            REQUIRE(rule.contains("max_narrow"));
            REQUIRE(rule["max_narrow"].get<int>() == bound);
        }
        INFO("class " << name);
        REQUIRE(found);
    }
}

TEST_CASE("every class name is a name the layout system knows", "[assets][splash][manifest]") {
    const json manifest = load_manifest();

    for (const auto& rule : manifest["size_classes"]["splash"]) {
        const std::string cls = rule.value("class", "");
        if (cls == "ultrawide")
            continue; // An aspect, not a tier; deliberately outside the enum.
        INFO("class " << cls);
        REQUIRE(breakpoint_from_name(cls.c_str()) >= 0);
    }
}

TEST_CASE("the class a resolution gets round-trips to its own breakpoint tier",
          "[assets][splash][manifest]") {
    // The selector spells the tier names in its responsive_pick() call and
    // breakpoint_from_name() spells them in ui_breakpoint.h. Feeding one into
    // the other is what keeps those two lists the same list.
    struct Case {
        int w, h;
        UiBreakpoint expected;
    };
    const Case cases[] = {
        {480, 272, UiBreakpoint::Micro},  {480, 320, UiBreakpoint::Tiny},
        {480, 400, UiBreakpoint::Small},  {800, 480, UiBreakpoint::Medium},
        {1024, 600, UiBreakpoint::Large}, {1280, 720, UiBreakpoint::XLarge},
    };

    for (const Case& c : cases) {
        INFO("resolution " << c.w << "x" << c.h);
        const char* name = get_splash_3d_size_name(c.w, c.h);
        REQUIRE(breakpoint_from_name(name) == to_int(c.expected));
        // And the tier the layout system would independently pick.
        REQUIRE(breakpoint_for(std::min(c.w, c.h)) == c.expected);
    }

    SECTION("above xlarge the class clamps but is still a tier name") {
        const char* name = get_splash_3d_size_name(3840, 2160);
        REQUIRE(breakpoint_from_name(name) == to_int(UiBreakpoint::XLarge));
        REQUIRE(breakpoint_for(2160) == UiBreakpoint::XXLarge);
    }
}

TEST_CASE("compiled printer image ladder matches the manifest", "[assets][manifest]") {
    const json manifest = load_manifest();
    const json& rules = manifest["size_classes"]["printer_image"];

    for (int w : probe_axis()) {
        const int expected = evaluate<int>(rules, w, 0, "size");
        INFO("width " << w);
        REQUIRE(get_printer_image_size(w) == expected);
    }
}

TEST_CASE("composite heights match the manifest", "[assets][splash][manifest]") {
    const json manifest = load_manifest();
    const json& heights = manifest["size_classes"]["splash_composite_height"];

    REQUIRE_FALSE(heights.empty());
    for (auto it = heights.begin(); it != heights.end(); ++it) {
        INFO("class " << it.key());
        REQUIRE(get_splash_3d_target_height(it.key().c_str()) == it.value().get<int>());
    }

    SECTION("an unknown class reports 0 so callers fall back to runtime scaling") {
        REQUIRE(get_splash_3d_target_height("no-such-class") == 0);
    }
}

TEST_CASE("composite widths match the manifest", "[assets][splash][manifest]") {
    const json manifest = load_manifest();
    const json& widths = manifest["size_classes"]["splash_composite_width"];
    const json& heights = manifest["size_classes"]["splash_composite_height"];

    // A class with a height but no width would read 0 and never be refused on width.
    REQUIRE(widths.size() == heights.size());
    for (auto it = heights.begin(); it != heights.end(); ++it) {
        INFO("class " << it.key());
        REQUIRE(widths.contains(it.key()));
        REQUIRE(get_splash_3d_target_width(it.key().c_str()) == widths[it.key()].get<int>());
    }

    SECTION("an unknown class reports 0 so callers fall back to runtime scaling") {
        REQUIRE(get_splash_3d_target_width("no-such-class") == 0);
    }
}

TEST_CASE("every class the ladder can return has a composite height",
          "[assets][splash][manifest]") {
    const json manifest = load_manifest();
    const json& heights = manifest["size_classes"]["splash_composite_height"];

    // A class with no height is the one case the overdraw guard cannot catch,
    // because it reads 0 as "unknown" and ships the canvas anyway.
    for (const auto& rule : manifest["size_classes"]["splash"]) {
        const std::string cls = rule.value("class", "");
        INFO("class " << cls);
        REQUIRE(heights.contains(cls));
        REQUIRE(get_splash_3d_target_height(cls.c_str()) > 0);
    }
}

TEST_CASE("a composited splash fits every panel the manifest describes",
          "[assets][splash][manifest]") {
    const json manifest = load_manifest();

    for (auto it = manifest["platforms"].begin(); it != manifest["platforms"].end(); ++it) {
        const json& panel = it.value()["panel"];
        if (panel.value("variable", false) || !panel.contains("width"))
            continue;

        int w = panel["width"].get<int>();
        int h = panel["height"].get<int>();
        const int rotate = panel.value("rotate", 0);
        if (rotate == 90 || rotate == 270)
            std::swap(w, h);

        const std::string cls = get_splash_3d_size_name(w, h);
        const int composite = get_splash_3d_target_height(cls.c_str());
        const int composite_w = get_splash_3d_target_width(cls.c_str());

        INFO("platform " << it.key() << " effective " << w << "x" << h << " class " << cls);
        REQUIRE(composite > 0);
        REQUIRE(composite_w > 0);
        REQUIRE(composite_w <= w);
        // Now that micro exists, no shipped panel should be overdrawn at all.
        // A class taller than the panel still degrades safely via the PNG
        // fallback, but it means a resolution has no canvas of its own.
        REQUIRE(composite <= h);
    }
}

namespace {

/// The manifest's portrait rule: on a panel taller than it is wide, the first
/// class in splash_portrait whose canvas fits. Mirrors splash_portrait_class in
/// scripts/platform_manifest.py.
std::string evaluate_portrait(const json& classes, int width, int height) {
    if (height <= width)
        return "";
    for (const auto& cls : classes["splash_portrait"]) {
        const std::string name = cls.get<std::string>();
        if (classes["splash_composite_width"][name].get<int>() <= width &&
            classes["splash_composite_height"][name].get<int>() <= height)
            return name;
    }
    return "";
}

std::string portrait_name(int w, int h) {
    const char* name = get_splash_3d_portrait_size_name(w, h);
    return name ? name : "";
}

} // namespace

TEST_CASE("compiled portrait splash choice matches the manifest", "[assets][splash][manifest]") {
    const json manifest = load_manifest();
    const json& classes = manifest["size_classes"];
    REQUIRE_FALSE(classes["splash_portrait"].empty());

    helix::test::SampleChecks samples;
    const std::size_t axis = probe_axis().size();
    for (int w : probe_axis()) {
        for (int h : probe_axis()) {
            SAMPLE_REQUIRE(samples, portrait_name(w, h) == evaluate_portrait(classes, w, h),
                           "resolution " + std::to_string(w) + "x" + std::to_string(h));
        }
    }
    samples.done(axis * axis);
}

TEST_CASE("a portrait panel takes the largest portrait canvas that fits", "[assets][splash]") {
    struct Case {
        int w, h;
        const char* expected;
    };
    const Case cases[] = {
        {480, 800, "medium-portrait"},  {600, 1024, "large-portrait"},
        {720, 1280, "xlarge-portrait"}, {1080, 1920, "xlarge-portrait"},
        {540, 960, "medium-portrait"},  {600, 800, "medium-portrait"},
        {720, 1024, "large-portrait"},  {800, 1280, "xlarge-portrait"},
    };
    for (const Case& c : cases) {
        INFO(c.w << "x" << c.h);
        REQUIRE(portrait_name(c.w, c.h) == c.expected);
        // The canvas the name stands for fits the panel on both axes.
        REQUIRE(get_splash_3d_target_width(c.expected) <= c.w);
        REQUIRE(get_splash_3d_target_height(c.expected) <= c.h);
    }

    SECTION("the portrait canvases are the landscape ones turned on end") {
        REQUIRE(get_splash_3d_target_width("medium-portrait") == 480);
        REQUIRE(get_splash_3d_target_height("medium-portrait") == 800);
        REQUIRE(get_splash_3d_target_width("large-portrait") == 600);
        REQUIRE(get_splash_3d_target_height("large-portrait") == 1024);
        REQUIRE(get_splash_3d_target_width("xlarge-portrait") == 720);
        REQUIRE(get_splash_3d_target_height("xlarge-portrait") == 1280);
    }

    SECTION("a portrait panel smaller than every portrait canvas gets none") {
        REQUIRE(portrait_name(479, 800) == "");
        REQUIRE(portrait_name(480, 799) == "");
        REQUIRE(portrait_name(320, 480) == "");
        REQUIRE(portrait_name(272, 480) == "");
    }

    SECTION("a landscape or square panel never gets a portrait canvas") {
        REQUIRE(portrait_name(800, 480) == "");
        REQUIRE(portrait_name(1280, 720) == "");
        REQUIRE(portrait_name(1920, 440) == "");
        REQUIRE(portrait_name(720, 720) == "");
        REQUIRE(portrait_name(1280, 1280) == "");
    }

    SECTION("the tier ladder is unchanged by the portrait choice") {
        REQUIRE(std::string(get_splash_3d_size_name(480, 800)) == "medium");
        REQUIRE(std::string(get_splash_size_name(480, 800)) == "medium");
    }
}

TEST_CASE("no fixed panel in the manifest selects a portrait canvas",
          "[assets][splash][manifest]") {
    // Every embedded panel is landscape once rotated, so none of their packages
    // needs a portrait canvas, and none must ship one.
    const json manifest = load_manifest();

    for (auto it = manifest["platforms"].begin(); it != manifest["platforms"].end(); ++it) {
        const json& panel = it.value()["panel"];
        if (panel.value("variable", false) || !panel.contains("width"))
            continue;

        int w = panel["width"].get<int>();
        int h = panel["height"].get<int>();
        const int rotate = panel.value("rotate", 0);
        if (rotate == 90 || rotate == 270)
            std::swap(w, h);

        INFO("platform " << it.key() << " effective " << w << "x" << h);
        REQUIRE(portrait_name(w, h) == "");
    }
}
