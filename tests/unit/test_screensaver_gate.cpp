// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/scoped_env.h"
#include "config.h"
#include "display_backend.h"
#include "screensaver_cpu_clock.h"
#include "screensaver_gate.h"
#include "screensaver_level_store.h"
#include "screensaver_phase_timing.h"

#include <cstdint>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ui::BoardFacts;
using helix::ui::CpuSample;
using helix::ui::GateDecision;
using helix::ui::IdleBaseline;
using helix::ui::SaverGateSession;
using helix::ui::SaverLevelEntry;

namespace {

constexpr uint64_t NS = 1000000000ULL;

CpuSample at(double wall_s, double cpu_s) {
    return {static_cast<uint64_t>(cpu_s * NS), static_cast<uint64_t>(wall_s * NS)};
}

} // namespace

// Budget and decision

TEST_CASE("the saver budget follows the core count and drops while printing",
          "[screensaver][screensaver_gate]") {
    using helix::ui::saver_budget_share;
    CHECK(saver_budget_share(8, false, false) == Catch::Approx(1.00));
    CHECK(saver_budget_share(4, false, false) == Catch::Approx(1.00));
    CHECK(saver_budget_share(4, true, false) == Catch::Approx(0.50)); // every core in-order
    CHECK(saver_budget_share(3, false, false) == Catch::Approx(0.75));
    CHECK(saver_budget_share(2, false, false) == Catch::Approx(0.50));
    CHECK(saver_budget_share(1, false, false) == Catch::Approx(0.10));
    CHECK(saver_budget_share(0, false, false) == Catch::Approx(0.10));
    // klippy shares the SoC while printing: these stay where they are on purpose.
    CHECK(saver_budget_share(4, true, true) == Catch::Approx(0.25));
    CHECK(saver_budget_share(3, false, true) == Catch::Approx(0.185));
    CHECK(saver_budget_share(2, false, true) == Catch::Approx(0.125));
    CHECK(saver_budget_share(1, false, true) == Catch::Approx(0.05));
    CHECK(saver_budget_share(0, false, true) == Catch::Approx(0.05));
}

TEST_CASE("a saver draws on two threads with two cores of budget only on an idle 4-core board",
          "[screensaver][screensaver_gate]") {
    using helix::ui::saver_fast_cores;
    CHECK(saver_fast_cores(8, false, 0) == 8);
    CHECK(saver_fast_cores(8, true, 4) == 4);
    CHECK(saver_fast_cores(8, true, 0) == 0); // mixed, fast kind unknown

    struct Row {
        const char* name;
        int cores;
        int fast;
        bool in_order;
        bool printing;
        size_t saver_threads;
        size_t threads;
        double share;
    };
    const Row rows[] = {
        {"four cores", 4, 4, false, false, 4, 2, 2.00},
        {"never more than two threads", 8, 8, false, false, 4, 2, 2.00},
        {"a one-thread saver", 8, 8, false, false, 1, 1, 1.00},
        {"four big and four little", 8, 4, false, false, 4, 2, 2.00},
        {"two big of six", 6, 2, false, false, 4, 1, 1.00},
        {"mixed cores, unranked", 8, 0, false, false, 4, 1, 1.00},
        {"in-order cores", 4, 4, true, false, 4, 1, 0.50},
        {"printing", 8, 8, false, true, 4, 1, 0.25},
        {"three cores", 3, 3, false, false, 4, 1, 0.75},
        {"two cores", 2, 2, false, false, 4, 1, 0.50},
        {"one core", 1, 1, false, false, 4, 1, 0.10},
        {"unknown core count", 0, 0, false, false, 4, 1, 0.10},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto plan = helix::ui::saver_cpu_plan(row.cores, row.fast, row.in_order, row.printing,
                                                    row.saver_threads);
        CHECK(plan.threads == row.threads);
        CHECK(plan.budget_share == Catch::Approx(row.share));
    }
}

