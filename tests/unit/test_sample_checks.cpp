// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: it tests tests/test_helpers/sample_checks.h, which is test code,
// not shipped code.

// The sample checks of tests/test_helpers/sample_checks.h, held to what a
// Catch2 assertion promises: the expression runs once, a failing one reports the
// values that evaluation produced, with the sample named, and ends the case or
// lets it continue as its namesake does. A failure fails whatever case holds
// it, so the failing one runs in the hidden case below, in a fresh process whose
// output the case here reads.

#include "../test_helpers/sample_checks.h"

#include <cstdlib>

#include "../catch_amalgamated.hpp"

namespace {

/// Set only in the process the case below starts.
constexpr const char* kProbeEnv = "HELIX_SAMPLE_CHECK_PROBE";

} // namespace

TEST_CASE("sample check reporter probe: CHECK", "[.sample_check_probe]") {
    if (std::getenv(kProbeEnv) == nullptr) {
        SKIP("runs only in the process its [test_helpers] case starts");
    }
    helix::test::SampleChecks samples;
    int evaluations = 0;
    // Fails, passes, fails.
    for (int i = 0; i < 3; i++) {
        SAMPLE_CHECK(samples, ++evaluations == 2, i * 11);
    }
    samples.done(3);
    FAIL("WENT ON past " << evaluations << " evaluations");
}
