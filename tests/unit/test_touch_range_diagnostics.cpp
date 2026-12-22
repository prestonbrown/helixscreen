// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC
//
// Making a lying touch digitizer diagnosable from a debug bundle alone
// (prestonbrown/helixscreen#1259, #1276).
//
// The FLSUN T1 Pro's tlsc6x panel declares ABS X 0..480 / Y 0..272 and then emits
// 16..243 on X and 13..470 on Y: transposed, and half of Y outside anything the
// declaration allows for. lv_evdev scales against the declaration and then CLAMPS
// to the display, so by the time a coordinate reaches our affine the evidence is
// gone. The only place the truth is still visible is the pre-scale reading behind
// each event, which calibrated_read_cb already fetches.
//
// Two signals come out of that, and they are NOT the same kind of claim:
//
//   out-of-range  a reading fell outside the configured [min,max]. One sample
//                 proves the declaration wrong. No threshold, no sample floor.
//                 This is what fires telemetry.
//   compressed    the observed span is much narrower than the configured span.
//                 A user who never touched the edges produces exactly this on a
//                 perfectly healthy panel, so it is reported and never judged.
//
// The tests below exist mostly to keep those two apart.

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "config.h"
#include "system/debug_bundle_collector.h"
#include "touch_calibration.h"
#include "touch_calibration_wrapper.h"

#include <initializer_list>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using Catch::Approx;
using json = nlohmann::json;
using namespace helix;

namespace {

/// A pipeline programmed with a plain, non-inverted, non-swapped range.
TouchPipelineInfo make_pipeline(int min_x, int max_x, int min_y, int max_y,
                                bool swap_axes = false) {
    TouchPipelineInfo p;
    p.known = true;
    p.device_name = "tlsc6x_touch";
    p.device_path = "/dev/input/event2";
    p.driver = "evdev";
    p.declared_valid = true;
    p.declared_min_x = min_x;
    p.declared_max_x = max_x;
    p.declared_min_y = min_y;
    p.declared_max_y = max_y;
    p.source = TouchRangeSource::Declared;
    p.configured_valid = true;
    p.swap_axes = swap_axes;
    p.min_x = min_x;
    p.max_x = max_x;
    p.min_y = min_y;
    p.max_y = max_y;
    return p;
}

/// The transposed-range guess as fbdev programs it: the display's own size,
/// with the declaration kept beside it.
TouchPipelineInfo make_display_size_pipeline(int declared_max_x, int declared_max_y, int width,
                                             int height) {
    TouchPipelineInfo p = make_pipeline(0, declared_max_x, 0, declared_max_y);
    p.source = TouchRangeSource::DisplaySize;
    p.max_x = width;
    p.max_y = height;
    return p;
}

/// A three-point calibration's range, programmed over the kernel declaration.
TouchPipelineInfo make_stored_pipeline(int declared_max_x, int declared_max_y, int min_x, int max_x,
                                       int min_y, int max_y, bool swap_axes = false) {
    TouchPipelineInfo p = make_pipeline(0, declared_max_x, 0, declared_max_y);
    p.source = TouchRangeSource::Stored;
    p.swap_axes = swap_axes;
    p.min_x = min_x;
    p.max_x = max_x;
    p.min_y = min_y;
    p.max_y = max_y;
    return p;
}

TouchObservedExtremes observe_all(std::initializer_list<Point> samples) {
    TouchObservedExtremes obs;
    for (const Point& p : samples) {
        obs.observe(p.x, p.y);
    }
    return obs;
}

} // namespace

// The out-of-range predicate: unambiguous, no threshold, no sample floor

