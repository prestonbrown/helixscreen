// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_tension_types.h"
#include "belt_test_curves.h"
#include "belt_tune_session.h"
#include "shaper_csv_parser.h"

#include <cmath>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
using helix::calibration::test::lorentzian_curve;
using helix::calibration::test::response_from;
using helix::calibration::test::windowed;

namespace {

constexpr float kLo = 5.0f;
constexpr float kHi = 135.0f;
constexpr float kBinHz = 3200.0f / 4096.0f;

std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/";
    }
    return "tests/fixtures/";
}

BeltCurve load_fixture(const std::string& name) {
    const std::string path = fixture_dir() + "belt_sweeps/" + name;
    auto data = parse_resonance_csv(path);
    INFO("fixture missing or unparsable: " << path);
    REQUIRE(data.error == ResonanceCsvError::NONE);
    REQUIRE_FALSE(data.curve.empty());
    return data.curve;
}

/// One path of a hardware capture pair, through the parser: path 'A' reads
/// `<name>_axis_1_-1.csv`, 'B' reads `<name>_axis_1_1.csv`.
BeltResponse load_fixture_response(const std::string& name, char path) {
    const std::string file =
        fixture_dir() + "belt_sweeps/" + name + (path == 'A' ? "_axis_1_-1.csv" : "_axis_1_1.csv");
    auto data = parse_resonance_csv(file);
    INFO("fixture missing or unparsable: " << file);
    REQUIRE(data.error == ResonanceCsvError::NONE);
    REQUIRE_FALSE(data.in_plane.empty());
    return BeltResponse{data.curve, data.in_plane};
}

/// A sharp synthetic peak: its zone centroid sits close to it.
BeltCurve one_peak(float hz, float lo = kLo, float hi = kHi) {
    return lorentzian_curve({{hz, 1e4f}}, lo, hi, kBinHz, 0.01f, 1.0f);
}

BeltResponse peak_response(float hz) {
    return response_from(one_peak(hz));
}

/// A session whose round 0 is the two responses, compared on psd_xyz as RESULTS does.
BeltTuneSession session_from(const BeltResponse& a, const BeltResponse& b, BeltTensionerKind kind,
                             float lo = kLo, float hi = kHi) {
    return BeltTuneSession(a, b, compare_belt_paths(a.xyz, b.xyz, lo, hi), lo, hi, kind);
}

/// Round 0 from one peak per path over the full band.
BeltTuneSession session_for(float a_hz, float b_hz, BeltTensionerKind kind) {
    return session_from(peak_response(a_hz), peak_response(b_hz), kind);
}

/// The unexcited floor of a synthetic narrow sweep.
constexpr float kFloor = 0.01f;

/// Both paths swept over the session's sweep window: driven bins inside it,
/// the unexcited floor across the rest of the band.
const BeltTuneRound& sweep_curves(BeltTuneSession& s, const BeltCurve& a, const BeltCurve& b) {
    REQUIRE(s.sweep_window().has_value());
    const auto w = *s.sweep_window();
    return s.add_round(windowed(response_from(a), w, kFloor),
                       windowed(response_from(b), w, kFloor));
}

const BeltTuneRound& sweep(BeltTuneSession& s, float a_hz, float b_hz) {
    return sweep_curves(s, one_peak(a_hz), one_peak(b_hz));
}

/// The zone's baseline pair, both rounds alike: the stage moves on to TUNE.
void baseline(BeltTuneSession& s, float a_hz, float b_hz) {
    REQUIRE(s.stage() == BeltTuneStage::BASELINE);
    sweep(s, a_hz, b_hz);
    sweep(s, a_hz, b_hz);
    REQUIRE(s.stage() == BeltTuneStage::TUNE);
}

/// A narrow sweep of one symmetric three-bin peak on a 0.25 Hz grid, zero
/// across the rest of the sweep window and FLOOR outside it: its zone
/// centroid is exactly centre_hz and its zone power 4 x scale.
BeltResponse triangle(float centre_hz, float scale, BeltSweepWindow swept) {
    BeltCurve c;
    for (int i = 0; i <= 520; ++i) {
        const float f = kLo + 0.25f * static_cast<float>(i);
        float v = (f < swept.freq_start_hz || f > swept.freq_end_hz) ? kFloor : 0.0f;
        if (f == centre_hz) {
            v = 2.0f * scale;
        } else if (f == centre_hz - 0.25f || f == centre_hz + 0.25f) {
            v = scale;
        }
        c.emplace_back(f, v);
    }
    return response_from(c);
}