TEST_CASE("over budget steps down one level, at the bottom it is too heavy",
          "[screensaver][screensaver_gate]") {
    using helix::ui::decide_saver_level;
    CHECK(decide_saver_level(0.51, 0.50, 0, 2) == GateDecision::STEP_DOWN);
    CHECK(decide_saver_level(0.51, 0.50, 1, 2) == GateDecision::TOO_HEAVY);
    CHECK(decide_saver_level(0.90, 0.50, 2, 4) == GateDecision::STEP_DOWN);
    CHECK(decide_saver_level(0.90, 0.50, 3, 4) == GateDecision::TOO_HEAVY);
    CHECK(decide_saver_level(0.50, 0.50, 0, 2) == GateDecision::KEEP);
    // Far under budget keeps the level: a raise is decided by the comfort streak.
    CHECK(decide_saver_level(0.01, 0.50, 1, 2) == GateDecision::KEEP);
    CHECK(decide_saver_level(0.51, 0.50, 0, 1) == GateDecision::TOO_HEAVY);
}

TEST_CASE("three comfortable windows step the level back up, never past the ceiling",
          "[screensaver][screensaver_gate]") {
    helix::ui::SaverComfortStreak streak;
    CHECK(streak.streak() == 0);
    const std::pair<double, int> windows[] = {{0.59, 1}, {0.6, 2}, {0.61, 0}, {0.1, 1}};
    for (const auto& [share, count] : windows) {
        streak.add(share, 1.0);
        CHECK(streak.streak() == count);
    }
    streak.reset();
    CHECK(streak.streak() == 0);

    struct Row {
        int streak;
        size_t level;
        size_t ceiling;
        GateDecision decision;
    };
    constexpr auto kUp = GateDecision::STEP_UP;
    constexpr auto kKeep = GateDecision::KEEP;
    const Row rows[] = {
        {3, 3, 0, kUp},    {3, 1, 0, kUp},  {10, 0, 0, kKeep}, // at the top
        {2, 3, 0, kKeep},                                      // streak too short
        {10, 2, 2, kKeep}, {10, 2, 1, kUp}, {10, 3, 2, kUp},
    };
    for (const Row& row : rows) {
        CAPTURE(row.streak, row.level, row.ceiling);
        CHECK(helix::ui::decide_saver_level_up(row.level, row.streak, row.ceiling) == row.decision);
    }
}

// Idle baseline and windows

TEST_CASE("the idle baseline is 0 under 3 s of samples and the rate over the last 10 s after",
          "[screensaver][screensaver_gate]") {
    IdleBaseline baseline;
    baseline.add(at(0.0, 0.0));
    baseline.add(at(1.0, 0.1));
    baseline.add(at(2.9, 0.29));
    CHECK(baseline.rate() == 0.0);

    baseline.add(at(3.0, 0.30));
    CHECK(baseline.rate() == Catch::Approx(0.10));

    // Ten busy seconds, then ten quiet ones: only the last ten count.
    IdleBaseline stretch;
    double cpu = 0.0;
    for (int s = 0; s <= 20; s++) {
        stretch.add(at(s, cpu));
        cpu += s < 10 ? 0.9 : 0.05;
    }
    CHECK(stretch.size() == 11);
    CHECK(stretch.rate() == Catch::Approx(0.05));

    stretch.reset();
    CHECK(stretch.size() == 0);
    CHECK(stretch.rate() == 0.0);
}

