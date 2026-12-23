// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_shaper_response.cpp
 * @brief Pure-math tests for the ported Klipper input shaper transfer functions
 *
 * The ei case is pinned against FIRMWARE OUTPUT, not against our own formula:
 * the (freq, attenuation) pairs below are read from the ei(29.0) column of a
 * real K1C SHAPER_CALIBRATE AXIS=x CSV (calibration_data_x_20260819_164514.csv,
 * captured 2026-08-19), the column the firmware itself fitted and wrote. If our
 * port drifts from klippy's math, this file goes red.
 */

#include "../../include/shaper_response.h"

#include <cmath>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

namespace {

/// One (frequency, firmware-fitted attenuation) pair from the K1C CSV
struct EiFixturePoint {
    double freq;
    double attenuation;
};

/// The ei(29.0) column of the K1C run: DC passes unchanged, the notch bottoms
/// out near 29 Hz, and the EI side lobes rise again past 2x the shaper freq.
const EiFixturePoint kK1cEi29[] = {
    {0.0, 1.000},  {1.5, 0.978},  {18.5, 0.220},  {26.2, 0.026},  {29.3, 0.039},
    {37.0, 0.099}, {55.4, 0.611}, {110.9, 0.403}, {147.8, 0.149}, {184.8, 0.235},
};

} // namespace

TEST_CASE("ei transfer curve matches K1C firmware output", "[shaper_response][calibration]") {
    std::vector<double> freqs;
    for (const auto& p : kK1cEi29) {
        freqs.push_back(p.freq);
    }

    const auto curve = shaper_transfer_curve("ei", 29.0, kShaperDefaultDampingRatio, freqs);

    REQUIRE(curve.size() == freqs.size());
    for (size_t i = 0; i < freqs.size(); i++) {
        INFO("freq " << freqs[i] << " Hz: computed " << curve[i] << ", firmware wrote "
                     << kK1cEi29[i].attenuation);
        CHECK(std::abs(curve[i] - kK1cEi29[i].attenuation) < 0.01);
    }
}

TEST_CASE("unknown shaper types degrade to an empty curve", "[shaper_response][calibration]") {
    const std::vector<double> freqs = {0.0, 10.0, 50.0, 100.0};

    // Kalico smooth shapers and vendor-fork names have no ported taps; callers
    // must get an empty curve, never a crash or a fabricated line.
    CHECK(shaper_transfer_curve("smooth_ei", 50.0, kShaperDefaultDampingRatio, freqs).empty());
    CHECK(shaper_transfer_curve("creality_x", 50.0, kShaperDefaultDampingRatio, freqs).empty());
    CHECK(shaper_transfer_curve("", 50.0, kShaperDefaultDampingRatio, freqs).empty());
}
