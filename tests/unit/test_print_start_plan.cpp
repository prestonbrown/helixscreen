// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_start_plan.cpp
 * @brief HELIX:PLAN parsing, merging and how declared durations price a start
 */

#include "../test_helpers/preprint_config_scope.h"
#include "config.h"
#include "preprint_predictor.h"
#include "print_start_plan.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

constexpr int kSoak = static_cast<int>(PrintStartPhase::SOAKING);
constexpr int kMesh = static_cast<int>(PrintStartPhase::BED_MESH);
constexpr int kBed = static_cast<int>(PrintStartPhase::HEATING_BED);
constexpr int kNozzle = static_cast<int>(PrintStartPhase::HEATING_NOZZLE);
constexpr int kHoming = static_cast<int>(PrintStartPhase::HOMING);

PrintStartPlanLine parsed(const std::string& line) {
    const auto result = parse_print_start_plan(line);
    REQUIRE(result.has_value());
    return *result;
}

PreprintHeating known_heating(float nozzle, float bed) {
    PreprintHeating heating;
    heating.nozzle_seconds = nozzle;
    heating.bed_seconds = bed;
    heating.nozzle_target_known = true;
    return heating;
}

PreprintEntry planned_entry(int total, int heating, std::map<int, int> phases,
                            PreprintDeclaredDurations declared) {
    PreprintEntry e;
    e.total_seconds = total;
    e.timestamp = 1;
    e.phase_durations = std::move(phases);
    e.heating_seconds = heating;
    e.declared = std::move(declared);
    return e;
}

float durations_sum(const PreprintEstimate& estimate) {
    float sum = 0.0f;
    for (const auto& [_, d] : estimate.durations) {
        sum += d;
    }
    return sum;
}

} // namespace

TEST_CASE("HELIX:PLAN lines: the forms read, the tokens dropped, the lines refused",
          "[print_start_plan]") {
    const auto both = PreprintDeclaredDurations{{kSoak, 600}, {kMesh, 90}};
    const auto soak = [](int s) { return PreprintDeclaredDurations{{kSoak, s}}; };
    struct Row {
        std::string line;
        PreprintDeclaredDurations durations;
        size_t dropped = 0;
    };
    std::vector<Row> rows = {
        {"echo: HELIX:PLAN SOAKING=600 BED_MESH=90", both},
        {"// HELIX:PLAN soak=600", soak(600)},
        {"  HELIX:PLAN\tSOAKING=600", soak(600)},
        {"HELIX:PLAN SOAKING=600.0", soak(600)},
        {"HELIX:PLAN SOAKING=599.6", soak(600)},
        {"HELIX:PLAN SOAKING=0", soak(0)},
        {"HELIX:PLAN SOAKING=21600", soak(21600)},
        {"HELIX:PLAN SOAKING=600 SOAKING=300", soak(300)},
        {"HELIX:PLAN", {}},
        {"HELIX:PLAN SOAKING= 600", {}, 2},
        {"HELIX:PLAN A=1 B=2 C=3 D=4 E=5 F=6", {}, 4},
    };
    // One bad token is dropped alone.
    for (const char* token : {"SOAKING=-5", "SOAKING=abc", "SOAKING=1e9", "SOAKING=600x",
                              "SOAKING=", "SOAKING=21601", "SOAKING=1.2.3", "SOAKING=.", "IDLE=5",
                              "COMPLETE=5", "INITIALIZING=5", "FOO=5", "SOAKING", "=5"}) {
        rows.push_back({std::string("HELIX:PLAN ") + token + " BED_MESH=90", {{kMesh, 90}}, 1});
    }
    for (const auto& row : rows) {
        CAPTURE(row.line);
        const auto line = parsed(row.line);
        CHECK(line.durations == row.durations);
        CHECK(line.dropped.size() == row.dropped);
        CHECK_FALSE(line.rejected_whole);
    }

    // The line needs its anchor.
    for (const char* line : {"M117 HELIX:PLAN SOAKING=600", "HELIX:PLANX SOAKING=1",
                             "HELIX:PHASE:SOAKING", "echo: echo: HELIX:PLAN SOAKING=1", ""}) {
        CAPTURE(line);
        CHECK_FALSE(parse_print_start_plan(line));
    }

    // An oversize line, by bytes or by tokens, is refused whole.
    std::string at_limit = "HELIX:PLAN SOAKING=600 ";
    at_limit.append(kMaxPlanLineBytes - at_limit.size(), ' ');
    CHECK(parsed(at_limit).durations == soak(600));
    CHECK_FALSE(parsed(at_limit).rejected_whole);
    std::string tokens = "HELIX:PLAN";
    for (size_t i = 0; i < kMaxPlanTokens; ++i) {
        tokens += " SOAKING=1";
    }
    CHECK_FALSE(parsed(tokens).rejected_whole);
    for (const auto& over : {at_limit + " ", tokens + " SOAKING=1"}) {
        const auto line = parsed(over);
        CHECK(line.rejected_whole);
        CHECK(line.durations.empty());
    }
}

