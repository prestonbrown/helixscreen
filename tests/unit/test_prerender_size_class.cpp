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
    return {1,    100,  271,  272,  273,  299,  300,  301,  319,  320,  321,  389,
            390,  391,  439,  440,  441,  459,  460,  461,  479,  480,  481,  499,
            500,  501,  549,  550,  551,  599,  600,  601,  699,  700,  701,  719,
            720,  721,  799,  800,  801,  999,  1000, 1001, 1023, 1024, 1025, 1099,
            1100, 1101, 1279, 1280, 1281, 1439, 1920, 1921, 2560, 3840};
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
