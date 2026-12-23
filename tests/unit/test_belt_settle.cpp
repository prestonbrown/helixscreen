// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_belt_gap_gauge.h"

#include "../../include/belt_pluck_run.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/script_lines.h"
#include "belt_dsp_probe.h"
#include "belt_pluck_gate.h"
#include "belt_settle.h"
#include "belt_tune_session.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

namespace {

BeltSettleInputs square_bed(float side, std::array<float, 3> probe, float max_velocity) {
    BeltSettleInputs in;
    in.x_min = 0.0f;
    in.x_max = side;
    in.y_min = 0.0f;
    in.y_max = side;
    in.has_xy_limits = true;
    in.probe_point = probe;
    in.max_velocity_mm_s = max_velocity;
    return in;
}

} // namespace

TEST_CASE("a 350 mm Voron at 500 mm/s max velocity laps in about 13 seconds", "[belt][settle]") {
    const auto plan = plan_belt_settle(square_bed(350.0f, {175.0f, 175.0f, 20.0f}, 500.0f));
    REQUIRE(plan.refusal == BeltSettleRefusal::NONE);
    CHECK(plan.speed_mm_s == Catch::Approx(300.0f));
    CHECK(plan.inset_x_mm == Catch::Approx(24.5f));
    CHECK(plan.inset_y_mm == Catch::Approx(24.5f));
    // Three 1204 mm laps plus the 212.8 mm diagonal back to the probe point.
    CHECK(plan.seconds == Catch::Approx(12.75f).margin(0.05f));
    CHECK(plan.timeout_ms == 60000u);

    const std::string lap = "G1 X325.5 Y24.5\n"
                            "G1 X325.5 Y325.5\n"
                            "G1 X24.5 Y325.5\n"
                            "G1 X24.5 Y24.5\n";
    const std::string expected = "SAVE_GCODE_STATE NAME=helix_belt_settle\n"
                                 "G90\n"
                                 "G1 Z20.0 F18000\n"
                                 "G1 X24.5 Y24.5 F18000\n" +
                                 lap + lap + lap +
                                 "G1 X175.0 Y175.0\n"
                                 "M400\n"
                                 "RESTORE_GCODE_STATE NAME=helix_belt_settle";
    CHECK(plan.gcode == expected);
}

TEST_CASE("the laps follow the bed, the velocity limit, the tools and the front motors",
          "[belt][settle][awd]") {
    struct Row {
        const char* name;
        float x_side, y_side, velocity;
        int tools; // 0 is not reported yet, and reads as one
        bool awd;
        float speed, front_y;
        const char* first_corner;
        const char* opposite_corner;
    };
    const Row row = GENERATE(Row{"Voron 2.4 300", 300, 305, 500, 0, false, 300, 21.35f,
                                 "G1 X21.0 Y21.4 F18000", "G1 X279.0 Y283.6"},
                             Row{"0.6 x max_velocity below 500", 350, 350, 200, 0, false, 120,
                                 24.5f, "G1 X24.5 Y24.5 F7200", "G1 X325.5 Y325.5"},
                             Row{"20 mm inset on a small bed", 120, 120, 500, 0, false, 300, 20,
                                 "G1 X20.0 Y20.0 F18000", "G1 X100.0 Y100.0"},
                             Row{"one tool keeps the perimeter", 350, 350, 500, 1, false, 300,
                                 24.5f, "G1 X24.5 Y24.5 F18000", "G1 X325.5 Y325.5"},
                             Row{"2 tools lap the central half", 350, 300, 500, 2, false, 300, 75,
                                 "G1 X87.5 Y75.0 F18000", "G1 X262.5 Y225.0"},
                             Row{"4 tools clear their docks", 270, 270, 500, 4, false, 300, 67.5f,
                                 "G1 X67.5 Y67.5 F18000", "G1 X202.5 Y202.5"},
                             Row{"AWD clears its front motors", 350, 350, 500, 0, true, 300, 50,
                                 "G1 X24.5 Y50.0 F18000", "G1 X325.5 Y325.5"});
    INFO(row.name);
    BeltSettleInputs in =
        square_bed(row.x_side, {row.x_side / 2, row.y_side / 2, 20.0f}, row.velocity);
    in.y_max = row.y_side;
    in.tool_count = row.tools;
    if (row.awd) {
        in.front_clearance_mm = belt_front_clearance_mm(0, /*awd=*/true);
    }
    const auto plan = plan_belt_settle(in);
    REQUIRE(plan.refusal == BeltSettleRefusal::NONE);
    CHECK(plan.speed_mm_s == Catch::Approx(row.speed));
    CHECK(plan.lap_area.y_min == Catch::Approx(row.front_y));
    const auto lines = helix::test::script_lines(plan.gcode);
    REQUIRE(lines.size() == 4 + 4 * belt_settle::kLaps + 3);
    CHECK(lines[3] == row.first_corner);
    CHECK(lines[5] == row.opposite_corner);
}