/// Both paths swept as exact three-bin peaks: their centroids are a_hz and b_hz.
const BeltTuneRound& sweep_exact(BeltTuneSession& s, float a_hz, float b_hz) {
    REQUIRE(s.sweep_window().has_value());
    const auto w = *s.sweep_window();
    return s.add_round(triangle(a_hz, 1.0f, w), triangle(b_hz, 1.0f, w));
}

/// tuning(), with the baseline pair read as exact peaks: the gap is exactly
/// b1_hz - a_hz. The rate is the calibration's, measured on Lorentzian peaks.
BeltTuneSession tuning_exact(float a_hz, float b0_hz, float b1_hz, BeltTensionerKind kind) {
    auto s = session_for(a_hz, b0_hz, kind);
    REQUIRE(s.add_calibration_sweep(peak_response(a_hz), peak_response(b1_hz)).registered);
    sweep_exact(s, a_hz, b1_hz);
    sweep_exact(s, a_hz, b1_hz);
    REQUIRE(s.stage() == BeltTuneStage::TUNE);
    return s;
}

/// A session past calibration and its baseline pair: round 0 at (a_hz,
/// b0_hz), B adjusted, and the calibration turn moved B to b1_hz.
BeltTuneSession tuning(float a_hz, float b0_hz, float b1_hz, BeltTensionerKind kind) {
    auto s = session_for(a_hz, b0_hz, kind);
    REQUIRE(s.stage() == BeltTuneStage::CALIBRATE);
    REQUIRE(s.adjusted_path() == BeltPath::PATH_B);
    REQUIRE(s.add_calibration_sweep(peak_response(a_hz), peak_response(b1_hz)).registered);
    baseline(s, a_hz, b1_hz);
    return s;
}

/// A flat zone: no peak anywhere in the sweep.
BeltCurve flat_curve(float level = 5.0f) {
    BeltCurve flat;
    for (float f = kLo; f < kHi; f += kBinHz) {
        flat.emplace_back(f, level);
    }
    return flat;
}

BeltPeak pk(float hz, float amp) {
    return BeltPeak{hz, amp};
}

BeltComparison cmp_with(std::vector<BeltPeakPair> pairs, std::vector<BeltPeak> unpaired_a = {},
                        std::vector<BeltPeak> unpaired_b = {}) {
    BeltComparison c;
    c.valid = true;
    c.peaks.pairs = std::move(pairs);
    c.peaks.unpaired_a = std::move(unpaired_a);
    c.peaks.unpaired_b = std::move(unpaired_b);
    c.peaks.threshold_hz = belt_verdict::kPairMaxHz;
    return c;
}

} // namespace

// Shape warning, real captures, tolerance

TEST_CASE("shape warning: an unpaired tallest peak above the amplitude floor", "[belt][tune]") {
    SECTION("both tallest peaks unpaired") {
        CHECK(tallest_peak_unpaired(cmp_with({{pk(60.0f, 30.0f), pk(61.0f, 30.0f)}},
                                             {pk(98.0f, 100.0f)}, {pk(110.0f, 90.0f)})));
    }
    SECTION("either tallest peak unpaired") {
        CHECK(tallest_peak_unpaired(cmp_with(
            {{pk(36.0f, 100.0f), pk(35.0f, 95.0f)}, {pk(131.0f, 50.0f), pk(133.0f, 45.0f)}},
            {pk(118.0f, 10.0f)}, {pk(119.5f, 98.0f)})));
    }
    SECTION("paired tallest peaks raise none") {
        CHECK_FALSE(tallest_peak_unpaired(cmp_with(
            {{pk(50.0f, 100.0f), pk(52.0f, 100.0f)}, {pk(80.0f, 60.0f), pk(86.0f, 60.0f)}})));
    }
    SECTION("an unpaired tallest peak under 20% of the other path's is a weak path") {
        CHECK_FALSE(tallest_peak_unpaired(
            cmp_with({{pk(98.0f, 100.0f), pk(99.0f, 10.0f)}}, {}, {pk(50.0f, 15.0f)})));
    }
    SECTION("an invalid comparison raises none") {
        CHECK_FALSE(tallest_peak_unpaired(BeltComparison{}));
    }
}