TEST_CASE("touch_range_violation flags only a reading the range cannot produce",
          "[touch][touch-diagnostics][stored-range][transposed-guess]") {
    const TouchPipelineInfo plain = make_pipeline(0, 480, 0, 272);
    // min > max is how a panel wired upside down calibrates.
    const TouchPipelineInfo inverted = make_pipeline(3200, 900, 3100, 800);
    // lv_evdev swaps first and scales second, so configured X judges raw Y.
    const TouchPipelineInfo swapped = make_pipeline(0, 300, 0, 4000, /*swap_axes=*/true);
    // AD5X TSC2007: declared 0..800 x 0..480, calibrated to 53..732 x 73..390.
    const TouchPipelineInfo ad5x = make_stored_pipeline(800, 480, 53, 732, 73, 390);
    // Declared raw X 0..4000, raw Y 0..300, and swapped.
    const TouchPipelineInfo stored_swap = make_stored_pipeline(4000, 300, 20, 280, 100, 3900, true);

    TouchPipelineInfo unrecorded = plain;
    unrecorded.configured_valid = false;
    TouchPipelineInfo stored_undeclared = ad5x;
    stored_undeclared.declared_valid = false;
    TouchPipelineInfo guess_undeclared = make_display_size_pipeline(4095, 4095, 800, 480);
    guess_undeclared.declared_valid = false;
    guess_undeclared.declared_max_x = guess_undeclared.declared_max_y = 0;
    TouchPipelineInfo declared_undeclared = make_pipeline(0, 800, 0, 480);
    declared_undeclared.declared_valid = false;

    struct Row {
        const char* name;
        TouchPipelineInfo range;
        std::vector<Point> samples;
        bool x;
        bool y;
    };
    const Row rows[] = {
        {"inside", plain, {{5, 5}, {240, 136}, {470, 260}}, false, false},
        {"on both bounds", plain, {{0, 0}, {480, 272}}, false, false},
        {"past the maximum", plain, {{240, 136}, {481, 136}}, true, false},
        {"below the minimum", plain, {{240, 136}, {240, -1}}, false, true},
        {"a non-zero minimum is a floor",
         make_pipeline(100, 3900, 200, 3800),
         {{99, 1000}},
         true,
         false},
        {"inside an inverted span",
         inverted,
         {{900, 800}, {2000, 2000}, {3200, 3100}},
         false,
         false},
        {"outside an inverted span", inverted, {{899, 2000}, {2000, 3101}}, true, true},
        // #1259: declared 480x272, emits 16..243 by 13..470.
        {"T1 Pro transposed panel", plain, {{16, 13}, {130, 240}, {243, 470}}, false, true},
        {"one sample is enough", plain, {{240, 470}}, false, true},
        {"a narrow span is not a finding",
         make_pipeline(0, 4095, 0, 4095),
         {{1900, 1950}, {2200, 2050}},
         false,
         false},
        {"nothing observed", plain, {}, false, false},
        {"no range recorded", unrecorded, {{9999, 9999}}, false, false},
        // lv_evdev skips the scale when min == max.
        {"collapsed range", make_pipeline(100, 100, 100, 100), {{9999, 9999}}, false, false},
        {"swapped, raw axes fit each other's range", swapped, {{3500, 100}}, false, false},
        {"the same unswapped", make_pipeline(0, 300, 0, 4000), {{3500, 100}}, true, false},
        // Under the display-size guess either reading of the panel is in range.
        {"C5 guess",
         make_display_size_pipeline(799, 479, 480, 800),
         {{0, 0}, {479, 799}},
         false,
         false},
        {"Waveshare guess",
         make_display_size_pipeline(639, 479, 480, 640),
         {{0, 0}, {574, 470}},
         false,
         false},
        // A stored range is the display's edges, so the declaration still bounds the panel.
        {"stored, past the top edge", ad5x, {{92, 200}, {713, 390}, {400, 2}}, false, false},
        {"stored Goodix, just past the right",
         make_stored_pipeline(799, 479, 7, 473, 4, 261),
         {{9, 7}, {476, 259}},
         false,
         false},
        {"stored ns2009 full scale",
         make_stored_pipeline(4095, 4095, 148, 3906, 219, 3790),
         {{3351, 2914}, {4095, 3135}},
         false,
         false},
        {"stored, past the declaration", ad5x, {{400, 200}, {400, 481}}, false, true},
        {"stored swapped, raw Y inside its declaration", stored_swap, {{2000, 290}}, false, false},
        {"stored swapped, raw Y past its declaration", stored_swap, {{2000, 301}}, true, false},
        {"stored swapped, raw X inside its declaration", stored_swap, {{3950, 150}}, false, false},
        {"stored with no declaration", stored_undeclared, {{400, 2}}, false, true},
        {"guess with no declaration", guess_undeclared, {{3000, 3000}, {100, 100}}, false, false},
        {"declared judges its own edges",
         declared_undeclared,
         {{3000, 3000}, {100, 100}},
         true,
         true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        TouchObservedExtremes obs;
        for (const Point& p : row.samples) {
            obs.observe(p.x, p.y);
        }
        const TouchRangeViolation v = touch_range_violation(obs, row.range);
        CHECK(v.x == row.x);
        CHECK(v.y == row.y);
        CHECK(v.any() == (row.x || row.y));
    }
}

// The accumulator

TEST_CASE("TouchObservedExtremes seeds both bounds from the first sample and widens them",
          "[touch][touch-diagnostics]") {
    TouchObservedExtremes obs;
    REQUIRE(obs.distinct_samples == 0);

    obs.observe(1500, 2500);
    CHECK(obs.min_x == 1500);
    CHECK(obs.max_x == 1500);
    CHECK(obs.min_y == 2500);
    CHECK(obs.max_y == 2500);

    obs.observe(1200, 2900);
    obs.observe(-40, -3);
    CHECK(obs.min_x == -40);
    CHECK(obs.max_x == 1500);
    CHECK(obs.min_y == -3);
    CHECK(obs.max_y == 2900);
    CHECK(obs.distinct_samples == 3);
}

// The transposed-range guess, tested against what the digitizer emits

TEST_CASE("transposed_range_guess_disproved needs a reading only the declaration allows",
          "[touch][touch-diagnostics][transposed-guess]") {
    // Waveshare 2.8in DSI: declares 0..639 x 0..479 on a 480x640 framebuffer.
    const TouchPipelineInfo waveshare = make_display_size_pipeline(639, 479, 480, 640);
    struct Row {
        const char* name;
        TouchPipelineInfo range;
        Point reading;
        bool disproved;
    };
    const Row rows[] = {
        {"past the display", waveshare, {574, 300}, true},
        {"inside the display", waveshare, {470, 300}, false},
        {"noise just past the display", waveshare, {504, 300}, false}, // 480 * 1.05 = 504
        {"just past the noise", waveshare, {505, 300}, true},
        {"inside the declared noise", waveshare, {670, 300}, true}, // 639 * 1.05 = 670.95
        {"past the declaration fits neither", waveshare, {700, 300}, false},
        // Creator 5 Pro Goodix: declares 799x479 and emits 0..479 x 0..799.
        {"a lying declaration", make_display_size_pipeline(799, 479, 480, 800), {479, 799}, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(transposed_range_guess_disproved(observe_all({{10, 10}, row.reading}), row.range) ==
              row.disproved);
    }
    // A reading past the declaration is reported instead.
    CHECK(touch_range_violation(observe_all({{10, 10}, {700, 300}}), waveshare).x);

    // Only a display-size range is a guess, and it needs a reading.
    TouchPipelineInfo cfg = waveshare;
    for (TouchRangeSource source : {TouchRangeSource::None, TouchRangeSource::Declared,
                                    TouchRangeSource::Stored, TouchRangeSource::Environment}) {
        cfg.source = source;
        CHECK_FALSE(transposed_range_guess_disproved(observe_all({{10, 10}, {574, 300}}), cfg));
    }
    CHECK_FALSE(transposed_range_guess_disproved(TouchObservedExtremes{}, waveshare));
}

// The read-callback seam that feeds it

TEST_CASE_METHOD(LVGLTestFixture, "touch diagnostics: no raw source means no diagnostics at all",
                 "[touch][touch-diagnostics][wrapper]") {
    lv_indev_t* indev = lv_indev_create();
    REQUIRE(indev != nullptr);
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);

    TouchCalibration cal;
    CalibrationContext ctx;
    install_calibration_wrapper(indev, ctx, cal, 800, 480);

    // Desktop/SDL and libinput pointers never populate raw_source. Feeding events
    // through the wrapper must accumulate nothing and claim nothing.
    for (int i = 0; i < 20; i++) {
        lv_indev_data_t data{};
        data.point.x = 10 + i;
        data.point.y = 20 + i;
        data.state = LV_INDEV_STATE_PRESSED;
        calibrated_read_cb(indev, &data);
    }

    TouchRangeDiagnostics diag;
    CHECK_FALSE(get_touch_range_diagnostics(diag));
    CHECK_FALSE(diag.available);
    CHECK_FALSE(diag.unavailable_reason.empty());
    CHECK(diag.observed.distinct_samples == 0);

    uninstall_calibration_wrapper(indev, ctx);
    lv_indev_delete(indev);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "touch diagnostics: extremes count pressed readings, each one once",
                 "[touch][touch-diagnostics][wrapper]") {
    lv_indev_t* indev = lv_indev_create();
    REQUIRE(indev != nullptr);
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);

    TouchCalibration cal;
    CalibrationContext ctx;
    install_calibration_wrapper(indev, ctx, cal, 480, 272);
    set_touch_pipeline_info(make_pipeline(0, 480, 0, 272));

    int raw_x = 0;
    int raw_y = 0;
    ctx.raw_source = [&raw_x, &raw_y](int& x, int& y) {
        x = raw_x;
        y = raw_y;
        return true;
    };

    // lv_evdev keeps serving the last reading until a new event arrives, and the
    // read callback runs at the poll rate.
    auto feed = [&](int rx, int ry, int repeats, lv_indev_state_t state) {
        raw_x = rx;
        raw_y = ry;
        for (int i = 0; i < repeats; i++) {
            lv_indev_data_t data{};
            data.point.x = 1;
            data.point.y = 1;
            data.state = state;
            calibrated_read_cb(indev, &data);
        }
    };

    // lv_evdev's first poll, before any EV_ABS: raw (0,0), not pressed.
    feed(0, 0, 1, LV_INDEV_STATE_RELEASED);
    TouchRangeDiagnostics diag;
    REQUIRE(get_touch_range_diagnostics(diag));
    CHECK(diag.observed.distinct_samples == 0);

    feed(16, 13, 30, LV_INDEV_STATE_PRESSED);
    feed(130, 240, 30, LV_INDEV_STATE_PRESSED);
    feed(243, 470, 30, LV_INDEV_STATE_PRESSED);

    REQUIRE(get_touch_range_diagnostics(diag));
    CHECK(diag.available);
    CHECK(diag.observed.distinct_samples == 3);
    CHECK(diag.observed.min_x == 16);
    CHECK(diag.observed.max_x == 243);
    CHECK(diag.observed.min_y == 13);
    CHECK(diag.observed.max_y == 470);
    // The pipeline the backend recorded comes back with it.
    CHECK(diag.pipeline.known);
    CHECK(diag.pipeline.device_name == "tlsc6x_touch");
    CHECK(diag.pipeline.max_y == 272);
    CHECK(diag.pipeline.source == TouchRangeSource::Declared);
    CHECK(touch_range_violation(diag.observed, diag.pipeline).y);

    uninstall_calibration_wrapper(indev, ctx);
    lv_indev_delete(indev);
}