TEST_CASE("merge_declared follows where the run is", "[print_start_plan]") {
    PreprintDeclaredDurations plan{{kMesh, 90}};

    SECTION("a finished phase is left alone") {
        merge_declared(plan, {{kMesh, 500}}, kSoak, 10, {kMesh});
        CHECK(plan.at(kMesh) == 90);
    }
    SECTION("the current phase counts from now") {
        merge_declared(plan, {{kSoak, 600}}, kSoak, 120, {});
        CHECK(plan.at(kSoak) == 720);
    }
    SECTION("a zero for the current phase stays zero") {
        merge_declared(plan, {{kSoak, 0}}, kSoak, 120, {});
        CHECK(plan.at(kSoak) == 0);
    }
    SECTION("a later phase is replaced") {
        merge_declared(plan, {{kMesh, 30}, {kSoak, 5}}, kHoming, 7, {});
        CHECK(plan.at(kMesh) == 30);
        CHECK(plan.at(kSoak) == 5);
    }
}

TEST_CASE("overtime balance is signed", "[print_start_plan]") {
    const std::map<int, int> expected{{kHoming, 40}, {kMesh, 100}, {kSoak, 600}};
    const std::map<int, int> actual{{kHoming, 100}, {kMesh, 80}};
    CHECK(overtime_balance_seconds(expected, actual, kSoak, 630) == 70);
    CHECK(overtime_balance_seconds(expected, actual, kSoak, 10) == 40);
    CHECK(overtime_balance_seconds({}, actual, kSoak, 630) == 0);
}

TEST_CASE("declared_phase_running_over needs a real overrun", "[print_start_plan]") {
    const PreprintDeclaredDurations plan{{kSoak, 600}, {kMesh, 0}};
    CHECK_FALSE(declared_phase_running_over(plan, kSoak, 600));
    CHECK(declared_phase_running_over(plan, kSoak, 601));
    CHECK_FALSE(declared_phase_running_over(plan, kMesh, 9000));
    CHECK_FALSE(declared_phase_running_over(plan, kHoming, 9000));
}

TEST_CASE("a plan overlays the checklist inputs", "[print_start_plan]") {
    std::vector<PrintStartPhase> order{PrintStartPhase::HOMING, PrintStartPhase::BED_MESH,
                                       PrintStartPhase::PURGING};
    std::map<int, int> predicted{{kHoming, 30}, {kMesh, 90}};
    apply_declared_to_checklist({{kSoak, 600}, {kMesh, 0}, {kHoming, 45}}, order, predicted);
    CHECK(order == std::vector<PrintStartPhase>{PrintStartPhase::HOMING, PrintStartPhase::SOAKING,
                                                PrintStartPhase::PURGING});
    CHECK(predicted == std::map<int, int>{{kHoming, 45}, {kSoak, 600}});
}