TEST_CASE("tune zone on real captures", "[belt][tune]") {
    SECTION("Voron 2.4: B's unpaired belt hump steers against A's nearest peak") {
        const BeltResponse a{load_fixture("voron24_kalico_axis_1_-1.csv"), {}};
        const BeltResponse b{load_fixture("voron24_kalico_axis_1_1.csv"), {}};
        const auto c = tune_zone_candidates(a, b, 5.0f, 135.0f);
        REQUIRE_FALSE(c.empty());
        const auto it = std::find_if(c.begin(), c.end(), [](const BeltZoneCandidate& z) {
            return z.zone.source == BeltZoneSource::TALLEST_UNPAIRED;
        });
        REQUIRE(it != c.end());
        INFO("zone A " << it->zone.adj_hz << " B " << it->zone.ref_hz << " window "
                       << it->zone.window.freq_start_hz << "-" << it->zone.window.freq_end_hz);
        CHECK(it->zone.adj_hz == Catch::Approx(131.5f).margin(0.1f));
        CHECK(it->zone.ref_hz == Catch::Approx(119.5f).margin(0.1f));
        // Midpoint 125.5 +- (12/2 + 5), clamped at the band top.
        CHECK(it->zone.window.freq_start_hz == Catch::Approx(114.5f).margin(0.5f));
        CHECK(it->zone.window.freq_end_hz == Catch::Approx(135.0f).margin(0.5f));

        const auto s = session_from(a, b, BeltTensionerKind::SCREW, 5.0f, 135.0f);
        CHECK(s.show_mechanical_hint());
    }

    SECTION("K1C (98.9%): candidates now, and the stage follows the gap") {
        const BeltResponse a{load_fixture("k1c_axis_1_-1.csv"), {}};
        const BeltResponse b{load_fixture("k1c_axis_1_1.csv"), {}};
        const auto s = session_from(a, b, BeltTensionerKind::SCREW, 5.0f, 133.333f);
        REQUIRE_FALSE(s.candidates().empty());
        CHECK_FALSE(s.zone().has_value());
        const float threshold = std::max(s.tolerance_hz(), belt_tune::kCalibrationMinMoveHz);
        INFO("gap " << s.gap_hz() << " threshold " << threshold);
        CHECK(s.stage() == (std::abs(s.gap_hz()) <= threshold ? BeltTuneStage::ALREADY_MATCHED
                                                              : BeltTuneStage::CALIBRATE));
    }
}

// Stages, already matched, calibration

TEST_CASE("calibration on Voron data: one turn does not register, two do", "[belt][tune]") {
    auto s = session_from(load_fixture_response("voron24_settled", 'A'),
                          load_fixture_response("voron24_settled", 'B'), BeltTensionerKind::SCREW,
                          5.0f, 135.0f);
    REQUIRE(s.adjusted_path() == BeltPath::PATH_B);

    // The 27.8-47.8 candidate moved +0.06; the 118.6-135 zone 1.17 the wrong way.
    const auto one = s.add_calibration_sweep(load_fixture_response("voron24_turn1", 'A'),
                                             load_fixture_response("voron24_turn1", 'B'));
    CHECK_FALSE(one.registered);
    CHECK(one.turns == 1.0f);
    CHECK(one.move_hz == Catch::Approx(0.06f).margin(0.05f));
    CHECK(s.stage() == BeltTuneStage::CALIBRATE);

    const auto two = s.add_calibration_sweep(load_fixture_response("voron24_turn2", 'A'),
                                             load_fixture_response("voron24_turn2", 'B'));
    CHECK(two.registered);
    CHECK(two.move_hz == Catch::Approx(3.43f).margin(0.05f));
    CHECK(s.stage() == BeltTuneStage::BASELINE);
    REQUIRE(s.zone().has_value());
    CHECK(s.zone()->window.freq_start_hz == Catch::Approx(118.6f).margin(0.1f));
    CHECK(s.zone()->window.freq_end_hz == Catch::Approx(135.0f).margin(0.1f));
    REQUIRE(s.hz_per_turn().has_value());
    CHECK(*s.hz_per_turn() == Catch::Approx(1.715f).margin(0.03f));
    CHECK(s.total_turns(BeltPath::PATH_B) == Catch::Approx(2.0f));
    CHECK(s.total_turns(BeltPath::PATH_A) == Catch::Approx(0.0f));
    REQUIRE(s.sweep_window().has_value());
    CHECK(s.sweep_window()->freq_start_hz == 109.0f);
    CHECK(s.sweep_window()->freq_end_hz == 135.0f);
    CHECK_FALSE(s.has_next_zone());
    const auto hint = s.power_hint();
    REQUIRE(hint.has_value());
    CHECK(hint->stronger == BeltPath::PATH_B);
    CHECK(hint->ratio == Catch::Approx(15.3f).margin(0.3f));
}

