// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_dsp_probe.h"
#include "platform_info.h"

#include "../catch_amalgamated.hpp"

using helix::calibration::cached_dsp_probe;
using helix::calibration::dsp_ms_is_capable;
using helix::calibration::kMaxReadMs;
using helix::calibration::probe_dsp_throughput;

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

TEST_CASE("probe measures a positive elapsed time", "[belt][dsp_probe]") {
    const auto r = probe_dsp_throughput();
    CHECK(r.read_ms > 0.0);
    CHECK(r.capable == dsp_ms_is_capable(r.read_ms));
}

TEST_CASE("the printer's own board clears the DSP budget", "[belt][dsp_probe]") {
    // kMaxReadMs is a budget for the board the pluck path actually runs on, so
    // this measurement only means something when the binary is running there.
    // Off the printer it times the host instead: a dev laptop or CI runner
    // answers a different question, and answers it wrong the moment anything
    // else on the box is compiling.
    if (!helix::is_printer_embedded()) {
        SKIP("Not running on the printer: this would measure the host, not the "
             "board kMaxReadMs is a budget for.");
    }

    const auto r = probe_dsp_throughput();
    INFO("measured read_ms = " << r.read_ms << ", threshold = " << kMaxReadMs);
    CHECK(r.capable);
}

TEST_CASE("cached probe returns a stable result", "[belt][dsp_probe]") {
    const auto& a = cached_dsp_probe();
    const auto& b = cached_dsp_probe();
    CHECK(&a == &b);
    CHECK(a.read_ms == b.read_ms);
}
