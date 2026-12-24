// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "view_gestures.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using Catch::Approx;
using Kind = TwoFingerSample::Kind;
using Phase = TwoFingerSample::Phase;

namespace {
TwoFingerSample sample(Kind kind, Phase phase, float dx, float dy, float scale, int sx = 100,
                       int sy = 100) {
    return TwoFingerSample{kind, phase, dx, dy, scale, sx, sy};
}
} // namespace

TEST_CASE("two_finger_step: ONGOING discards stale totals from a gesture that never ended",
          "[gesture]") {
    TwoFingerState st;
    two_finger_step(sample(Kind::Pan, Phase::Recognized, 80, 0, 1.0f), st);
    two_finger_step(sample(Kind::Pinch, Phase::Ongoing, 0, 0, 1.0f), st);
    auto s = two_finger_step(sample(Kind::Pinch, Phase::Recognized, 10, 0, 1.2f), st);
    CHECK(s.pan_dx == Approx(10.0f));
    CHECK(s.zoom == Approx(1.2f));
}