TEST_CASE("a gate session ignores the first second, then measures 5 s windows net of the baseline",
          "[screensaver][screensaver_gate]") {
    SaverGateSession session;
    session.begin(at(0.0, 0.0), 0.1);

    // A full core during the warm-up second is not counted.
    CHECK_FALSE(session.add(at(0.5, 0.5)).has_value());
    CHECK_FALSE(session.add(at(1.0, 1.0)).has_value());
    CHECK_FALSE(session.add(at(3.0, 1.8)).has_value());

    // 0.4 of a core for 5 s, less 0.1 of baseline.
    const auto first = session.add(at(6.0, 3.0));
    REQUIRE(first.has_value());
    CHECK(*first == Catch::Approx(0.3));

    const auto second = session.add(at(11.0, 4.0));
    REQUIRE(second.has_value());
    CHECK(*second == Catch::Approx(0.1));

    // A restarted window measures from the restart, with no warm-up.
    session.restart_window(at(12.0, 4.5));
    CHECK_FALSE(session.add(at(16.9, 5.9)).has_value());
    const auto third = session.add(at(17.0, 6.0));
    REQUIRE(third.has_value());
    CHECK(*third == Catch::Approx(0.2));
}

// Environment switches

TEST_CASE("screensaver gate switches parse strictly and ignore malformed values",
          "[screensaver][screensaver_gate]") {
    helix::ScopedEnv budget{"HELIX_SCREENSAVER_BUDGET_PCT"};
    helix::ScopedEnv level{"HELIX_SCREENSAVER_LEVEL"};

    unsetenv("HELIX_SCREENSAVER_BUDGET_PCT");
    unsetenv("HELIX_SCREENSAVER_LEVEL");
    CHECK_FALSE(helix::ui::saver_env_overrides().budget_pct.has_value());
    CHECK_FALSE(helix::ui::saver_env_overrides().level.has_value());

    setenv("HELIX_SCREENSAVER_BUDGET_PCT", "25", 1);
    setenv("HELIX_SCREENSAVER_LEVEL", "2", 1);
    CHECK(helix::ui::saver_env_overrides().budget_pct == 25u);
    CHECK(helix::ui::saver_env_overrides().level == 2u);

    for (const char* bad : {"", "abc", "25%", "-5", "0", "401", " 25", "2.5"}) {
        CAPTURE(bad);
        setenv("HELIX_SCREENSAVER_BUDGET_PCT", bad, 1);
        CHECK_FALSE(helix::ui::saver_env_overrides().budget_pct.has_value());
    }
    for (const char* bad : {"", "x", "-1", "100", "1e1"}) {
        CAPTURE(bad);
        setenv("HELIX_SCREENSAVER_LEVEL", bad, 1);
        CHECK_FALSE(helix::ui::saver_env_overrides().level.has_value());
    }
}

// Level store

