// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_z_offset_tape.cpp
 * @brief The Z offset step's tape: step sizes, the drag-point estimate and the guide line.
 */

#include "src/ui/calibration/z_offset_tape.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ztape;

TEST_CASE("z offset tape: step indices map to the four sizes", "[zoffset][tape]") {
    CHECK(step_microns(0) == 10);
    CHECK(step_microns(3) == 1000);
    CHECK(step_microns(kDefaultStepIndex) == 100);
    CHECK(step_microns(7) == 100);
    CHECK(step_microns(-1) == 100);
}

TEST_CASE("z offset tape: the drag point comes from the start and the saved offset",
          "[zoffset][tape]") {
    // PROBE_CALIBRATE starts 5 mm over the trigger point.
    CHECK(expected_drag_microns(EstimateSource::ProbeCalibrate, 6200, 1200) == 0);
    CHECK(expected_drag_microns(EstimateSource::ProbeCalibrate, 5000, -1850) == 1850);
    CHECK(expected_drag_microns(EstimateSource::ProbeCalibrate, std::nullopt, 1200) == kNoEstimate);
    CHECK(expected_drag_microns(EstimateSource::Endstop, 3000, 1200) == 0);
    CHECK(expected_drag_microns(EstimateSource::None, 5000, 1200) == kNoEstimate);

    CHECK(estimate_source_for("PROBE_CALIBRATE") == EstimateSource::ProbeCalibrate);
    CHECK(estimate_source_for("Z_ENDSTOP_CALIBRATE") == EstimateSource::Endstop);
    CHECK(estimate_source_for("BEACON_CALIBRATE") == EstimateSource::None);
}

TEST_CASE("z offset tape: the guide reads against the estimate, or from the start",
          "[zoffset][tape]") {
    struct Row {
        int z, estimate;
        bool compact;
        const char* text;
        GuideTone tone;
    };
    const Row rows[] = {
        {1000, 235, false, "about 0.765 mm above where the paper dragged last time",
         GuideTone::Above},
        {1000, 235, true, "0.765 mm above last time", GuideTone::Above},
        {200, 235, false, "about 0.035 mm below where the paper dragged last time",
         GuideTone::Past},
        {235, 235, false, "right where the paper dragged last time", GuideTone::Above},
        {4700, kNoEstimate, false, "down 0.300 mm from start", GuideTone::Neutral},
        {5100, kNoEstimate, true, "up 0.100 from start", GuideTone::Neutral},
        {5000, kNoEstimate, false, "start position", GuideTone::Neutral},
    };
    for (const auto& row : rows) {
        CAPTURE(row.z, row.estimate, row.compact);
        const auto g = guide(row.z, row.estimate, 5000, row.compact);
        CHECK(g.text == row.text);
        CHECK(g.tone == row.tone);
    }
}

TEST_CASE("z offset tape: a nozzle beside the range pill shrinks to clear its left edge",
          "[zoffset][tape]") {
    // Center on column 100: the block reaches 42 * pct / 100 to the right.
    const int pct = nozzle_pct_left_of(100, 100, 130);
    CHECK(pct == 71);
    CHECK(100 + kNozzleHalfWidth * pct / 100 <= 130);
    // Already clear: unchanged. No room at all: a fifth of the size remains.
    CHECK(nozzle_pct_left_of(100, 100, 160) == 100);
    CHECK(nozzle_pct_left_of(100, 100, 90) == 20);
}