TEST_CASE("estimate prices declared durations once, with and without history",
          "[print_start_plan]") {
    PreprintConfigScope scope;
    PreprintEntry silent_soak;
    silent_soak.total_seconds = 2000; // an unplanned soak sits inside this
    silent_soak.timestamp = 1;
    silent_soak.phase_durations = {{kMesh, 90}};
    silent_soak.heating_seconds = 100;
    auto unpriced = planned_entry(1200, 300, {{kSoak, 600}}, {{kSoak, 600}});
    unpriced.heating_seconds.reset();

    constexpr float kSum = -1; // no residual: the total is the sum of the durations
    constexpr float kAbsent = -1;
    constexpr float kAny = -2;
    struct Row {
        const char* name;
        std::optional<PreprintEntry> history;
        PreprintHeating heating;
        PreprintPhaseOverrides overrides;
        PreprintDeclaredDurations declared;
        float total;
        int phase;
        float phase_seconds;
    };
    const Row rows[] = {
        {"a declared phase joins", {}, known_heating(0, 0), {}, {{kSoak, 600}}, kSum, kSoak, 600},
        {"declared heating replaces the thermal price",
         {},
         known_heating(0, 200),
         {},
         {{kBed, 300}, {kSoak, 1}},
         kSum,
         kBed,
         300},
        {"nozzle declared 0 needs no placeholder",
         {},
         PreprintHeating{},
         {},
         {{kNozzle, 0}},
         kSum,
         kNozzle,
         kAbsent},
        {"zero removes the phase",
         {},
         known_heating(0, 0),
         {},
         {{kHoming, 0}},
         kSum,
         kHoming,
         kAbsent},
        {"declared beats a skipping override",
         {},
         known_heating(0, 0),
         {{kSoak, false}},
         {{kSoak, 600}},
         kSum,
         kSoak,
         600},
        {"unplanned history adds no residual",
         silent_soak,
         known_heating(0, 0),
         {},
         {{kSoak, 600}},
         kSum,
         kSoak,
         kAny},
        {"planned history gives a residual",
         planned_entry(1200, 300, {{kSoak, 600}}, {{kSoak, 600}}),
         known_heating(0, 120),
         {},
         {{kSoak, 900}},
         1320,
         kSoak,
         kAny},
        {"a declared phase that never signalled",
         planned_entry(1200, 300, {}, {{kSoak, 600}}),
         known_heating(0, 0),
         {},
         {{kSoak, 900}},
         1200,
         kSoak,
         kAny},
        {"an overrun stays out of the residual",
         planned_entry(1200, 300, {{kSoak, 700}}, {{kSoak, 600}}),
         known_heating(0, 0),
         {},
         {{kSoak, 900}},
         1100,
         kSoak,
         kAny},
        {"declared heating is priced once",
         planned_entry(1200, 300, {}, {{kBed, 300}}),
         known_heating(0, 0),
         {},
         {{kBed, 500}},
         1400,
         kBed,
         kAny},
        {"no priced heating, no residual",
         unpriced,
         known_heating(0, 0),
         {},
         {{kSoak, 900}},
         kSum,
         kSoak,
         kAny},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        PreprintPredictor p;
        if (row.history) {
            p.load_entries({*row.history}, 0);
        }
        const auto e = p.estimate(row.heating, row.overrides, row.declared);
        CHECK(e.total_seconds == Catch::Approx(row.total == kSum ? durations_sum(e) : row.total));
        if (row.phase_seconds == kAbsent) {
            CHECK(e.durations.count(row.phase) == 0);
        } else if (row.phase_seconds != kAny) {
            CHECK(e.durations.at(row.phase) == Catch::Approx(row.phase_seconds));
        }
    }
}

TEST_CASE("an estimate without a plan treats planned entries as ordinary runs",
          "[print_start_plan]") {
    PreprintConfigScope scope;
    PreprintEntry plain;
    plain.total_seconds = 400;
    plain.timestamp = 1;
    plain.phase_durations = {{kMesh, 80}};
    plain.heating_seconds = 100;
    PreprintEntry planned = plain;
    planned.declared = PreprintDeclaredDurations{{kSoak, 200}};

    PreprintPredictor mixed;
    mixed.load_entries({plain, planned}, 0);
    PreprintPredictor unmarked;
    unmarked.load_entries({plain, plain}, 0);

    const auto a = mixed.estimate(known_heating(30, 40));
    const auto b = unmarked.estimate(known_heating(30, 40));
    CHECK(a.total_seconds == Catch::Approx(b.total_seconds));
    CHECK(a.durations == b.durations);
}

TEST_CASE("declared durations survive the history file", "[print_start_plan]") {
    PreprintConfigScope scope;
    PreprintEntry e = planned_entry(100, 10, {{kMesh, 20}}, {{kSoak, 600}, {kMesh, 0}});
    e.timestamp = 12;
    PreprintEntry plain;
    plain.total_seconds = 50;
    plain.timestamp = 13;

    const auto stored = PreprintPredictor::entries_to_json({e, plain});
    CHECK(stored[0]["declared"]["SOAKING"].get<int>() == 600);
    CHECK(stored[0]["declared"]["BED_MESH"].get<int>() == 0);
    CHECK_FALSE(stored[1].contains("declared"));

    nlohmann::json doctored = stored;
    doctored[0]["declared"]["NOT_A_PHASE"] = 5;
    doctored[0]["declared"]["IDLE"] = 5;
    doctored[0]["declared"]["QGL"] = -3;
    doctored[0]["declared"]["PURGING"] = "oops";
    doctored[0]["declared"]["CLEANING"] = 99999;
    Config::get_instance()->set<nlohmann::json>("/print_start_history/entries", doctored);

    const auto loaded = PreprintPredictor::load_entries_from_config();
    REQUIRE(loaded.size() == 2);
    REQUIRE(loaded[0].declared);
    CHECK(*loaded[0].declared == PreprintDeclaredDurations{{kSoak, 600}, {kMesh, 0}});
    CHECK_FALSE(loaded[1].declared);
}
