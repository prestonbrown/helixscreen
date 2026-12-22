// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_dsp_probe.h"
#include "platform_info.h"

#include "../catch_amalgamated.hpp"

using helix::calibration::dsp_ms_is_capable;
using helix::calibration::kMaxReadMs;

TEST_CASE("dsp_ms_is_capable brackets the threshold", "[belt][dsp_probe]") {
    CHECK(dsp_ms_is_capable(1.0));
    CHECK(dsp_ms_is_capable(kMaxReadMs - 0.001));
    CHECK_FALSE(dsp_ms_is_capable(kMaxReadMs + 0.001));
    CHECK_FALSE(dsp_ms_is_capable(10000.0));
}

TEST_CASE("dsp_ms_is_capable rejects a nonsense measurement", "[belt][dsp_probe]") {
    // A zero or negative elapsed time means the clock or the timing code is
    // broken. Reading that as "infinitely fast hardware" would enable the
    // feature on exactly the machines whose timing cannot be trusted.
    CHECK_FALSE(dsp_ms_is_capable(0.0));
    CHECK_FALSE(dsp_ms_is_capable(-1.0));
}