namespace {

/// A wrapper on a Waveshare-shaped panel under the transposed-range guess, with a
/// stub where fbdev reprograms lv_evdev.
struct TransposedGuessRig {
    lv_indev_t* indev = nullptr;
    CalibrationContext ctx;
    int raw_x = 0;
    int raw_y = 0;
    int reprograms = 0;
    int last_min_x = -1, last_min_y = -1, last_max_x = -1, last_max_y = -1;

    TransposedGuessRig(const TouchPipelineInfo& pipeline, int width, int height) {
        indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        install_calibration_wrapper(indev, ctx, TouchCalibration{}, width, height);
        set_touch_pipeline_info(pipeline);
        ctx.raw_source = [this](int& x, int& y) {
            x = raw_x;
            y = raw_y;
            return true;
        };
        ctx.reprogram_range = [this](int min_x, int min_y, int max_x, int max_y) {
            reprograms++;
            last_min_x = min_x;
            last_min_y = min_y;
            last_max_x = max_x;
            last_max_y = max_y;
        };
        Config::get_instance()->set<bool>("/input/touch_range/valid", false);
    }
    ~TransposedGuessRig() {
        uninstall_calibration_wrapper(indev, ctx);
        lv_indev_delete(indev);
        Config::get_instance()->set<bool>("/input/touch_range/valid", false);
    }