TEST_CASE("one lap runs one rectangle and still ends at the probe point", "[belt][settle]") {
    BeltSettleInputs in = square_bed(300.0f, {150.0f, 152.5f, 20.0f}, 500.0f);
    in.y_max = 305.0f;
    const auto three = plan_belt_settle(in);
    in.laps = 1;
    const auto one = plan_belt_settle(in);
    REQUIRE(one.refusal == BeltSettleRefusal::NONE);
    const auto lines = helix::test::script_lines(one.gcode);
    REQUIRE(lines.size() == 4 + 4 + 3);
    CHECK(lines[8] == "G1 X150.0 Y152.5");
    CHECK(one.seconds < three.seconds / 2.0f);
}

namespace {

struct XY {
    float x = 0.0f;
    float y = 0.0f;
};

/// Every lap corner the script visits, the approach included: each "G1 X.. Y.."
/// but the last, which returns to the probe point.
std::vector<XY> lap_corners(const std::string& gcode) {
    std::vector<XY> out;
    for (const auto& line : helix::test::script_lines(gcode)) {
        float x = 0.0f;
        float y = 0.0f;
        if (std::sscanf(line.c_str(), "G1 X%f Y%f", &x, &y) == 2) {
            out.push_back({x, y});
        }
    }
    if (!out.empty()) {
        out.pop_back();
    }
    return out;
}

float min_y(const std::vector<XY>& corners) {
    float m = corners.front().y;
    for (const auto& c : corners) {
        m = std::min(m, c.y);
    }
    return m;
}

} // namespace

TEST_CASE("the laps stay over the probed plate", "[belt][settle]") {
    // A Voron 2.4 350's usual mesh_min 40,40 / mesh_max 310,310.
    auto in = square_bed(350.0f, {175.0f, 175.0f, 20.0f}, 500.0f);
    in.plate = BeltSettleArea{40.0f, 310.0f, 40.0f, 310.0f};
    const auto plan = plan_belt_settle(in);
    REQUIRE(plan.refusal == BeltSettleRefusal::NONE);
    const auto lines = helix::test::script_lines(plan.gcode);
    REQUIRE(lines.size() >= 6);
    CHECK(lines[3] == "G1 X40.0 Y40.0 F18000");
    CHECK(lines[5] == "G1 X310.0 Y310.0");

    SECTION("a plate wider than the inset travel never widens the laps") {
        in.plate = BeltSettleArea{-10.0f, 400.0f, -10.0f, 400.0f};
        const auto wide = plan_belt_settle(in);
        const auto wide_lines = helix::test::script_lines(wide.gcode);
        REQUIRE(wide_lines.size() >= 6);
        CHECK(wide_lines[3] == "G1 X24.5 Y24.5 F18000");
        CHECK(wide_lines[5] == "G1 X325.5 Y325.5");
    }
    SECTION("an empty plate is ignored") {
        in.plate = BeltSettleArea{};
        const auto none = plan_belt_settle(in);
        CHECK(helix::test::script_lines(none.gcode)[3] == "G1 X24.5 Y24.5 F18000");
    }
    SECTION("AWD clearance and the plate: the larger front wins") {
        in.front_clearance_mm = 50.0f;
        CHECK(min_y(lap_corners(plan_belt_settle(in).gcode)) == Catch::Approx(50.0f));
        in.front_clearance_mm = 30.0f;
        CHECK(min_y(lap_corners(plan_belt_settle(in).gcode)) == Catch::Approx(40.0f));
    }
}

using namespace helix::ui;
using helix::calibration::dsp_ms_is_capable;
using helix::calibration::kMaxReadMs;

TEST_CASE("pluck_read_budget_ms shrinks with the cores, never past the read limit",
          "[belt][pluck_gate]") {
    // One core keeps most of itself for the UI: a tenth of it over a pluck every 1.5 s.
    CHECK(pluck_read_budget_ms(1, false) == Catch::Approx(150.0));
    CHECK(pluck_read_budget_ms(0, false) == Catch::Approx(150.0));
    CHECK(pluck_read_budget_ms(2, false) == Catch::Approx(kMaxReadMs));
    CHECK(pluck_read_budget_ms(4, true) == Catch::Approx(kMaxReadMs));
}

TEST_CASE("dsp_ms_is_capable brackets the threshold", "[belt][dsp_probe]") {
    CHECK(dsp_ms_is_capable(1.0));
    CHECK(dsp_ms_is_capable(kMaxReadMs - 0.001));
    CHECK_FALSE(dsp_ms_is_capable(kMaxReadMs + 0.001));
    CHECK_FALSE(dsp_ms_is_capable(10000.0));
}

