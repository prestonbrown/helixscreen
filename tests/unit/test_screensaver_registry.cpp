// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_registry.h"
#include "screensaver_setting.h"

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::kScreensaverCount;
using helix::ui::kScreensavers;

TEST_CASE("every screensaver label the dropdown can show has an en.xml translation",
          "[screensaver][screensaver_registry]") {
    std::ifstream file("ui_xml/translations/en.xml");
    REQUIRE(file.is_open()); // helix-tests runs from the repo root
    std::stringstream buffer;
    buffer << file.rdbuf();
    const std::string xml = buffer.str();

    // en.xml is the master list the other locales are generated from, so a saver
    // missing here ships untranslated everywhere.
    std::vector<std::string> tags{helix::ui::kScreensaverOffLabelKey};
    for (const helix::ui::ScreensaverInfo& info : kScreensavers) {
        tags.emplace_back(info.label_key);
    }
    tags.emplace_back(helix::ui::kScreensaverRandomLabelKey);
    for (const std::string& tag : tags) {
        CAPTURE(tag);
        CHECK(xml.find("<translation tag=\"" + tag + "\"") != std::string::npos);
    }
}

namespace {

/// SaverFit from separate too-slow and not-built sets.
struct FitSet {
    std::set<ScreensaverType> too_slow;
    std::set<ScreensaverType> not_built;
    helix::ui::SaverFit operator()(ScreensaverType type) const {
        if (not_built.count(type) != 0) {
            return helix::ui::SaverFit::NOT_BUILT;
        }
        return too_slow.count(type) != 0 ? helix::ui::SaverFit::TOO_SLOW
                                         : helix::ui::SaverFit::RUNS;
    }
};

FitSet all_too_slow() {
    FitSet all;
    for (const helix::ui::ScreensaverInfo& info : kScreensavers) {
        all.too_slow.insert(info.type);
    }
    return all;
}

std::vector<ScreensaverType> choice_types(const helix::ui::ScreensaverDropdown& d) {
    std::vector<ScreensaverType> types;
    for (const helix::ui::ScreensaverChoice& c : d.choices) {
        types.push_back(c.type);
    }
    return types;
}

} // namespace

TEST_CASE("the screensaver dropdown lists every built saver and selects the stored one",
          "[screensaver][screensaver_registry]") {
    using helix::ui::screensaver_dropdown;
    using helix::ui::ScreensaverChoice;

    SECTION("nothing too heavy: Off, the whole registry so the index is the type, then Random") {
        const auto d = screensaver_dropdown(FitSet{}, ScreensaverType::FLYING_TOASTERS);
        REQUIRE(d.choices.size() == kScreensaverCount + 2);
        for (size_t i = 0; i + 1 < d.choices.size(); i++) {
            CHECK(static_cast<size_t>(d.choices[i].type) == i);
            CHECK_FALSE(d.choices[i].too_slow);
        }
        CHECK(d.choices.back().type == ScreensaverType::RANDOM);
        CHECK(d.selected == static_cast<size_t>(ScreensaverType::FLYING_TOASTERS));
    }
    SECTION("a too-heavy saver stays listed, marked too slow, and selected while stored") {
        const auto d = screensaver_dropdown(
            FitSet{{ScreensaverType::MAZE_3D, ScreensaverType::HYPERSPACE}, {}},
            ScreensaverType::MAZE_3D);
        REQUIRE(d.choices.size() == kScreensaverCount + 2);
        REQUIRE(d.selected < d.choices.size());
        CHECK(d.choices[d.selected] == ScreensaverChoice{ScreensaverType::MAZE_3D, true});
        for (const ScreensaverChoice& c : d.choices) {
            CAPTURE(static_cast<int>(c.type));
            CHECK(c.too_slow ==
                  (c.type == ScreensaverType::MAZE_3D || c.type == ScreensaverType::HYPERSPACE));
        }
    }
    SECTION("a saver this build lacks is left out; stored, the saver that runs is selected") {
        const auto d =
            screensaver_dropdown(FitSet{{}, {ScreensaverType::MAZE_3D}}, ScreensaverType::MAZE_3D);
        const std::vector<ScreensaverType> types = choice_types(d);
        CHECK(types.size() == kScreensaverCount + 1);
        CHECK(std::find(types.begin(), types.end(), ScreensaverType::MAZE_3D) == types.end());
        CHECK(d.choices[d.selected].type == helix::ui::kDefaultScreensaverType);
    }
    SECTION("every saver too heavy: all listed as too slow, Off selectable, no Random") {
        const auto d = screensaver_dropdown(all_too_slow(), ScreensaverType::MAZE_3D);
        REQUIRE(d.choices.size() == kScreensaverCount + 1);
        CHECK(d.choices.front() == ScreensaverChoice{ScreensaverType::OFF, false});
        CHECK(d.choices[d.selected] == ScreensaverChoice{ScreensaverType::MAZE_3D, true});
        const std::vector<ScreensaverType> types = choice_types(d);
        CHECK(std::find(types.begin(), types.end(), ScreensaverType::RANDOM) == types.end());
    }
    SECTION("every saver too heavy keeps Random only when it is the stored choice") {
        const auto d = screensaver_dropdown(all_too_slow(), ScreensaverType::RANDOM);
        CHECK(d.choices.back() == ScreensaverChoice{ScreensaverType::RANDOM, false});
        CHECK(d.selected == d.choices.size() - 1);
    }
    SECTION("a stored Off is selected as Off") {
        const auto d =
            screensaver_dropdown(FitSet{{ScreensaverType::MAZE_3D}, {}}, ScreensaverType::OFF);
        CHECK(d.selected == 0);
    }
}