// Baseline pair and repeatability

TEST_CASE("repeatability: a pair round with no peak discards the pair", "[belt][tune]") {
    auto s = session_for(104.0f, 100.0f, BeltTensionerKind::SPRING);
    const auto w = *s.sweep_window();
    REQUIRE(s.add_round(triangle(104.0f, 1.0f, w), triangle(100.0f, 1.0f, w)).outcome ==
            BeltTuneOutcome::BASELINE);
    const auto flat = response_from(flat_curve());
    REQUIRE(s.add_round(flat, flat).outcome == BeltTuneOutcome::NO_PEAK);
    CHECK(s.stage() == BeltTuneStage::BASELINE);
    // A fresh pair: this round is its first, never judged against the reading
    // before the no-peak round (a 2.5 Hz gap move).
    CHECK(s.add_round(triangle(104.0f, 1.0f, w), triangle(102.5f, 1.0f, w)).outcome ==
          BeltTuneOutcome::BASELINE);
    CHECK(s.stage() == BeltTuneStage::BASELINE);
    CHECK(s.add_round(triangle(104.0f, 1.0f, w), triangle(102.5f, 1.0f, w)).outcome ==
          BeltTuneOutcome::BASELINE);
    CHECK(s.stage() == BeltTuneStage::TUNE);
}

namespace {

/// The Voron's 118.6-135 Hz zone, registered from the 10-15 captures by two
/// calibration turns of B.
BeltTuneSession voron_zone() {
    auto s = session_from(load_fixture_response("voron24_settled", 'A'),
                          load_fixture_response("voron24_settled", 'B'), BeltTensionerKind::SCREW,
                          5.0f, 135.0f);
    s.add_calibration_sweep(load_fixture_response("voron24_turn1", 'A'),
                            load_fixture_response("voron24_turn1", 'B'));
    REQUIRE(s.add_calibration_sweep(load_fixture_response("voron24_turn2", 'A'),
                                    load_fixture_response("voron24_turn2", 'B'))
                .registered);
    return s;
}

const BeltTuneRound& add_capture(BeltTuneSession& s, const std::string& name) {
    return s.add_round(load_fixture_response(name, 'A'), load_fixture_response(name, 'B'));
}

} // namespace

TEST_CASE("repeatability: the Voron's 10-15 narrow no-turn repeats are unrepeatable",
          "[belt][tune]") {
    for (const char* set : {"voron24_narrow_tuned", "voron24_narrow_nolaps"}) {
        INFO(set);
        auto s = voron_zone();
        const auto& first = add_capture(s, std::string(set) + "_r1");
        INFO("first gap " << first.gap_hz);
        REQUIRE(first.outcome == BeltTuneOutcome::BASELINE);
        const auto& second = add_capture(s, std::string(set) + "_r2");
        INFO("second gap " << second.gap_hz);
        CHECK(second.outcome == BeltTuneOutcome::UNREPEATABLE);
        CHECK(s.stage() == BeltTuneStage::UNREPEATABLE);
    }
}