// The pluck flow: quiet, taps, belt A, belt B, compare
//
// The real case streams the 2026-11-30 Voron session (tests/fixtures/belt_plucks/
// voron_2026_11_30/) in the order a user would make it.

namespace {

constexpr const char* kSession = "tests/fixtures/belt_plucks/voron_2026_11_30/";
constexpr size_t kBatch = 64;

std::vector<AccelSample> load(const std::string& name) {
    std::ifstream in(std::string(kSession) + name);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_accel_csv(ss.str());
}

float session_rate() {
    static const float rate = [] {
        const auto q = load("quiet.csv");
        return static_cast<float>(q.size() - 1) / (q.back().time - q.front().time);
    }();
    return rate;
}

/// Streams the clips in batches; returns how many pushes changed the snapshot.
int play(BeltPluckRun& run, const std::vector<std::string>& clips) {
    int changes = 0;
    for (const auto& c : clips) {
        const auto s = load(c);
        for (size_t i = 0; i < s.size(); i += kBatch) {
            AccelBatch b;
            b.samples.assign(s.begin() + static_cast<std::ptrdiff_t>(i),
                             s.begin() +
                                 static_cast<std::ptrdiff_t>(std::min(s.size(), i + kBatch)));
            changes += run.push(b, session_rate()) ? 1 : 0;
        }
    }
    return changes;
}

} // namespace

TEST_CASE("BeltPluckRun moves to the next belt only once this one reads",
          "[belt_tension][pluck_run][slow]") {
    BeltPluckRun run;
    play(run, {"quiet.csv", "quiet.csv"});
    run.skip_taps();
    REQUIRE(run.snapshot().phase == PluckPhase::BELT_A);
    CHECK_FALSE(run.snapshot().toolhead_learned);
    play(run, {"a_pluck_1.csv", "a_pluck_2.csv"});
    CHECK(run.snapshot().reading.verdict == SeriesVerdict::AGAIN);
    CHECK_FALSE(run.next());
    CHECK(run.snapshot().phase == PluckPhase::BELT_A);
    run.restart_belt();
    CHECK(run.snapshot().heard == 0);
}

// The belt gap gauge: pure mapping and severity rules, plus the widget's
// set() contract (no children, safe before layout).

using helix::calibration::belt_tune::kGaugeWarnHz;

TEST_CASE("belt gap severity bands", "[belt][gauge]") {
    constexpr float kTol = 1.0f;
    CHECK(belt_gap_severity(0.0f, kTol) == GapSeverity::MATCHED);
    CHECK(belt_gap_severity(kTol, kTol) == GapSeverity::MATCHED);
    CHECK(belt_gap_severity(-kTol, kTol) == GapSeverity::MATCHED);
    CHECK(belt_gap_severity(kTol + 0.01f, kTol) == GapSeverity::NEAR);
    CHECK(belt_gap_severity(kGaugeWarnHz, kTol) == GapSeverity::NEAR);
    CHECK(belt_gap_severity(-kGaugeWarnHz, kTol) == GapSeverity::NEAR);
    CHECK(belt_gap_severity(kGaugeWarnHz + 0.01f, kTol) == GapSeverity::FAR);
    CHECK(belt_gap_severity(-8.0f, kTol) == GapSeverity::FAR);
    // A tolerance wider than the warning band still reads matched inside it.
    CHECK(belt_gap_severity(3.5f, 4.0f) == GapSeverity::MATCHED);
}

TEST_CASE_METHOD(LVGLTestFixture, "belt gap gauge set() is child-free and layout-safe",
                 "[belt][gauge]") {
    register_belt_gap_gauge_widget();
    lv_obj_t* gauge =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "belt_gap_gauge", nullptr));
    REQUIRE(gauge != nullptr);
    CHECK(lv_obj_get_child_count(gauge) == 0);

    ui_belt_gap_gauge_set(gauge, 2.5f, std::nullopt, 1.0f, 10.0f);
    CHECK(lv_obj_get_child_count(gauge) == 0);
    ui_belt_gap_gauge_set(gauge, -2.5f, 4.0f, 1.0f, 10.0f);
    CHECK(lv_obj_get_child_count(gauge) == 0);

    // Before layout the gauge has zero size; drawing must be a no-op.
    lv_obj_set_size(gauge, 0, 0);
    ui_belt_gap_gauge_set(gauge, 99.0f, -99.0f, 1.0f, 10.0f);
    lv_obj_invalidate(gauge);
    lv_refr_now(nullptr);

    lv_obj_set_size(gauge, 200, 40);
    lv_refr_now(nullptr);
    ui_belt_gap_gauge_set(nullptr, 1.0f, std::nullopt, 1.0f, 10.0f);
    CHECK(lv_obj_get_child_count(gauge) == 0);
}
