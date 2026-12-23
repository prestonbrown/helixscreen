// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/preprint_config_scope.h"
#include "config.h"
#include "gcode_footer_summary.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "motor_ripple_store.h"
#include "preprint_predictor.h"
#include "print_start_checks.h"
#include "print_start_inputs.h"
#include "print_start_plan.h"
#include "print_start_purge_shape.h"
#include "printer_state.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::PurgeFlowTracker;
using helix::calibration::ripple::MotorId;
using helix::calibration::ripple::RippleBand;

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

namespace {

struct Spot {
    double x, y, z;
};

// Two geometries per shape: a rear-right spot low over a 350 bed and a
// front-left spot higher over a 250 bed.
const Spot kSpots[] = {{290.0, 293.0, 0.5}, {4.0, 10.0, 2.0}};

enum class Motion { Blob, Chute, PurgeLine, Pulses, Probing, ZDropping };

/// Feeds 250ms samples of @p motion at @p s for @p ms; returns whether the tracker ever
/// reported a stretch.
bool run(PurgeFlowTracker& t, const Spot& s, Motion motion, int ms) {
    bool seen = false;
    for (int now = 0; now <= ms; now += 250) {
        double x = s.x, y = s.y, z = s.z;
        bool fwd = true;
        switch (motion) {
        case Motion::Blob:
            x += 0.01 * (now % 2), z += now * 0.0004;
            break;
        case Motion::Chute:
            break;
        case Motion::PurgeLine:
            x += now * 0.02;
            break;
        case Motion::Pulses:
            fwd = (now % 3000) < 2000; // 2s push, 1s stop or retract
            break;
        case Motion::Probing:
            z += (now / 500) % 2 ? 5.0 : 0.0, fwd = false;
            break;
        case Motion::ZDropping:
            z += (now / 1000) % 2 ? 1.0 : 0.0;
            break;
        }
        seen = t.note_sample(static_cast<uint64_t>(now), fwd, x, y, z) || seen;
    }
    return seen;
}

} // namespace

TEST_CASE("Purge shape: stationary sustained flow is a purge, the shapes around it are not",
          "[print][voron][purge]") {
    struct Row {
        const char* name;
        Motion motion;
        int ms;
        bool purge;
    };
    const Row rows[] = {
        {"blob: Z rising, XY still", Motion::Blob, 6000, true},
        {"chute: XYZ still", Motion::Chute, 6000, true},
        {"shorter than the sustain window", Motion::Chute,
         static_cast<int>(helix::kPurgeFlowSustainMs) - 250, false},
        {"purge line: XY moving, Z flat", Motion::PurgeLine, 6000, false},
        {"load pulses and retracts", Motion::Pulses, 12000, false},
        {"probing: Z moving, no flow", Motion::Probing, 6000, false},
        {"Z dropping under flow ends the stretch", Motion::ZDropping, 6000, false},
    };
    for (const Spot& s : kSpots) {
        for (const auto& row : rows) {
            INFO(row.name << " at " << s.x << "," << s.y << " z0=" << s.z);
            PurgeFlowTracker t;
            CHECK(run(t, s, row.motion, row.ms) == row.purge);
        }
    }
}

namespace {

/// The Voron's saved bands, as a completed sweep stores them.
std::vector<RippleBand> voron_bands() {
    return {{MotorId::StepperY, 41.6f, 44.9f, 4, 43.2f, 905.0f, 216.0f},
            {MotorId::StepperX, 77.0f, 96.95f, 2, 86.3f, 3011.0f, 215.75f},
            {MotorId::StepperY, 77.0f, 96.95f, 2, 86.3f, 2805.0f, 215.75f},
            {MotorId::StepperY, 153.9f, 179.4f, 1, 172.5f, 1413.0f, 215.6f}};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "outer walls in a shaky band warn, anything else passes",
                 "[print_start][ripple]") {
    PrintStartContext ctx;
    ctx.ripple_bands = voron_bands();
    ctx.outer_wall_speed_mm_s = 86.0f;
    const auto r = gate_outer_wall_speed(ctx);
    REQUIRE(r.verdict == CheckResult::Verdict::Warn);
    CHECK(r.body.find("86") != std::string::npos);
    CHECK(r.body.find("77-97") != std::string::npos);
    CHECK(r.body.find("Try 76 or 97 mm/s") != std::string::npos);
    CHECK_FALSE(r.proceed_label.empty());

    ctx.outer_wall_speed_mm_s = 120.0f;
    CHECK(gate_outer_wall_speed(ctx).verdict == CheckResult::Verdict::Pass);
    ctx.outer_wall_speed_mm_s.reset();
    CHECK(gate_outer_wall_speed(ctx).verdict == CheckResult::Verdict::Pass);
    ctx.outer_wall_speed_mm_s = 86.0f;
    ctx.ripple_bands.clear();
    CHECK(gate_outer_wall_speed(ctx).verdict == CheckResult::Verdict::Pass);
}

namespace {

/// Accepts a save without a database behind it.
class NoDatabaseAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void database_post_item(const std::string&, const std::string&, const json&,
                            helix::SharedCallback<void()>, ErrorCallback) override {}
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "saved bands ask for the footer's wall speed and reach the check",
                 "[print_start][ripple]") {
    using helix::calibration::ripple::RippleResultCache;
    CHECK_FALSE(gcode::footer_read_need(true, true, true).any());
    CHECK(gcode::footer_read_need(true, true, true, true).any());

    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    NoDatabaseAPI api(client, state);
    calibration::ripple::SweepResult saved;
    saved.bands = voron_bands();
    RippleResultCache::instance().save(api, saved);

    FileStartFacts facts;
    facts.outer_wall_speed_mm_s = 86.0f;
    PrintStartContext ctx;
    fill_file_context(ctx, facts);
    RippleResultCache::instance().clear();
    REQUIRE(ctx.outer_wall_speed_mm_s == 86.0f);
    REQUIRE(ctx.ripple_bands.size() == 4);
    CHECK(gate_outer_wall_speed(ctx).verdict == CheckResult::Verdict::Warn);
}
