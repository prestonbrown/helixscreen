// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_tension_types.h"
#include "belt_test_curves.h"
#include "shaper_csv_parser.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

namespace {

/// Resolve tests/fixtures/ from __FILE__ so the test does not depend on cwd.
std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/";
    }
    return "tests/fixtures/";
}

/// Real captures, one file per diagonal, named by axis: Path A is 1,-1 and
/// Path B is 1,1. Klipper writes bins every ~1.5 Hz well past the sweep
/// ceiling, and the two files' %.1f bins sit slightly off each other's grid:
/// the shape the band limit and interpolation exist for.
BeltCurve load_fixture(const std::string& name) {
    const std::string path = fixture_dir() + "belt_sweeps/" + name;
    auto data = parse_resonance_csv(path);
    INFO("fixture missing or unparsable: " << path);
    REQUIRE(data.error == ResonanceCsvError::NONE);
    REQUIRE_FALSE(data.curve.empty());
    return data.curve;
}

/// Compare a printer's captured pair over its own sweep band.
BeltComparison compare_fixture(const std::string& printer, float lo, float hi) {
    return compare_belt_paths(load_fixture(printer + "_axis_1_-1.csv"),
                              load_fixture(printer + "_axis_1_1.csv"), lo, hi);
}

/// One Lorentzian peak on a noise floor, 5-135 Hz at Klipper's 3200/4096 Hz spacing.
BeltCurve curve_with_peak(float peak_hz, float height = 1e4f, float floor = 50.0f) {
    return test::lorentzian_curve({{peak_hz, height}}, 5.0f, 135.0f, 3200.0f / 4096.0f, floor);
}

BeltPeak peak(float hz, float amp) {
    return BeltPeak{hz, amp};
}

} // namespace

// Expected values below were computed independently from the CSVs with numpy (np.interp
// onto the 1,-1 grid, np.corrcoef), each over the printer's own [resonance_tester] band.
TEST_CASE("real captures: similarity, verdict and main pair", "[belt][compare][1737]") {
    using Verdict = BeltVerdict;
    struct Row {
        const char* fixture;
        float lo, hi, similarity;
        std::optional<Verdict> verdict;
        float pair_a, pair_b; // 0: not pinned
    };
    const Row rows[] = {
        // Uneven belts: the gantry is due for re-racking.
        {"voron24_kalico", 5, 135, 48.3f, Verdict::ADJUST, 36.3f, 34.8f},
        {"k1c", 5, 133.333f, 98.9f, Verdict::MATCHED, 58.7f, 58.6f},
        {"ad5m", 5, 100, 97.4f, Verdict::MATCHED, 46.9f, 46.9f},
        {"k2plus", 20, 120, 92.2f, Verdict::MATCHED, 0, 0},
        {"ad5x", 20, 80, 99.5f, Verdict::MATCHED, 54.2f, 54.2f},
        {"u1", 5, 100, 81.7f, Verdict::CLOSE, 49.9f, 46.8f},
        // Later full sweeps of the Voron above. None reads Good (#1737), and 72.9 sits
        // 0.2 under the Fair line, so only the scores are pinned.
        {"voron24_settled", 5, 135, 35.0f, std::nullopt, 0, 0},
        {"voron24_settled_repeat", 5, 135, 24.6f, std::nullopt, 0, 0},
        {"voron24_turn1", 5, 135, 72.9f, std::nullopt, 0, 0},
        {"voron24_turn2", 5, 135, 56.8f, std::nullopt, 0, 0},
    };
    for (const Row& row : rows) {
        INFO(row.fixture);
        const auto cmp = compare_fixture(row.fixture, row.lo, row.hi);
        REQUIRE(cmp.valid);
        CHECK(cmp.similarity_percent == Catch::Approx(row.similarity).margin(1.0f));
        if (row.verdict) {
            CHECK(cmp.verdict == *row.verdict);
        }
        if (row.pair_a > 0) {
            REQUIRE_FALSE(cmp.peaks.pairs.empty());
            CHECK(cmp.peaks.pairs.front().a.freq_hz == Catch::Approx(row.pair_a).margin(0.1f));
            CHECK(cmp.peaks.pairs.front().b.freq_hz == Catch::Approx(row.pair_b).margin(0.1f));
        }
    }
}

// pair_belt_peaks()

TEST_CASE("a peak 11 Hz from its nearest partner stays unpaired", "[belt][compare][pair]") {
    const auto r = pair_belt_peaks({peak(50.0f, 1.0f)}, {peak(61.0f, 1.0f)});
    CHECK(r.pairs.empty());
    REQUIRE(r.unpaired_a.size() == 1);
    REQUIRE(r.unpaired_b.size() == 1);
    CHECK(r.unpaired_a[0].freq_hz == Catch::Approx(50.0f));
    CHECK(r.unpaired_b[0].freq_hz == Catch::Approx(61.0f));
    CHECK(r.threshold_hz == Catch::Approx(belt_verdict::kPairMaxHz).margin(1e-4f));
}

TEST_CASE("greedy pairing takes the globally closest pair first", "[belt][compare][pair]") {
    // Both a=10 (7 Hz) and a=15 (2 Hz) are within the threshold of b=17;
    // pairing in list order would take a=10 and strand a=15.
    const auto r = pair_belt_peaks({peak(10.0f, 1.0f), peak(15.0f, 1.0f)}, {peak(17.0f, 1.0f)});
    REQUIRE(r.pairs.size() == 1);
    CHECK(r.pairs[0].a.freq_hz == Catch::Approx(15.0f));
    CHECK(r.pairs[0].b.freq_hz == Catch::Approx(17.0f));
    REQUIRE(r.unpaired_a.size() == 1);
    CHECK(r.unpaired_a[0].freq_hz == Catch::Approx(10.0f));
}