TEST_CASE("no-turn rounds on real data: a repeat narrow sweep is never a turn verdict",
          "[belt][tune]") {
    // The 10-14 narrow captures over the 118.6-135 zone: gap (B - A) +0.05,
    // then -1.22 with nothing turned.
    auto s = voron_zone();
    CHECK(add_capture(s, "voron24_narrow_r1").outcome == BeltTuneOutcome::BASELINE);
    add_capture(s, "voron24_narrow_r1");
    REQUIRE(s.stage() == BeltTuneStage::TUNE);
    CHECK(s.gap_hz() == Catch::Approx(0.05f).margin(0.05f));
    const auto& r = add_capture(s, "voron24_narrow_r2");
    CHECK(r.no_turn);
    CHECK(r.gap_hz == Catch::Approx(-1.22f).margin(0.05f));
    // The Voron's 1.5 Hz bins put -1.22 within tolerance: never WRONG_WAY or OVERSHOT.
    CHECK(r.outcome == BeltTuneOutcome::MATCHED);
    CHECK(s.hz_per_turn() == Catch::Approx(1.715f).margin(0.03f));
}

// Range, zone bins, OUT_OF_WINDOW

TEST_CASE("zone bins only: margin spikes never move the gap; an edge spike moves the zone",
          "[belt][tune]") {
    const auto s = tuning(104.0f, 98.0f, 100.0f, BeltTensionerKind::UNKNOWN);
    const auto zone = s.zone()->window;
    const auto sw = *s.sweep_window();
    REQUIRE(sw.freq_start_hz < zone.freq_start_hz);
    REQUIRE(sw.freq_end_hz > zone.freq_end_hz);
    const auto spike = [](BeltCurve c, float hz, float value) {
        auto it = std::min_element(c.begin(), c.end(), [hz](const auto& l, const auto& r) {
            return std::abs(l.first - hz) < std::abs(r.first - hz);
        });
        it->second = value;
        return c;
    };
    const float big = 10.0f * 1e4f;
    const float below = (sw.freq_start_hz + zone.freq_start_hz) / 2.0f;
    const float above = (sw.freq_end_hz + zone.freq_end_hz) / 2.0f;

    auto clean = s;
    sweep_curves(clean, one_peak(104.0f), one_peak(101.0f));
    auto spiked = s;
    const auto& r = sweep_curves(spiked, spike(spike(one_peak(104.0f), below, big), above, big),
                                 spike(spike(one_peak(101.0f), below, big), above, big));
    CHECK(r.outcome == BeltTuneOutcome::CLOSER);
    CHECK(spiked.gap_hz() == clean.gap_hz());

    auto edge = s;
    CHECK(sweep_curves(edge, one_peak(104.0f),
                       spike(one_peak(101.0f), zone.freq_end_hz - kBinHz / 2.0f, big))
              .outcome == BeltTuneOutcome::OUT_OF_WINDOW);
}

// IMPLAUSIBLE

TEST_CASE("implausible: the bound is 6 Hz without a rate, per recorded turn", "[belt][tune]") {
    struct Row {
        const char* name;
        std::optional<float> swapped_turns; // swapped to A, and this many turns recorded
        float a_hz, b_hz;
        BeltTuneOutcome outcome;
    };
    const Row row = GENERATE(
        Row{"6.5 Hz is a fault", std::nullopt, 104, 106.5f, BeltTuneOutcome::IMPLAUSIBLE},
        Row{"exactly 6 Hz is a reading", std::nullopt, 104, 106, BeltTuneOutcome::OVERSHOT},
        Row{"5.5 Hz is a reading", std::nullopt, 104, 105.5f, BeltTuneOutcome::OVERSHOT},
        // A loosened past B: the gap moved -7 Hz.
        Row{"two turns allow 12 Hz", 2.0f, 97, 100, BeltTuneOutcome::OVERSHOT},
        Row{"one turn does not", 1.0f, 97, 100, BeltTuneOutcome::IMPLAUSIBLE});
    INFO(row.name);
    auto s =
        tuning_exact(104.0f, 98.0f, 100.0f,
                     row.swapped_turns ? BeltTensionerKind::SCREW : BeltTensionerKind::UNKNOWN);
    if (row.swapped_turns) {
        s.swap_adjusted_path();
        REQUIRE(s.gap_hz() == 4.0f);
        s.record_turns(*row.swapped_turns);
    }
    REQUIRE_FALSE(s.hz_per_turn().has_value());
    CHECK(sweep_exact(s, row.a_hz, row.b_hz).outcome == row.outcome);
}

// Turn sizes and the rate

