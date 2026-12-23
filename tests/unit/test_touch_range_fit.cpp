// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC
//
// Solving the evdev stage from a three-point calibration
// (prestonbrown/helixscreen#1259, #1276).
//
// The touch pipeline has two stages before LVGL sees a coordinate:
//
//   kernel raw -> lv_evdev [swap, scale by the DECLARED ABS range, CLAMP to the
//                display] -> helix::calibrated_read_cb [affine a..f, clamp]
//
// The clamp in the first stage is what makes a wrong declared range unfixable
// from the second: coordinates arrive compressed AND flattened at the edges, and
// an affine cannot un-flatten them. compute_range_fit() therefore solves the
// first stage directly, and hands back whatever rotation or shear an axis-aligned
// range cannot express as a residual affine for the second stage to carry.
//
// Every test here models the real evdev arithmetic (integer, clamped) rather than
// asserting only on the recovered numbers, because reproducing the targets
// through the actual pipeline shape is the property that matters.

#include "config.h"
#include "lvgl_test_fixture.h"
#include "touch_calibration.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_session.h"
#include "touch_calibration_wrapper.h"

#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {} // namespace

// Rotation and shear: what the axis-aligned range cannot carry

namespace {} // namespace

// Panel plumbing: the raw reading has to survive the capture path
//
// Modelled on the #1276 shape: the driver declares 0..4095 on both axes, the
// glass only emits 900..3200 / 700..3800, so what the panel captures (affine
// disabled, but the evdev stage still running) is the compressed coordinate,
// while the digitizer reading behind it is the honest one.

namespace {} // namespace

// Committing: exactly one of the two shapes, never both

namespace {

struct RangeFakeSink : ICalibrationSink {
    TouchCalibration stored{};
    bool range_known = true; ///< the device reports the range it runs now
    TouchRangeSource live_source = TouchRangeSource::Declared;
    int live_capture_rotation = -1;
    bool range_accepted = true;
    bool range_called = false;
    bool cleared = false;
    int applied_count = 0;
    bool last_swap = false;
    int last_min_x = 0, last_max_x = 0, last_min_y = 0, last_max_y = 0;

    TouchCalibration current_calibration() const override {
        return stored;
    }
    bool apply_calibration(const TouchCalibration& cal) override {
        if (!cal.valid) {
            return false;
        }
        stored = cal;
        applied_count++;
        return true;
    }
    void disable_affine() override {}
    void enable_affine() override {}
    void clear_calibration() override {
        stored = TouchCalibration{};
        cleared = true;
    }
    LiveTouchRange current_touch_range() const override {
        LiveTouchRange live;
        live.range.valid = range_known;
        live.range.max_x = 479;
        live.range.max_y = 799;
        live.range.capture_rotation = live_capture_rotation;
        live.source = live_source;
        return live;
    }
    bool apply_touch_range(bool swap, int min_x, int min_y, int max_x, int max_y,
                           TouchRangeSource) override {
        range_called = true;
        last_swap = swap;
        last_min_x = min_x;
        last_min_y = min_y;
        last_max_x = max_x;
        last_max_y = max_y;
        return range_accepted;
    }
};

TouchCalibration some_affine() {
    TouchCalibration c{};
    c.valid = true;
    c.a = 1.7f;
    c.b = 0.0f;
    c.c = -3.0f;
    c.d = 0.0f;
    c.e = 1.6f;
    c.f = -2.0f;
    return c;
}

/// Leave the shared Config singleton the way a fresh one looks for these keys.
void reset_stored_calibration_keys() {
    Config* cfg = Config::get_instance();
    cfg->set<bool>("/input/calibration/valid", false);
    cfg->set<bool>("/input/touch_range/valid", false);
    cfg->get_json("/input/touch_range").erase("rotation");
    cfg->get_json("/input/calibration").erase("scale");
}

} // namespace

TEST_CASE("commit_calibration_result: a solved range is stamped with the solve's rotation",
          "[touch][touch-calibration][range-fit][commit][rotated-stored-range]") {
    RangeFakeSink sink;
    TouchCalibration cal = some_affine();
    cal.capture_rotation = 0;
    TouchRangeFit fit{};
    fit.valid = true;
    fit.max_x = 479;
    fit.max_y = 799;

    CHECK(commit_calibration_result(&sink, cal, fit));
    CHECK(Config::get_instance()->get<int>("/input/touch_range/rotation", -1) == 0);

    reset_stored_calibration_keys();
}

TEST_CASE("commit_calibration_result: no fit keeps a live stored range and its stamp",
          "[touch][touch-calibration][range-fit][commit][rotated-stored-range]") {
    // An affine-only recalibration on a rotated display is solved on top of the
    // stored range that is live there; dropping it would leave the next boot
    // running that affine over the declared range instead.
    Config* cfg = Config::get_instance();
    RangeFakeSink sink;
    sink.live_source = TouchRangeSource::Stored;
    sink.live_capture_rotation = 0;
    TouchCalibration cal = some_affine();
    cal.capture_rotation = 90;
    TouchRangeFit fit{}; // valid == false

    CHECK(commit_calibration_result(&sink, cal, fit));
    CHECK_FALSE(sink.range_called);

    CHECK(cfg->get<bool>("/input/touch_range/valid", false));
    CHECK(cfg->get<int>("/input/touch_range/max_x", 0) == 479);
    CHECK(cfg->get<int>("/input/touch_range/max_y", 0) == 799);
    CHECK(cfg->get<int>("/input/touch_range/rotation", -1) == 0);
    CHECK(cfg->get<int>("/input/calibration/rotation", -1) == 90);
    const TouchRangeSettings reloaded = load_touch_range();
    CHECK(resolve_touch_range_source(false, reloaded, 90) == TouchRangeSource::Stored);

    SECTION("a declared live range is still cleared") {
        sink.live_source = TouchRangeSource::Declared;
        CHECK(commit_calibration_result(&sink, cal, fit));
        CHECK_FALSE(cfg->get<bool>("/input/touch_range/valid", true));
    }

    reset_stored_calibration_keys();
    cfg->get_json("/input/calibration").erase("rotation");
}