TEST_CASE("threshold is median + 1.5 * IQR when under the cap", "[belt][compare][pair]") {
    // All |fa - fb|: 0.4, 0.4, 0.6, 0.6, 1.6, 1.6 (sorted). Linear-interpolation
    // percentiles between closest ranks (numpy's default): p25 = 0.45,
    // median = 0.6, p75 = 1.35 -> threshold = 0.6 + 1.5 * 0.9 = 1.95.
    // The cap does not bind.
    const std::vector<BeltPeak> a{peak(10.0f, 1.0f), peak(11.0f, 1.0f), peak(12.0f, 1.0f)};
    const std::vector<BeltPeak> b{peak(10.4f, 1.0f), peak(11.6f, 1.0f)};
    const auto r = pair_belt_peaks(a, b);

    CHECK(r.threshold_hz == Catch::Approx(1.95f).margin(0.005f));
    REQUIRE(r.pairs.size() == 2);
    // Both 0.4 Hz distances tie; lower a index wins first.
    CHECK(r.pairs[0].a.freq_hz == Catch::Approx(10.0f));
    CHECK(r.pairs[0].b.freq_hz == Catch::Approx(10.4f));
    CHECK(r.pairs[1].a.freq_hz == Catch::Approx(12.0f));
    CHECK(r.pairs[1].b.freq_hz == Catch::Approx(11.6f));
    REQUIRE(r.unpaired_a.size() == 1);
    CHECK(r.unpaired_a[0].freq_hz == Catch::Approx(11.0f));
}

// detect_belt_peaks()

TEST_CASE("peaks are local maxima above a fraction of the band maximum", "[belt][compare]") {
    // 40 Hz is a local maximum (0.4 > 0.3, 0.4 >= 0.1) but sits below
    // 0.10 * 5.0, so only the 20 Hz peak survives.
    BeltCurve c{{10.0f, 0.2f}, {20.0f, 5.0f}, {30.0f, 0.3f},
                {40.0f, 0.4f}, {50.0f, 0.1f}, {60.0f, 0.2f}};
    const auto peaks = detect_belt_peaks(c, 10.0f, 60.0f);
    REQUIRE(peaks.size() == 1);
    CHECK(peaks[0].freq_hz == Catch::Approx(20.0f));
    CHECK(peaks[0].amplitude == Catch::Approx(5.0f));
}

// band_similarity()

TEST_CASE("anti-correlated curves clamp to zero", "[belt][compare][similarity]") {
    BeltCurve a, b;
    for (int i = 0; i <= 10; ++i) {
        const float f = 10.0f + 10.0f * i;
        a.emplace_back(f, static_cast<float>(i));
        b.emplace_back(f, 10.0f - static_cast<float>(i));
    }
    CHECK(band_similarity(a, b, 10.0f, 110.0f) == Catch::Approx(0.0f).margin(0.01f));
}

// verdict_for_similarity()

TEST_CASE("verdict tier boundaries on similarity", "[belt][compare][verdict]") {
    CHECK(verdict_for_similarity(90.0f) == BeltVerdict::MATCHED);
    CHECK(verdict_for_similarity(100.0f) == BeltVerdict::MATCHED);
    CHECK(verdict_for_similarity(89.99f) == BeltVerdict::CLOSE);
    CHECK(verdict_for_similarity(75.0f) == BeltVerdict::CLOSE);
    CHECK(verdict_for_similarity(74.99f) == BeltVerdict::ADJUST);
    CHECK(verdict_for_similarity(0.0f) == BeltVerdict::ADJUST);
}

TEST_CASE("too few points yield no peaks, no score, no pairs and no verdict", "[belt][compare]") {
    const BeltCurve two{{10.0f, 1.0f}, {20.0f, 5.0f}};
    const BeltCurve flat{{10.0f, 4.0f}, {20.0f, 4.0f}, {30.0f, 4.0f}};
    const BeltCurve varied{{10.0f, 4.0f}, {20.0f, 9.0f}, {30.0f, 1.0f}};
    CHECK(detect_belt_peaks(varied, 10.0f, 20.0f).empty()); // two bins in band
    CHECK(detect_belt_peaks({}, 5.0f, 135.0f).empty());
    CHECK(band_similarity(two, varied, 10.0f, 20.0f) == Catch::Approx(0.0f).margin(1e-6f));
    CHECK(band_similarity(varied, two, 10.0f, 20.0f) == Catch::Approx(0.0f).margin(1e-6f));
    CHECK(band_similarity(flat, varied, 10.0f, 30.0f) == Catch::Approx(0.0f).margin(1e-6f));

    const auto none = pair_belt_peaks({}, {peak(10.0f, 1.0f)});
    CHECK(none.pairs.empty());
    CHECK(none.unpaired_a.empty());
    CHECK(none.unpaired_b.size() == 1);
    CHECK(none.threshold_hz == Catch::Approx(belt_verdict::kPairMaxHz).margin(1e-4f));

    BeltCurve low;
    for (float f = 5.0f; f < 6.5f; f += 0.78125f)
        low.emplace_back(f, 1000.0f);
    REQUIRE(low.size() < 3);
    const auto r = compare_belt_paths(low, curve_with_peak(100.0f), 5.0f, 135.0f);
    CHECK_FALSE(r.valid);
    CHECK(r.verdict == BeltVerdict::ADJUST);
    CHECK_FALSE(compare_belt_paths({}, {}, 5.0f, 135.0f).valid);
}