TEST_CASE("tune advice: a swap clears the rate, and unknown and spring never carry turns",
          "[belt][tune]") {
    auto swapped = tuning(104.0f, 100.0f, 102.0f, BeltTensionerKind::SCREW);
    swapped.swap_adjusted_path();
    CHECK_FALSE(swapped.hz_per_turn().has_value());
    CHECK(swapped.advice().turns == std::optional<float>(belt_tune::kFirstTurn));
    // A turn that moved nothing doubles.
    swapped.record_turns(1.0f);
    REQUIRE(sweep(swapped, 104.0f, 102.0f).outcome == BeltTuneOutcome::NO_MOVEMENT);
    CHECK(swapped.advice().turns == std::optional<float>(2.0f));

    for (auto kind : {BeltTensionerKind::UNKNOWN, BeltTensionerKind::SPRING}) {
        CAPTURE(static_cast<int>(kind));
        auto s = session_for(104.0f, 98.0f, kind);
        if (kind == BeltTensionerKind::UNKNOWN) {
            REQUIRE(
                s.add_calibration_sweep(peak_response(104.0f), peak_response(100.0f)).registered);
        }
        baseline(s, 104.0f, 100.0f);
        CHECK_FALSE(s.advice().turns.has_value());
        s.record_turns(0.5f);
        const auto& r = sweep(s, 104.0f, 102.0f);
        CHECK_FALSE(r.turns_made.has_value());
        CHECK_FALSE(s.hz_per_turn().has_value());
        CHECK(s.total_turns(BeltPath::PATH_A) == Catch::Approx(0.0f));
        CHECK(s.total_turns(BeltPath::PATH_B) == Catch::Approx(0.0f));
        CHECK(s.advice().spring_reseat == (kind == BeltTensionerKind::SPRING));
    }
}

// Hints and zones

TEST_CASE("tune hints: unpaired zones and stalled rounds", "[belt][tune]") {
    // An unpaired tallest peak shows the mechanical causes at once.
    auto unpaired = session_for(112.0f, 100.0f, BeltTensionerKind::SCREW);
    REQUIRE(unpaired.candidates().front().zone.source == BeltZoneSource::TALLEST_UNPAIRED);
    CHECK(unpaired.show_mechanical_hint());

    struct Row {
        const char* name;
        BeltTensionerKind kind;
        bool record; // a turn recorded before every round
        std::vector<float> b_readings;
        bool hint; // after the last one; never before it
    };
    const std::vector<float> still(belt_tune::kStallRounds, 100.0f);
    const std::vector<float> wild(belt_tune::kStallRounds, 107.0f);
    const Row row = GENERATE_COPY(
        Row{"screw, eight turns moving nothing", BeltTensionerKind::SCREW, true, still, true},
        Row{"unknown, the same", BeltTensionerKind::UNKNOWN, true, still, true},
        Row{"no-turn rounds never stall", BeltTensionerKind::SCREW, false, still, false},
        Row{"implausible rounds never stall", BeltTensionerKind::UNKNOWN, false, wild, false},
        Row{"spring, two rounds without improvement",
            BeltTensionerKind::SPRING,
            false,
            {100.0f, 100.0f},
            true},
        Row{"spring, only the rounds that stop improving count",
            BeltTensionerKind::SPRING,
            false,
            {101.0f, 102.0f, 102.1f, 102.2f},
            true});
    INFO(row.name);
    const bool spring = row.kind == BeltTensionerKind::SPRING;
    auto s =
        spring ? session_for(104.0f, 100.0f, row.kind) : tuning(104.0f, 98.0f, 100.0f, row.kind);
    if (spring) {
        baseline(s, 104.0f, 100.0f);
    }
    for (const float b_hz : row.b_readings) {
        CHECK_FALSE(s.show_mechanical_hint());
        if (row.record) {
            s.record_turns(1.0f);
        }
        sweep(s, 104.0f, b_hz);
    }
    CHECK(s.show_mechanical_hint() == row.hint);
}