TEST_CASE("legacy screensaver type numbers keep the meaning they were written with",
          "[screensaver][screensaver_registry][screensaver_setting]") {
    // Literal, not derived from ScreensaverType or kScreensavers: reordering the registry, adding
    // a saver or compiling one out must never change what an old stored number selects.
    const std::vector<std::string> written{"off",        "toasters",  "starfield", "pipes",
                                           "bounce",     "fireworks", "logo",      "maze",
                                           "hyperspace", "flipclock"};
    REQUIRE(std::size(helix::ui::kLegacyScreensaverTypeNames) == written.size());
    for (size_t i = 0; i < written.size(); i++) {
        CAPTURE(i);
        REQUIRE(helix::ui::legacy_screensaver_name(static_cast<long long>(i)) != nullptr);
        CHECK(helix::ui::legacy_screensaver_name(static_cast<long long>(i)) == written[i]);
        const nlohmann::json number = static_cast<int>(i);
        CHECK(helix::ui::screensaver_name(helix::ui::screensaver_from_setting(
                  &number, ScreensaverType::STARFIELD)) == written[i]);
    }
    CHECK(helix::ui::legacy_screensaver_name(-1) == nullptr);
    CHECK(helix::ui::legacy_screensaver_name(static_cast<long long>(written.size())) == nullptr);
}

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_manager_test_access.h"
#include "screensaver.h"

TEST_CASE_METHOD(LVGLTestFixture, "Random starts a real saver and a different one next run",
                 "[screensaver][screensaver_random]") {
    helix::ScopedGateEnv gate_env;

    auto& mgr = ScreensaverManager::instance();
    mgr.start(ScreensaverType::RANDOM);
    REQUIRE(mgr.is_active());
    const ScreensaverType first = mgr.running_type();
    REQUIRE(helix::ui::find_screensaver(first) != nullptr);

    // Another start while it runs keeps the saver already drawn.
    mgr.start(ScreensaverType::RANDOM);
    CHECK(mgr.running_type() == first);
    mgr.stop();
    CHECK(mgr.running_type() == ScreensaverType::OFF);

    mgr.start(ScreensaverType::RANDOM);
    REQUIRE(mgr.is_active());
    CHECK(helix::ui::find_screensaver(mgr.running_type()) != nullptr);
    CHECK(mgr.running_type() != first);
    mgr.stop();
}

#endif // HELIX_ENABLE_SCREENSAVER
