// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_usage.h"

#include <chrono>

#include "../catch_amalgamated.hpp"

using namespace std::chrono_literals;
using helix::SaverRunEnd;
using helix::SaverUsage;
using helix::SaverUsageWindow;

namespace {

const SaverUsage::Clock::time_point T0 = SaverUsage::Clock::time_point{} + 1000s;

} // namespace

TEST_CASE("SaverUsage counts each run's start, seconds, ending and level",
          "[screensaver][screensaver_usage]") {
    SaverUsage usage;
    usage.end(SaverRunEnd::TOUCH, 0, T0);
    CHECK(usage.window(T0).empty());

    usage.begin("maze", T0);
    CHECK(usage.running());
    usage.end(SaverRunEnd::TOUCH, 2, T0 + 90s);
    CHECK_FALSE(usage.running());
    usage.begin("maze", T0 + 90s);
    usage.end(SaverRunEnd::TOO_HEAVY, 4, T0 + 100s);
    usage.begin("pipes", T0 + 100s);
    usage.end(SaverRunEnd::OTHER, 0, T0 + 130s);
    usage.begin(helix::kSaverUsageBlackScreen, T0 + 130s);
    usage.end(SaverRunEnd::TOUCH, std::nullopt, T0 + 135s);
    // Starting a run while one is open ends the open one as other, with no level.
    usage.begin("pipes", T0 + 135s);
    usage.begin("maze", T0 + 155s);

    const SaverUsageWindow w = usage.window(T0 + 165s);
    CHECK(w.starts == std::map<std::string, int>{{"black_screen", 1}, {"maze", 3}, {"pipes", 2}});
    CHECK(w.shown_sec ==
          std::map<std::string, int>{{"black_screen", 5}, {"maze", 110}, {"pipes", 50}});
    CHECK(w.woke_by_touch == std::map<std::string, int>{{"black_screen", 1}, {"maze", 1}});
    CHECK(w.too_heavy == std::map<std::string, int>{{"maze", 1}});
    CHECK(w.stopped_other == std::map<std::string, int>{{"pipes", 2}});
    CHECK(w.settled_levels ==
          std::map<std::string, int>{{"maze:2", 1}, {"maze:4", 1}, {"pipes:0", 1}});
}

TEST_CASE("SaverUsage windows split an open run and carry part seconds",
          "[screensaver][screensaver_usage]") {
    SaverUsage usage;
    usage.begin("maze", T0);

    const SaverUsageWindow first = usage.window(T0 + 30s);
    CHECK(first.shown_sec == std::map<std::string, int>{{"maze", 30}});
    CHECK(first.starts == std::map<std::string, int>{{"maze", 1}});
    usage.reset_window(T0 + 30s);
    CHECK(usage.running());

    usage.end(SaverRunEnd::TOUCH, 0, T0 + 45s + 600ms);
    const SaverUsageWindow second = usage.window(T0 + 50s);
    CHECK(second.shown_sec == std::map<std::string, int>{{"maze", 15}});
    CHECK(second.starts.empty());
    CHECK(second.woke_by_touch == std::map<std::string, int>{{"maze", 1}});
    usage.reset_window(T0 + 50s);
    CHECK(usage.window(T0 + 60s).empty());

    // 0.6 s carried and 0.3 s more are under a second; another 0.5 s makes one.
    usage.begin("maze", T0 + 60s);
    usage.end(SaverRunEnd::OTHER, 0, T0 + 60s + 300ms);
    CHECK(usage.window(T0 + 61s).shown_sec.empty());
    CHECK(usage.window(T0 + 61s).starts == std::map<std::string, int>{{"maze", 1}});
    usage.begin("maze", T0 + 61s);
    usage.end(SaverRunEnd::OTHER, 0, T0 + 61s + 500ms);
    CHECK(usage.window(T0 + 62s).shown_sec == std::map<std::string, int>{{"maze", 1}});
}