namespace {

/// Two zones where B is looser, 47/50 and 100/104; the calibration turn
/// moved B 2 Hz in each, the 100 Hz zone first.
BeltTuneSession two_zone_session(BeltTensionerKind kind) {
    const auto a = response_from(
        lorentzian_curve({{50.0f, 1e4f}, {104.0f, 1e4f}}, kLo, kHi, kBinHz, 0.01f, 1.0f));
    const auto b = [](float low, float high) {
        return response_from(
            lorentzian_curve({{low, 1e4f}, {high, 1e4f}}, kLo, kHi, kBinHz, 0.01f, 1.0f));
    };
    auto s = session_from(a, b(46.0f, 98.0f), kind);
    REQUIRE(s.add_calibration_sweep(a, b(48.0f, 101.0f)).registered);
    REQUIRE(s.zone()->ref_hz == Catch::Approx(104.0f).margin(0.5f));
    return s;
}

} // namespace

TEST_CASE("tune zones: a later zone starts from its own baseline", "[belt][tune]") {
    const auto a = lorentzian_curve({{50.0f, 1e4f}, {104.0f, 1e4f}}, kLo, kHi, kBinHz, 0.01f, 1.0f);
    const auto b = [](float low, float high) {
        return lorentzian_curve({{low, 1e4f}, {high, 1e4f}}, kLo, kHi, kBinHz, 0.01f, 1.0f);
    };
    auto s = two_zone_session(BeltTensionerKind::SCREW);
    sweep_curves(s, a, b(48.0f, 101.0f));
    sweep_curves(s, a, b(48.0f, 101.0f));
    s.record_turns(1.0f);
    REQUIRE(sweep_curves(s, a, b(49.0f, 103.5f)).outcome == BeltTuneOutcome::MATCHED);
    const auto rate = s.hz_per_turn();
    REQUIRE(rate.has_value());

    REQUIRE(s.next_zone());
    CHECK(s.adjusted_path() == BeltPath::PATH_B);
    CHECK(s.needs_baseline());
    CHECK(s.rounds().empty());
    CHECK_FALSE(s.zone_matched());
    CHECK(s.total_rounds() == 1);
    // The first zone's turn already moved B's 48 Hz mode to 49: a baseline,
    // not a move for the suggested turn.
    const auto& base = sweep_curves(s, a, b(49.0f, 103.5f));
    CHECK(base.outcome == BeltTuneOutcome::BASELINE);
    CHECK_FALSE(base.turns_made.has_value());
    sweep_curves(s, a, b(49.0f, 103.5f));
    CHECK_FALSE(s.needs_baseline());
    CHECK_FALSE(s.previous_gap_hz().has_value());
    CHECK(s.adjusted_hz() == Catch::Approx(49.0f).margin(0.5f));
    CHECK(s.hz_per_turn() == rate);
    CHECK(s.total_turns(BeltPath::PATH_B) == Catch::Approx(2.0f));
    CHECK_FALSE(s.has_next_zone());
}

// In-plane zone candidates, centroids, power and the sweep window

TEST_CASE("zone sweep window: whole Hz, inside the printer's range", "[belt][tune]") {
    struct Row {
        BeltSweepWindow zone;
        float band_min;
        float band_max;
        float start;
        float end;
    };
    const Row rows[] = {
        {{118.6f, 135.0f}, 5.0f, 135.0f, 109.0f, 135.0f},
        {{20.0f, 40.0f}, 5.0f, 135.0f, 10.0f, 60.0f},
        {{8.0f, 30.0f}, 5.0f, 135.0f, 5.0f, 50.0f},
        {{48.4f, 68.4f}, 5.0f, 133.33f, 39.0f, 88.0f},
        {{100.0f, 120.0f}, 5.0f, 133.33f, 90.0f, 133.0f},
        {{8.0f, 30.0f}, 5.5f, 135.0f, 6.0f, 50.0f},
    };
    for (const auto& row : rows) {
        INFO(row.zone.freq_start_hz << "-" << row.zone.freq_end_hz << " in " << row.band_min << "-"
                                    << row.band_max);
        const auto w = zone_sweep_window(row.zone, row.band_min, row.band_max);
        CHECK(w.freq_start_hz == row.start);
        CHECK(w.freq_end_hz == row.end);
        CHECK(w.freq_start_hz == std::floor(w.freq_start_hz));
        CHECK(w.freq_end_hz == std::floor(w.freq_end_hz));
        CHECK(w.freq_start_hz >= row.band_min);
        CHECK(w.freq_end_hz <= row.band_max);
    }
}