TEST_CASE("the board fingerprint changes with every component and rounds bogomips to 100",
          "[screensaver][screensaver_gate]") {
    const BoardFacts base{"egl", 4, 1234.0f, 800, 480, 32};
    const std::string print = helix::ui::board_fingerprint(base);
    CHECK(print == "egl/4c/1200bm/800x480/32bpp");

    struct Row {
        const char* name;
        BoardFacts facts;
        bool same;
    };
    const Row rows[] = {
        {"bogomips that round alike", {"egl", 4, 1249.0f, 800, 480, 32}, true},
        {"backend", {"drm", 4, 1234.0f, 800, 480, 32}, false},
        {"cores", {"egl", 2, 1234.0f, 800, 480, 32}, false},
        {"bogomips", {"egl", 4, 1251.0f, 800, 480, 32}, false},
        {"width", {"egl", 4, 1234.0f, 1024, 480, 32}, false},
        {"height", {"egl", 4, 1234.0f, 800, 600, 32}, false},
        {"depth", {"egl", 4, 1234.0f, 800, 480, 16}, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK((helix::ui::board_fingerprint(row.facts) == print) == row.same);
    }
}

TEST_CASE("a stored level is used only for the same version and board, clamped to the ladder",
          "[screensaver][screensaver_gate]") {
    const SaverLevelEntry stored{2, false, "1.2.3 (abc)", "egl/4c/0bm/800x480/32bpp"};

    SaverLevelEntry start = helix::ui::start_entry(stored, stored.version, stored.board, 4, 1);
    CHECK(start.level == 2);
    CHECK_FALSE(start.too_heavy);

    start = helix::ui::start_entry(stored, stored.version, stored.board, 2, 1);
    CHECK(start.level == 1);

    const SaverLevelEntry heavy{1, true, stored.version, stored.board};
    CHECK(helix::ui::start_entry(heavy, stored.version, stored.board, 2, 1).too_heavy);

    for (const auto& [version, board] :
         {std::pair<std::string, std::string>{"1.2.4 (abd)", stored.board},
          std::pair<std::string, std::string>{stored.version, "drm/4c/0bm/800x480/32bpp"}}) {
        INFO("version " << version << ", board " << board);
        const SaverLevelEntry fresh = helix::ui::start_entry(heavy, version, board, 2, 1);
        CHECK(fresh.level == 0);
        CHECK_FALSE(fresh.too_heavy);
        CHECK(fresh.version == version);
        CHECK(fresh.board == board);
    }
    CHECK(helix::ui::start_entry(std::nullopt, stored.version, stored.board, 2, 1).level == 0);
}

TEST_CASE("a level earned with more threads than a run has starts that run a rung lower",
          "[screensaver][screensaver_gate]") {
    SaverLevelEntry stored{1, false, "1.2.3 (abc)", "sdl/8c/0bm/800x480/32bpp"};
    stored.threads = 2;

    SaverLevelEntry start = helix::ui::start_entry(stored, stored.version, stored.board, 4, 2);
    CHECK(start.level == 1);
    CHECK(start.threads == 2);

    start = helix::ui::start_entry(stored, stored.version, stored.board, 4, 1);
    CHECK(start.level == 2);
    CHECK(start.threads == 1);
    CHECK(helix::ui::start_entry(stored, stored.version, stored.board, 2, 1).level == 1);

    // A level earned with fewer threads holds; the gate raises it if the budget allows.
    stored.threads = 1;
    CHECK(helix::ui::start_entry(stored, stored.version, stored.board, 4, 2).level == 1);
    CHECK(helix::ui::start_entry(std::nullopt, stored.version, stored.board, 4, 2).threads == 2);
}

TEST_CASE("malformed level entries are ignored and a written entry parses back",
          "[screensaver][screensaver_gate]") {
    using nlohmann::json;
    SaverLevelEntry entry{1, true, "1.2.3 (abc)", "sdl/8c/0bm/800x480/32bpp"};
    entry.threads = 2;
    const json written = helix::ui::level_entry_json(entry);
    CHECK(helix::ui::parse_level_entry(&written) == entry);
    entry.threads = 1;

    // The version string contains ")" before a quote, so the raw string needs its own
    // delimiter or it would end at "(abc)".
    const json parsed_from_text = json::parse(
        R"json({"level": 1, "too_heavy": true, "version": "1.2.3 (abc)", "board": "sdl/8c/0bm/800x480/32bpp"})json");
    CHECK(helix::ui::parse_level_entry(&parsed_from_text) == entry);

    CHECK_FALSE(helix::ui::parse_level_entry(nullptr).has_value());
    for (const char* bad : {
             R"("level one")",
             R"({"too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": -1, "too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": 1.5, "too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": "1", "too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": 1, "too_heavy": "no", "version": "v", "board": "b"})",
             R"({"level": 1, "too_heavy": false, "board": "b"})",
             R"({"level": 1, "too_heavy": false, "version": "v", "board": 7})",
             R"({"level": 1, "too_heavy": false, "version": "v", "board": "b", "threads": 0})",
             R"({"level": 1, "too_heavy": false, "version": "v", "board": "b", "threads": "2"})",
         }) {
        CAPTURE(bad);
        const json node = json::parse(bad);
        CHECK_FALSE(helix::ui::parse_level_entry(&node).has_value());
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