    void release() {
        lv_indev_data_t data{};
        data.state = LV_INDEV_STATE_RELEASED;
        calibrated_read_cb(indev, &data);
    }

    void press(int rx, int ry) {
        raw_x = rx;
        raw_y = ry;
        lv_indev_data_t data{};
        data.state = LV_INDEV_STATE_PRESSED;
        calibrated_read_cb(indev, &data);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "touch diagnostics: a touch past the display edge corrects the transposed guess",
                 "[touch][touch-diagnostics][wrapper][transposed-guess]") {
    TransposedGuessRig rig(make_display_size_pipeline(639, 479, 480, 640), 480, 640);

    rig.press(100, 100);
    rig.press(470, 300);
    CHECK(rig.reprograms == 0);

    rig.press(574, 300);
    rig.press(600, 310);
    CHECK(rig.reprograms == 0);
    rig.press(630, 470);
    rig.press(620, 460);

    CHECK(rig.reprograms == 1);
    CHECK(rig.last_min_x == 0);
    CHECK(rig.last_max_x == 639);
    CHECK(rig.last_min_y == 0);
    CHECK(rig.last_max_y == 479);

    TouchRangeDiagnostics diag;
    REQUIRE(get_touch_range_diagnostics(diag));
    CHECK(diag.pipeline.source == TouchRangeSource::Stored);
    CHECK(diag.pipeline.max_x == 639);
    CHECK(diag.pipeline.max_y == 479);
    CHECK(diag.pipeline.stored.valid);
    CHECK(diag.pipeline.stored.capture_rotation == 0);
    // Self-corrected, so the too-narrow telemetry stays quiet.
    CHECK_FALSE(rig.ctx.range_violation_reported);

    const TouchRangeSettings persisted = load_touch_range();
    CHECK(persisted.valid);
    CHECK_FALSE(persisted.swap_axes);
    CHECK(persisted.min_x == 0);
    CHECK(persisted.max_x == 639);
    CHECK(persisted.min_y == 0);
    CHECK(persisted.max_y == 479);
    CHECK(persisted.capture_rotation == 0);
    CHECK(resolve_touch_range_source(false, persisted, 90) == TouchRangeSource::Stored);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "touch diagnostics: a lying declaration keeps the transposed guess",
                 "[touch][touch-diagnostics][wrapper][transposed-guess]") {
    TransposedGuessRig rig(make_display_size_pipeline(799, 479, 480, 800), 480, 800);

    rig.press(0, 0);
    rig.press(240, 400);
    rig.press(479, 799);
    rig.press(470, 790);

    CHECK(rig.reprograms == 0);
    CHECK_FALSE(rig.ctx.range_violation_reported);
    TouchRangeDiagnostics diag;
    REQUIRE(get_touch_range_diagnostics(diag));
    CHECK(diag.pipeline.source == TouchRangeSource::DisplaySize);
    CHECK_FALSE(load_touch_range().valid);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "touch diagnostics: only the transposed guess is ever reprogrammed",
                 "[touch][touch-diagnostics][wrapper][transposed-guess]") {
    TouchPipelineInfo declared = make_pipeline(0, 639, 0, 479);
    TransposedGuessRig rig(declared, 480, 640);

    rig.press(574, 300);
    rig.press(700, 300);
    rig.press(701, 300);
    rig.press(702, 300);

    CHECK(rig.reprograms == 0);
    // Repeatedly past the declared range, so the range telemetry fires.
    CHECK(rig.ctx.range_violation_reported);
    CHECK_FALSE(load_touch_range().valid);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "touch diagnostics: a healthy panel's stray readings do not report its range",
                 "[touch][touch-diagnostics][wrapper][2377]") {
    TransposedGuessRig rig(make_pipeline(0, 480, 0, 320), 480, 320);

    SECTION("a few units past the edge, however often") {
        for (int i = 0; i < 6; i++) {
            rig.press(100 + i, -14);
        }
    }
    SECTION("one garbage reading in each of many presses") {
        for (int i = 0; i < 6; i++) {
            rig.press(100 + i, 100);
            rig.press(4095, 100);
            rig.release();
        }
    }
    CHECK_FALSE(rig.ctx.range_violation_reported);

    // The same panel does report once one press keeps landing outside.
    rig.press(100, 470);
    rig.press(101, 471);
    CHECK_FALSE(rig.ctx.range_violation_reported);
    rig.press(102, 472);
    CHECK(rig.ctx.range_violation_reported);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "touch diagnostics: the transposed guess holds while a calibration captures",
                 "[touch][touch-diagnostics][wrapper][transposed-guess]") {
    TransposedGuessRig rig(make_display_size_pipeline(639, 479, 480, 640), 480, 640);

    set_touch_capture_active(true);
    rig.press(574, 300);
    CHECK(rig.reprograms == 0);

    set_touch_capture_active(false);
    rig.press(560, 300);
    rig.press(561, 300);
    CHECK(rig.reprograms == 0);
    rig.press(562, 301);
    CHECK(rig.reprograms == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "touch diagnostics: single glitches never correct the transposed guess",
                 "[touch][touch-diagnostics][wrapper][transposed-guess]") {
    // A C5 Pro left up for weeks, with a lying declaration: a stray reading on X
    // between the display edge and the declared max, never three in one press.
    TransposedGuessRig rig(make_display_size_pipeline(799, 479, 480, 800), 480, 800);

    for (int i = 0; i < 5; i++) {
        rig.press(600 + i, 300);
        rig.press(100 + i, 400);
        rig.release();
    }
    rig.press(600, 300);
    for (int i = 0; i < 20; i++) {
        rig.press(100 + i, 400 + i);
    }
    CHECK(rig.reprograms == 0);
    CHECK_FALSE(load_touch_range().valid);
    TouchRangeDiagnostics diag;
    REQUIRE(get_touch_range_diagnostics(diag));
    CHECK(diag.pipeline.source == TouchRangeSource::DisplaySize);

    // Two more readings past the edge make three in one press, which is a touch.
    rig.press(601, 300);
    CHECK(rig.reprograms == 0);
    rig.press(602, 301);
    CHECK(rig.reprograms == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "touch diagnostics: a torn-down wrapper reports nothing",
                 "[touch][touch-diagnostics][wrapper]") {
    lv_indev_t* indev = lv_indev_create();
    REQUIRE(indev != nullptr);
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);

    TouchCalibration cal;
    {
        CalibrationContext ctx;
        install_calibration_wrapper(indev, ctx, cal, 480, 272);
        ctx.raw_source = [](int& x, int& y) {
            x = 100;
            y = 100;
            return true;
        };
        lv_indev_data_t data{};
        data.state = LV_INDEV_STATE_PRESSED;
        calibrated_read_cb(indev, &data);

        TouchRangeDiagnostics live;
        REQUIRE(get_touch_range_diagnostics(live));

        uninstall_calibration_wrapper(indev, ctx);
    }

    // The context is gone; the snapshot must not reach through the stale handle.
    TouchRangeDiagnostics diag;
    CHECK_FALSE(get_touch_range_diagnostics(diag));

    lv_indev_delete(indev);
}

// The bundle section

TEST_CASE("DebugBundleCollector: build_touch_info with nothing observed gives only a reason",
          "[debug-bundle][touch-diagnostics]") {
    TouchRangeDiagnostics diag;
    diag.available = false;
    diag.unavailable_reason = "no-raw-source";

    const json j = DebugBundleCollector::build_touch_info(diag);
    REQUIRE(j.is_object());
    CHECK(j["available"] == false);
    CHECK(j["reason"] == "no-raw-source");
    // An absent observation must not read as an observed zero.
    CHECK_FALSE(j.contains("observed"));
    CHECK_FALSE(j.contains("configured"));
    CHECK_FALSE(j.contains("out_of_range"));
}

TEST_CASE("DebugBundleCollector: build_touch_info carries the touch evidence",
          "[debug-bundle][touch-diagnostics]") {
    TouchRangeDiagnostics diag;
    diag.available = true;
    diag.pipeline = make_pipeline(0, 480, 0, 272);
    diag.observed = observe_all({{16, 13}, {130, 240}, {243, 470}});
    diag.affine_valid = false;

    json j = DebugBundleCollector::build_touch_info(diag);
    REQUIRE(j.is_object());
    CHECK(j["available"] == true);
    CHECK(j["device"]["name"] == "tlsc6x_touch");
    CHECK(j["device"]["path"] == "/dev/input/event2");
    CHECK(j["device"]["driver"] == "evdev");
    CHECK(j["declared_abs"]["valid"] == true);
    CHECK(j["declared_abs"]["max_y"] == 272);
    CHECK(j["declared_abs"]["mt_fallback"] == false);
    CHECK(j["configured"]["valid"] == true);
    CHECK(j["configured"]["source"] == "declared");
    CHECK(j["configured"]["swap_axes"] == false);
    CHECK(j["configured"]["min_x"] == 0);
    CHECK(j["configured"]["max_x"] == 480);
    CHECK(j["configured"]["max_y"] == 272);
    CHECK(j["observed"]["distinct_samples"] == 3);
    CHECK(j["observed"]["min_x"] == 16);
    CHECK(j["observed"]["max_x"] == 243);
    CHECK(j["observed"]["min_y"] == 13);
    CHECK(j["observed"]["max_y"] == 470);
    CHECK(j["out_of_range"]["x"] == false);
    CHECK(j["out_of_range"]["y"] == true);
    CHECK(j["span_ratio"]["x"].get<double>() == Approx(227.0 / 480.0));
    CHECK(j["span_ratio"]["y"].get<double>() == Approx(457.0 / 272.0));
    CHECK(j["affine_valid"] == false);
    CHECK(j["stored_range"]["valid"] == false);
    CHECK_FALSE(j.contains("span_check"));

    // A stored range, its span check and the multitouch fallback.
    diag.pipeline = make_pipeline(900, 3200, 800, 3100, /*swap_axes=*/true);
    diag.pipeline.source = TouchRangeSource::Stored;
    diag.pipeline.declared_mt_fallback = true;
    diag.pipeline.stored.valid = true;
    diag.pipeline.stored.swap_axes = true;
    diag.pipeline.stored.min_x = 900;
    diag.pipeline.stored.max_x = 3200;
    diag.pipeline.stored.min_y = 800;
    diag.pipeline.stored.max_y = 3100;
    diag.affine_valid = true;
    diag.span_check_seen = true;
    diag.span_check_x = 0.57;
    diag.span_check_y = 0.49;

    j = DebugBundleCollector::build_touch_info(diag);
    CHECK(j["configured"]["source"] == "stored");
    CHECK(j["configured"]["swap_axes"] == true);
    CHECK(j["declared_abs"]["mt_fallback"] == true);
    CHECK(j["stored_range"]["valid"] == true);
    CHECK(j["stored_range"]["swap_axes"] == true);
    CHECK(j["stored_range"]["min_x"] == 900);
    CHECK(j["stored_range"]["max_y"] == 3100);
    CHECK(j["affine_valid"] == true);
    REQUIRE(j.contains("span_check"));
    CHECK(j["span_check"]["x"].get<double>() == Approx(0.57));
    CHECK(j["span_check"]["y"].get<double>() == Approx(0.49));

    // A range source is named for the reader.
    const std::pair<TouchRangeSource, const char*> names[] = {
        {TouchRangeSource::None, "none"},
        {TouchRangeSource::Environment, "environment"},
        {TouchRangeSource::DisplaySize, "display-size"}};
    for (const auto& [source, name] : names) {
        diag.pipeline.source = source;
        CHECK(DebugBundleCollector::build_touch_info(diag)["configured"]["source"] == name);
    }
}
