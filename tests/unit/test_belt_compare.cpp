// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_tension_types.h"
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
