// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "touch_calibration_session.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using namespace helix;

namespace {

// Records the sequence of operations the session drives, and models the
// device's stored calibration + affine-enabled state the way the real backend
// does (disable_affine() leaves the stored calibration intact; enable_affine()
// re-activates it).
struct FakeSink : ICalibrationSink {
    TouchCalibration stored{};
    bool affine_enabled = true;
    std::vector<std::string> ops;

    static TouchCalibration make(float a, bool valid = true) {
        TouchCalibration c{};
        c.a = a;
        c.e = a;
        c.valid = valid;
        return c;
    }

    TouchCalibration current_calibration() const override {
        return stored;
    }
    bool apply_calibration(const TouchCalibration& cal) override {
        if (!cal.valid) {
            ops.push_back("apply:rejected");
            return false;
        }
        stored = cal;
        affine_enabled = true;
        ops.push_back("apply");
        return true;
    }
    void disable_affine() override {
        affine_enabled = false;
        ops.push_back("disable");
    }
    void enable_affine() override {
        affine_enabled = true;
        ops.push_back("enable");
    }
    void clear_calibration() override {
        stored = TouchCalibration{};
        ops.push_back("clear");
    }

    /// What calibrated_read_cb would actually apply to an incoming touch: the
    /// stored matrix while the affine is enabled, nothing while it is disabled.
    TouchCalibration live() const {
        TouchCalibration l = stored;
        if (!affine_enabled) {
            l.valid = false;
        }
        return l;
    }
};

} // namespace

TEST_CASE("TouchCalibrationSession: aborting an uncalibrated device does not leave the "
          "candidate matrix live",
          "[touch-calibration][session][943]") {
    // Never-calibrated device: nothing is stored on entry. VERIFY installs the
    // freshly captured matrix on the device so the user can test it, so an abort
    // DOES have something to undo even though there is no backup to re-apply.
    // Leaving it in place would reproduce the original #943 symptom through a
    // different door: a recalibration the user abandoned still changes touch for
    // the rest of the session.
    FakeSink sink;
    sink.stored = FakeSink::make(1.0f, /*valid=*/false);

    TouchCalibrationSession session;
    session.begin_capture(sink);

    const TouchCalibration candidate = FakeSink::make(1.67f);
    REQUIRE(sink.apply_calibration(candidate));
    REQUIRE(sink.stored.a == Approx(candidate.a));

    // Timeout budget spent / held to cancel / navigated away.
    session.restore(sink);

    INFO("stored a=" << sink.stored.a << " valid=" << sink.stored.valid
                     << " affine_enabled=" << sink.affine_enabled);
    REQUIRE(sink.affine_enabled == true); // #943 invariant: touch stays usable
    REQUIRE(sink.live().valid == false);  // ...and uncalibrated, as it started
    REQUIRE(sink.stored.valid == false);  // the candidate is gone, not hidden
}
