// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_statistics.h"
#include "ams_statistics_source.h"
#include "happy_hare_statistics.h"

#include "../catch_amalgamated.hpp"

using helix::AmsStatistics;
using helix::CounterState;
using helix::LaneQualityGrade;
using helix::MaintenanceCounter;
using helix::SwapPhase;
using helix::happy_hare::MachineUnit;
using helix::happy_hare::read_statistics;
using namespace helix::test;

namespace {

MachineUnit unit(const std::string& name, int first_gate, int num_gates,
                 std::optional<bool> encoder) {
    MachineUnit u;
    u.name = name;
    u.first_gate = first_gate;
    u.num_gates = num_gates;
    u.has_encoder = encoder;
    return u;
}

/// save_variables as Happy Hare 4.2 and 4.3 both leave it after 40 swaps on a
/// two-unit rig: an ERCF with an encoder ("ercf", gates 0-3) and a Box Turtle
/// without ("bt", gates 4-5).
nlohmann::json two_unit_variables() {
    return {
        {"mmu__revision", 1},
        {"mmu_ercf_calibration_bowden_lengths", {500.0, 500.0, 500.0, 500.0}},
        {"mmu_statistics_swaps",
         {{"total_swaps", 40},
          {"swaps_since_pause", 12},
          {"swaps_since_pause_record", 31},
          {"total_pauses", 3},
          {"pause", 754.5},
          {"unload", 400.0},
          {"load", 360.0},
          {"total", 1200.0}}},
        {"mmu_statistics_counters",
         {{"cutter_blade",
           {{"count", 4001},
            {"limit", 4000},
            {"warning", "Inspect/replace filament cutting blade"},
            {"pause", false}}},
          {"servo_down", {{"count", 120}, {"limit", 5000}, {"warning", ""}, {"pause", true}}},
          {"mmu_restarts", {{"count", 7}, {"limit", -1}, {"warning", ""}}}}},
        {"mmu_ercf_statistics_gate_1",
         {{"pauses", 1},
          {"loads", 20},
          {"load_distance", 10000.0},
          {"load_delta", 150.0},
          {"unloads", 19},
          {"unload_distance", 9500.0},
          {"unload_delta", 95.0},
          {"load_failures", 2},
          {"unload_failures", 0},
          {"quality", 0.97}}},
        {"mmu_bt_statistics_gate_0",
         {{"pauses", 0},
          {"loads", 5},
          {"load_distance", 4000.0},
          {"load_delta", 0.0},
          {"unloads", 5},
          {"unload_distance", 4000.0},
          {"unload_delta", 0.0},
          {"load_failures", 0},
          {"unload_failures", 1},
          {"quality", -1.0}}},
    };
}

const MaintenanceCounter* find_counter(const AmsStatistics& s, const std::string& id) {
    for (const auto& c : s.counters) {
        if (c.id == id) {
            return &c;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Happy Hare statistics read from save_variables", "[ams][happy_hare][statistics]") {
    // The ERCF unit is published as "ERCF"; save_variables keeps every key lowercase.
    const AmsStatistics s =
        read_statistics(two_unit_variables(), {unit("ERCF", 0, 4, true), unit("bt", 4, 2, false)});
    REQUIRE(s.available);

    SECTION("lifetime swaps, pauses and the run since the last incident") {
        CHECK(s.total_swaps == 40);
        CHECK(s.total_pauses == 3);
        CHECK(s.paused_seconds == Catch::Approx(754.5));
        CHECK(s.swaps_since_incident == 12);
        CHECK(s.swaps_since_incident_record == 31);
    }
    SECTION("averages per swap; a phase it never timed stays unknown") {
        const auto& avg = s.average_swap_seconds;
        CHECK(*avg[static_cast<size_t>(SwapPhase::Unload)] == Catch::Approx(10.0));
        CHECK(*avg[static_cast<size_t>(SwapPhase::Load)] == Catch::Approx(9.0));
        CHECK(*avg[static_cast<size_t>(SwapPhase::Total)] == Catch::Approx(30.0));
        CHECK_FALSE(avg[static_cast<size_t>(SwapPhase::Purge)].has_value());
    }
    SECTION("each unit's gates land at its own global lanes") {
        REQUIRE(s.lanes.size() == 2);
        const auto& ercf1 = s.lanes[0];
        CHECK(ercf1.lane == 1);
        CHECK(ercf1.loads == 20);
        CHECK(ercf1.load_failures == 2);
        CHECK(*ercf1.load_slip_pct == Catch::Approx(1.5));
        CHECK(*ercf1.unload_slip_pct == Catch::Approx(1.0));
        CHECK(*ercf1.quality == Catch::Approx(0.97));

        const auto& bt0 = s.lanes[1];
        CHECK(bt0.lane == 4);
        CHECK(bt0.unload_failures == 1);
        CHECK_FALSE(bt0.quality.has_value());
        CHECK_FALSE(bt0.load_slip_pct.has_value()); // no encoder, no slippage
    }
    SECTION("counters, their limits and whether they pause") {
        const auto* blade = find_counter(s, "cutter_blade");
        REQUIRE(blade != nullptr);
        CHECK(blade->count == 4001);
        CHECK(blade->limit == 4000);
        CHECK(blade->warning == "Inspect/replace filament cutting blade");
        CHECK(helix::classify_counter(*blade) == CounterState::Over);

        const auto* servo = find_counter(s, "servo_down");
        REQUIRE(servo != nullptr);
        CHECK(servo->pauses_print);
        CHECK(helix::classify_counter(*servo) == CounterState::Ok);

        const auto* restarts = find_counter(s, "mmu_restarts");
        REQUIRE(restarts != nullptr);
        CHECK_FALSE(restarts->limit.has_value());
        CHECK(helix::classify_counter(*restarts) == CounterState::NoLimit);

        CHECK(helix::counters_over_limit(s) == 1);
    }
}

TEST_CASE("Happy Hare statistics with nothing persisted are unavailable",
          "[ams][happy_hare][statistics]") {
    const AmsStatistics s = read_statistics({{"mmu__revision", 1}, {"mmu_ercf_gate_selected", 2}},
                                            {unit("ercf", 0, 4, true)});
    CHECK_FALSE(s.available);
    CHECK(s.lanes.empty());
    CHECK(s.counters.empty());
}

TEST_CASE("Counter limits: Happy Hare's is strict, AFC's is reached at the limit",
          "[ams][statistics]") {
    MaintenanceCounter c;
    c.count = 4000;
    c.limit = 4000;
    c.limit_exclusive = true;
    CHECK(helix::classify_counter(c) == CounterState::Ok);
    c.limit_exclusive = false;
    CHECK(helix::classify_counter(c) == CounterState::Over);

    c.count = 3100;
    c.warn_from = 3000;
    CHECK(helix::classify_counter(c) == CounterState::Approaching);
    c.count = 2999;
    CHECK(helix::classify_counter(c) == CounterState::Ok);
}

TEST_CASE("A counter crossing its limit is news only once, and never on first sight",
          "[ams][statistics]") {
    const auto stats = [](int64_t blade_count) {
        AmsStatistics s;
        s.available = true;
        MaintenanceCounter c;
        c.id = "cutter_blade";
        c.count = blade_count;
        c.limit = 4000;
        s.counters.push_back(c);
        return s;
    };
    // On connect a counter already over is where things stand, not a crossing.
    CHECK(helix::counters_newly_over(AmsStatistics{}, stats(4500)).empty());
    CHECK(helix::counters_newly_over(stats(4000), stats(4001)) ==
          std::vector<std::string>{"cutter_blade"});
    CHECK(helix::counters_newly_over(stats(4001), stats(4002)).empty());
}

TEST_CASE("Lane quality grades on Happy Hare's scale", "[ams][statistics]") {
    CHECK(helix::grade_lane_quality(std::nullopt) == LaneQualityGrade::Unknown);
    CHECK(helix::grade_lane_quality(-1.0) == LaneQualityGrade::Unknown);
    CHECK(helix::grade_lane_quality(0.99) == LaneQualityGrade::Perfect);
    CHECK(helix::grade_lane_quality(0.985) == LaneQualityGrade::Perfect);
    CHECK(helix::grade_lane_quality(0.97) == LaneQualityGrade::Great);
    CHECK(helix::grade_lane_quality(0.95) == LaneQualityGrade::Good);
    CHECK(helix::grade_lane_quality(0.93) == LaneQualityGrade::Marginal);
    CHECK(helix::grade_lane_quality(0.91) == LaneQualityGrade::Degraded);
    CHECK(helix::grade_lane_quality(0.86) == LaneQualityGrade::Poor);
    CHECK(helix::grade_lane_quality(0.80) == LaneQualityGrade::Terrible);
}

TEST_CASE_METHOD(HhFourGates, "Happy Hare backend keeps statistics from save_variables",
                 "[ams][happy_hare][statistics]") {
    auto* source = helper.as<helix::IAmsStatistics>();
    REQUIRE(source != nullptr);
    CHECK_FALSE(source->get_statistics().available);
    feed_params(helper, {{"save_variables", {{"variables", two_unit_variables()}}}});
    const AmsStatistics s = source->get_statistics();
    REQUIRE(s.available);
    CHECK(s.total_swaps == 40);
    // A frame without the variables member is no news, and keeps what was read.
    feed_params(helper, {{"save_variables", nlohmann::json::object()}});
    CHECK(source->get_statistics().total_swaps == 40);

    REQUIRE(source->reset_counter("cutter_blade").success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_STATS COUNTER=cutter_blade RESET=1"});
    // COUNTER= is one bare word to Happy Hare: anything else is refused, never sent.
    CHECK_FALSE(source->reset_counter("blade; FIRMWARE_RESTART").success());
    CHECK(helper.captured_gcodes.size() == 1);
}

TEST_CASE_METHOD(HhFourGates, "Happy Hare pause countdown reads the reactor clock",
                 "[ams][happy_hare][pause_countdown]") {
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    auto* deadlines = helper.as<helix::IPauseDeadlines>();
    REQUIRE(deadlines != nullptr);

    SECTION("4.3: heater off and idle timeout count down between frames") {
        // Paused at reactor 1000 s: heater off at 1300 s, idle timeout at 1900 s.
        helper.feed_mmu_status_at({{"hotend_off_time", 1300.0}, {"idle_timeout_time", 1900.0}},
                                  1000.0);
        auto c = deadlines->get_pause_countdown();
        CHECK(c.heater_off_s == 300);
        CHECK(c.idle_timeout_s == 900);

        wall += 120; // two minutes on, no frame in between
        c = deadlines->get_pause_countdown();
        CHECK(c.heater_off_s == 180);
        CHECK(c.idle_timeout_s == 780);

        // Past the heater deadline, before Happy Hare's next frame clears it: the heater
        // line is gone and the idle timeout shows.
        wall += 600;
        c = deadlines->get_pause_countdown();
        CHECK_FALSE(c.heater_off_s.has_value());
        CHECK(c.idle_timeout_s == 180);
        CHECK(helix::pause_countdown_text(c).find("3:00") != std::string::npos);

        // Past both deadlines: nothing left to count down.
        wall += 180;
        CHECK(helix::pause_countdown_text(deadlines->get_pause_countdown()).empty());

        // MMU_UNLOCK: the heater timer is cancelled.
        helper.feed_mmu_status_at({{"hotend_off_time", nullptr}}, 1720.0);
        c = deadlines->get_pause_countdown();
        CHECK_FALSE(c.heater_off_s.has_value());
        CHECK(c.idle_timeout_s.has_value());
    }
    SECTION("4.2 publishes neither field") {
        helper.feed_mmu_status_at({{"reason_for_pause", "Runout"}}, 1000.0);
        const auto c = deadlines->get_pause_countdown();
        CHECK_FALSE(c.heater_off_s.has_value());
        CHECK_FALSE(c.idle_timeout_s.has_value());
    }
}

TEST_CASE("Happy Hare pause countdown keeps time through a slow main thread",
          "[ams][happy_hare][pause_countdown]") {
    MockPrinter printer;
    helix::test::FakeMoonrakerClient client;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> reg(&printer.api, &client);
    AmsBackendHappyHareTestHelper& helper = *reg;
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    REQUIRE(helper.start().success());
    auto* deadlines = helper.as<helix::IPauseDeadlines>();
    REQUIRE(deadlines != nullptr);
    const auto frame = [&](const nlohmann::json& mmu, double eventtime) {
        REQUIRE(client.fire_notification(
            "notify_status_update",
            {{"method", "notify_status_update"},
             {"params", nlohmann::json::array({{{"mmu", mmu}}, eventtime})}}));
    };
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain(); };

    // Paused at reactor 1000 s, the heater going off at 1300 s.
    frame({{"hotend_off_time", 1300.0}}, 1000.0);
    drain();
    REQUIRE(deadlines->get_pause_countdown().heater_off_s == 300);

    // A frame comes in on time 30 s later, and the main thread reaches it 30 s after that.
    wall += 30;
    frame({{"action", "Idle"}}, 1030.0);
    wall += 30;
    drain();
    CHECK(deadlines->get_pause_countdown().heater_off_s == 240);
}
