// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_statistics_view.h"

#include "../catch_amalgamated.hpp"

using helix::AmsStatistics;
using helix::CounterState;
using helix::MaintenanceCounter;
using helix::PauseCountdown;
using helix::SwapPhase;

TEST_CASE("Pause countdown shows the heater first, then the idle timeout",
          "[statistics][pause_countdown]") {
    CHECK(helix::pause_countdown_text({}).empty());

    PauseCountdown both{599, 71999};
    const std::string heater = helix::pause_countdown_text(both);
    CHECK(heater.find("9:59") != std::string::npos);
    CHECK(heater.find("19:59:59") == std::string::npos);

    PauseCountdown idle_only{std::nullopt, 71999};
    const std::string idle = helix::pause_countdown_text(idle_only);
    CHECK(idle.find("19:59:59") != std::string::npos);
    CHECK(idle != heater);
}

TEST_CASE("Statistics screens show only the figures a system keeps", "[statistics]") {
    AmsStatistics s;
    s.available = true;
    s.total_swaps = 412;
    s.total_pauses = 6;
    CHECK(helix::statistics_summary_lines(s).size() == 2);

    s.load_errors = 3;
    s.swaps_since_incident = 37;
    const auto lines = helix::statistics_summary_lines(s);
    REQUIRE(lines.size() == 4);
    CHECK(lines.back().value == "37");

    s.swaps_since_incident_record = 154;
    CHECK(helix::statistics_summary_lines(s).back().value.find("154") != std::string::npos);

    s.average_swap_seconds[static_cast<size_t>(SwapPhase::Load)] = 19.0;
    s.average_swap_seconds[static_cast<size_t>(SwapPhase::Total)] = 66.0;
    const auto times = helix::swap_time_lines(s);
    REQUIRE(times.size() == 2);
    CHECK(times.back().value == "66.0 s");
}

TEST_CASE("A counter reads against its limit and colors by state", "[statistics]") {
    MaintenanceCounter blade;
    blade.count = 4001;
    blade.limit = 4000;
    CHECK(helix::counter_value_text(blade) == "4001 / 4000");
    MaintenanceCounter restarts;
    restarts.count = 9;
    CHECK(helix::counter_value_text(restarts) == "9");

    CHECK(std::string(helix::counter_pill_variant(CounterState::Over)) == "danger");
    CHECK(std::string(helix::counter_pill_variant(CounterState::Approaching)) == "warning");
    CHECK(std::string(helix::counter_pill_variant(CounterState::Ok)) == "muted");
    CHECK(std::string(helix::counter_pill_variant(CounterState::NoLimit)) == "muted");

    CHECK(helix::counters_over_text(0).empty());
    CHECK(helix::counters_over_text(2).find('2') != std::string::npos);
}

TEST_CASE("A lane's health names only what was measured", "[statistics]") {
    helix::LaneHealth unmeasured;
    unmeasured.lane = 3;
    const std::string none = helix::lane_health_text(unmeasured);
    CHECK_FALSE(none.empty());

    helix::LaneHealth slipping;
    slipping.quality = 0.912;
    slipping.load_slip_pct = 8.8;
    slipping.load_failures = 2;
    const std::string text = helix::lane_health_text(slipping);
    CHECK(text.find("8.8%") != std::string::npos);
    CHECK(text.find('2') != std::string::npos);
    CHECK(text != none);

    // A system that counts loads and measures nothing else (AFC) shows the count;
    // a lane never loaded reads as unmeasured.
    helix::LaneHealth counted;
    counted.loads = 210;
    CHECK(helix::lane_health_text(counted).find("210") != std::string::npos);
    helix::LaneHealth never_loaded;
    never_loaded.loads = 0;
    CHECK(helix::lane_health_text(never_loaded) == none);
}
