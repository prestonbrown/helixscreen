// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "config.h"
#include "display_backend.h"
#include "lvgl_test_fixture.h"
#include "test_helpers/scoped_board.h"
#include "touch_calibration.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_wrapper.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using namespace helix;
using Triple = std::array<Point, 3>;

namespace {

/// Solves `screen` from `touch`, or fails the case.
TouchCalibration solved(const Triple& screen, const Triple& touch) {
    TouchCalibration cal;
    REQUIRE(compute_calibration(screen.data(), touch.data(), cal));
    REQUIRE(cal.valid);
    return cal;
}

/// |b| + |d| over |a| + |e|: how much each screen axis leans on the other touch axis.
float cross_coupling(const TouchCalibration& cal) {
    return (std::abs(cal.b) + std::abs(cal.d)) /
           std::max(std::abs(cal.a) + std::abs(cal.e), 0.001f);
}

const helix::TouchCalibration kShippedFits[] = {
    // AD5X
    {true, 1.171731f, -0.043628f, -66.965828f, -0.006188f, 1.478954f, -118.906227f, false},
    // AD5M
    {true, 1.174004f, 0.009220f, -79.064400f, -0.000000f, -1.455497f, 570.492126f, false},
};

void check_fit_equals(const helix::TouchCalibration& cal, const helix::TouchCalibration& expected) {
    CHECK(cal.valid);
    CHECK(cal.a == Catch::Approx(expected.a));
    CHECK(cal.b == Catch::Approx(expected.b));
    CHECK(cal.c == Catch::Approx(expected.c));
    CHECK(cal.d == Catch::Approx(expected.d).margin(1e-6));
    CHECK(cal.e == Catch::Approx(expected.e));
    CHECK(cal.f == Catch::Approx(expected.f));
}

/// Put the display's rotation back at end of scope. LVGLTestFixture shares one
/// display across the whole binary, so a rotation left behind changes what
/// every later test measures.
class ScopedRotation {
  public:
    explicit ScopedRotation(lv_display_rotation_t rot)
        : disp_(lv_display_get_default()), prev_(lv_display_get_rotation(disp_)) {
        lv_display_set_rotation(disp_, rot);
    }
    ~ScopedRotation() {
        lv_display_set_rotation(disp_, prev_);
    }

    ScopedRotation(const ScopedRotation&) = delete;
    ScopedRotation& operator=(const ScopedRotation&) = delete;

  private:
    lv_display_t* disp_;
    lv_display_rotation_t prev_;
};

/// The shape of a record written before the rotation key existed: a valid affine
/// and no basis to place it in.
void write_unstamped_affine(Config& cfg) {
    cfg.set<bool>("/input/calibration/valid", true);
    cfg.set<double>("/input/calibration/a", 1.7);
    cfg.set<double>("/input/calibration/b", 0.0);
    cfg.set<double>("/input/calibration/c", -3.0);
    cfg.set<double>("/input/calibration/d", 0.0);
    cfg.set<double>("/input/calibration/e", 1.6);
    cfg.set<double>("/input/calibration/f", -2.0);
}

} // namespace

// Device classification

TEST_CASE("TouchCalibration: only a resistive panel auto-fires the wizard; any real panel can "
          "run it",
          "[touch-calibration][calibration-decision][1259]") {
    struct Row {
        const char* name;
        const char* phys;
        bool has_abs;
        bool needs;
        bool supports;
    };
    const Row rows[] = {
        {"sun4i-ts", "sun4i_ts", true, true, true}, // AD5M
        {"rtp", "", true, true, true},
        {"ns2009", "input/ts", true, true, true},
        {"tsc2007", "", true, true, true},
        // Capacitive panels are factory-calibrated, but one can still be
        // mounted rotated from the display (tlsc6x on an FLSUN T1 Pro).
        {"Goodix Capacitive TouchScreen", "", true, false, true},
        {"gt911", "", true, false, true},
        {"ft5x06_ts", "", true, false, true},
        {"edt-ft5x06", "", true, false, true},
        {"Goodix-TS gt9xxnew_ts", "", true, false, true}, // found through its MT axes
        {"gt9xx_ts", "", true, false, true},
        {"tlsc6x_touch", "", true, false, true},
        // USB HID reports mapped coordinates; the panel can still sit rotated.
        {"BIQU BTT-HDMI5", "usb-5101400.usb-1/input0", true, false, true},
        {"USB Touchscreen", "usb-0000:01:00.0-1.3/input0", true, false, true},
        {"Random Input Device", "", true, false, true},
        {"some-unknown-ts", "", true, false, true},
        // A nameless platform touchscreen is what the name heuristic cannot
        // classify, so it keeps the manual path.
        {"", "", true, false, true},
        // VNC injection feeds mapped coordinates: nothing to correct.
        {"virtual-touchscreen", "", true, false, false},
        // No ABS axes: not a touch panel, whatever its name.
        {"Goodix Touch", "", false, false, false},
        {"vc4-hdmi", "vc4-hdmi/input0", false, false, false},
        {"vc4-hdmi HDMI Jack", "ALSA", false, false, false},
        {"AT Translated Set 2 keyboard", "", false, false, false},
        {"Logitech USB Mouse", "usb-0000:00:14.0-1/input0", false, false, false},
        {"gpio-keys", "", false, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name, row.phys, row.has_abs);
        CHECK(device_needs_calibration(row.name, row.phys, row.has_abs) == row.needs);
        CHECK(device_supports_calibration(row.name, row.has_abs) == row.supports);
    }
    // The empty, ABS-less device from the auto-fire side.
    CHECK_FALSE(device_needs_calibration("", "", false));
}

TEST_CASE("TouchCalibration: ABS range against the display", "[touch-calibration][abs-mismatch]") {
    struct Row {
        const char* what;
        int abs_x, abs_y, disp_w, disp_h;
        bool mismatch, transposed;
    };
    const Row rows[] = {
        {"exact match", 800, 480, 800, 480, false, false},
        {"within 5%", 832, 480, 800, 480, false, false},
        {"slightly smaller, within 5%", 770, 460, 800, 480, false, false},
        // At exactly 5% the ratio equals the tolerance, which is not past it.
        {"exactly 5%", 840, 504, 800, 480, false, false},
        {"just past 5%", 841, 480, 800, 480, true, false},
        // A Goodix reporting 800x480 on a 480x272 panel (SV06 Ace #123, Nebula Pad).
        {"a panel resolution that is not the display's", 800, 480, 480, 272, true, false},
        {"X only", 1024, 480, 800, 480, true, false},
        {"Y only", 800, 600, 800, 480, true, false},
        {"both axes", 1024, 768, 800, 480, true, false},
        // Generic HID ranges map linearly in LVGL's evdev driver (BTT HDMI5).
        {"generic 4096", 4096, 4096, 800, 480, false, false},
        {"generic 4095", 4095, 4095, 800, 480, false, false},
        {"generic 32767", 32767, 32767, 1024, 600, false, false},
        {"generic 65535", 65535, 65535, 480, 272, false, false},
        {"generic 4095, portrait display", 4095, 4095, 480, 800, false, false},
        {"generic 32767, landscape", 32767, 32767, 800, 480, false, false},
        // Both axes must be generic to skip the check.
        {"generic X, real Y", 4096, 480, 800, 480, true, false},
        {"real X, generic Y", 800, 4096, 800, 480, true, false},
        {"zero ABS X", 0, 480, 800, 480, false, false},
        {"zero ABS Y", 800, 0, 800, 480, false, false},
        {"negative ABS X", -1, 480, 800, 480, false, false},
        {"negative ABS Y", 800, -1, 800, 480, false, false},
        {"zero display width", 800, 480, 0, 480, false, false},
        {"zero display height", 800, 480, 800, 0, false, false},
        // Creator 5 Goodix: the range advertised the other way round.
        {"800x480 range on a 480x800 display", 800, 480, 480, 800, true, true},
        {"480x800 range on an 800x480 display", 480, 800, 800, 480, true, true},
        {"transposed within 5%", 810, 470, 480, 800, true, true},
        {"portrait range on a portrait display", 480, 800, 480, 800, false, false},
        // A square display reads the same both ways, so nothing is transposed.
        {"square on square", 480, 480, 480, 480, false, false},
        {"square range missing a square display", 720, 720, 480, 480, true, false},
        {"non-square range on a square display", 800, 480, 480, 480, true, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        CHECK(has_abs_display_mismatch(row.abs_x, row.abs_y, row.disp_w, row.disp_h) ==
              row.mismatch);
        CHECK(has_transposed_abs_range(row.abs_x, row.abs_y, row.disp_w, row.disp_h) ==
              row.transposed);
    }
    // The transposed check alone with a zero display height on a portrait range.
    CHECK_FALSE(has_transposed_abs_range(800, 480, 480, 0));

    for (int generic : {255, 1023, 4095, 4096, 8191, 16383, 32767, 65535}) {
        CAPTURE(generic);
        CHECK(is_generic_hid_abs_range(generic));
    }
    for (int panel : {800, 480, 1024, 600, 272, 1280}) {
        CAPTURE(panel);
        CHECK_FALSE(is_generic_hid_abs_range(panel));
    }
}

// The wizard's sample filtering

TEST_CASE("TouchCalibrationPanel: a point needs two clean samples of three",
          "[touch-calibration][filtering]") {
    using State = helix::TouchCalibrationPanel::State;
    struct Row {
        const char* what;
        std::array<Point, 3> samples;
        State after;
        bool failed;
    };
    const Row rows[] = {
        {"three clean", {{{400, 240}, {400, 240}, {400, 240}}}, State::POINT_2, false},
        {"three that differ by a pixel",
         {{{399, 239}, {400, 240}, {401, 241}}},
         State::POINT_2,
         false},
        // X=4095 is the ADC's ceiling.
        {"one saturated", {{{400, 240}, {400, 240}, {4095, 240}}}, State::POINT_2, false},
        {"two saturated", {{{400, 240}, {4095, 3500}, {4095, 3500}}}, State::POINT_1, true},
        {"a stray X between two close ones",
         {{{400, 240}, {500, 240}, {402, 240}}},
         State::POINT_1,
         true},
        {"a stray Y between two close ones",
         {{{400, 240}, {400, 340}, {400, 242}}},
         State::POINT_1,
         true},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        helix::TouchCalibrationPanel panel;
        panel.set_screen_size(800, 480);
        bool failed = false;
        panel.set_failure_callback([&](const char*) { failed = true; });
        panel.start();
        REQUIRE(panel.get_state() == State::POINT_1);
        for (const auto& s : row.samples) {
            panel.add_sample(s);
        }
        CHECK(panel.get_state() == row.after);
        CHECK(failed == row.failed);
    }
}

TEST_CASE("TouchCalibrationPanel: rejects calibration with bad matrix",
          "[touch-calibration][panel-validate]") {
    helix::TouchCalibrationPanel panel;
    panel.set_screen_size(800, 480);

    bool failure_called = false;
    std::string failure_reason;
    panel.set_failure_callback([&](const char* reason) {
        failure_called = true;
        failure_reason = reason;
    });
    panel.start();

    // Close together but not collinear: the solve succeeds with huge residuals.
    panel.capture_point({100, 100});
    panel.capture_point({102, 100});
    panel.capture_point({100, 102});

    // Should restart to POINT_1 (not enter VERIFY)
    REQUIRE(panel.get_state() == helix::TouchCalibrationPanel::State::POINT_1);
    REQUIRE(failure_called == true);
    REQUIRE(failure_reason.find("unusual") != std::string::npos);
}

// sysfs capability parsing

TEST_CASE("TouchCalibration: parse_abs_capabilities", "[touch-calibration][capabilities]") {
    // Words arrive most significant first. Single-touch is ABS_X + ABS_Y (bits
    // 0, 1); multitouch is ABS_MT_POSITION_X + _Y (bits 53, 54), in the second
    // 32-bit word or high in one 64-bit word.
    struct Row {
        const char* what;
        const char* abs;
        bool single_touch, multitouch;
    };
    const Row rows[] = {
        {"ABS_X + ABS_Y (sun4i_ts, USB HID)", "3", true, false},
        // Bits 21, 22 of the first word are ABS_HAT0X/Y, not multitouch.
        {"bits 21, 22 of the first word", "600003", true, false},
        {"MT only (Goodix gt9xxnew_ts on a Nebula Pad)", "600000 0", false, true},
        {"both, two words", "600000 3", true, true},
        {"nothing", "0", false, false},
        {"empty", "", false, false},
        {"ABS_X alone", "1", false, false},
        {"ABS_Y alone", "2", false, false},
        // Bits 48, 50, 53, 54, 57 of one 64-bit word (Goodix gt9xx_ts, Allwinner H616).
        {"one 64-bit word", "265000000000000", false, true},
        {"both, GT911", "660000 3", true, true},
        {"three words", "0 600000 3", true, true},
        {"leading zeros", "0000600000 00000003", true, true},
        {"two spaces between words", "600000  3", true, true},
        {"not hex", "xyz", false, false},
        {"ABS_MT_POSITION_X alone", "200000 0", false, false},
        {"ABS_MT_POSITION_Y alone", "400000 0", false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        const auto caps = parse_abs_capabilities(row.abs);
        CHECK(caps.has_single_touch == row.single_touch);
        CHECK(caps.has_multitouch == row.multitouch);
    }
}

TEST_CASE("TouchCalibration: parse_input_prop_direct", "[touch-calibration][capabilities]") {
    // INPUT_PROP_POINTER is bit 0, DIRECT bit 1, BUTTONPAD bit 2, SEMI_MT bit 3.
    struct Row {
        const char* props;
        bool direct;
    };
    const Row rows[] = {
        {"2", true}, // Creality K2 Plus / K2 Pro Goodix gt9xxnew_ts
        {"1", false},   {"3", true},   {"0", false},   {"", false},
        {"xyz", false}, {"0 2", true}, {"2 0", false}, // the rightmost word is the low bits
        {"4", false},   {"8", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.props);
        CHECK(parse_input_prop_direct(row.props) == row.direct);
    }
}

// Axis transposition

TEST_CASE("TouchCalibration: detect_axis_transposition flags only a cross-coupled solve",
          "[touch-calibration][axis-swap]") {
    const Triple targets_800 = {{{120, 96}, {400, 374}, {680, 96}}};
    const Triple targets_480 = {{{72, 54}, {240, 212}, {408, 54}}};
    // About 5 degrees of rotation: some cross-coupling, the diagonal still dominant.
    const auto rotated = [](Point p) {
        return Point{static_cast<int>(p.x * 0.996 + p.y * 0.087),
                     static_cast<int>(-p.x * 0.087 + p.y * 0.996)};
    };
    struct Row {
        const char* what;
        Triple screen, touch;
        bool swapped;
        float min_ratio, max_ratio; // the solve's cross-coupling before detection; -1: no floor
    };
    const Row rows[] = {
        // The Ender 5 Max: the diagonal terms vanish.
        {"Ender 5 Max-like", targets_800, {{{50, 100}, {250, 350}, {50, 600}}}, true, 0.5f, 1e9f},
        // NS2009 with a hardware swap plus channel cross-talk.
        {"480x272, swapped ADC with diagonal leak",
         targets_480,
         {{{728, 830}, {2693, 2896}, {2072, 3698}}},
         true,
         0.3f,
         3.0f},
        {"800x480, rotated 5 degrees",
         targets_800,
         {{rotated({120, 96}), rotated({400, 374}), rotated({680, 96})}},
         false,
         -1.0f,
         1e9f},
        {"480x272, well aligned",
         targets_480,
         {{{776, 632}, {2120, 1896}, {3464, 632}}},
         false,
         -1.0f,
         0.3f},
    };
    for (const auto& row : rows) {
        CAPTURE(row.what);
        TouchCalibration cal = solved(row.screen, row.touch);
        const float ratio = cross_coupling(cal);
        CAPTURE(ratio);
        CHECK(ratio > row.min_ratio);
        CHECK(ratio < row.max_ratio);

        CHECK(detect_axis_transposition(cal, row.screen.data(), row.touch.data()) == row.swapped);
        CHECK(cal.axes_swapped == row.swapped);
        // The matrix still lands each tap as reported on its target: the read
        // callback has no swap to apply on the way in.
        for (int i = 0; i < 3; i++) {
            CAPTURE(i);
            const Point p = transform_point(cal, row.touch[i]);
            CHECK(p.x == Approx(row.screen[i].x).margin(2));
            CHECK(p.y == Approx(row.screen[i].y).margin(2));
        }
    }
}

// Stored calibrations from older builds

TEST_CASE("TouchCalibration: should_invalidate_legacy_calibration truth table",
          "[touch-calibration][migration]") {
    // Resistive panels legitimately need their affine — never reset, even on mismatch.
    REQUIRE(should_invalidate_legacy_calibration(/*recheck*/ true, /*resistive*/ true,
                                                 /*mismatch*/ true) == false);

    // Non-resistive panel with an ABS/display mismatch, recheck pending → invalidate.
    // (Qidi Q2: 800x480 capacitive controller on a 480x272 panel.)
    REQUIRE(should_invalidate_legacy_calibration(/*recheck*/ true, /*resistive*/ false,
                                                 /*mismatch*/ true) == true);

    // No recheck pending → never touch the stored calibration.
    REQUIRE(should_invalidate_legacy_calibration(/*recheck*/ false, /*resistive*/ false,
                                                 /*mismatch*/ true) == false);

    // Non-resistive, no mismatch (e.g. generic HID range) → calibration was fine.
    REQUIRE(should_invalidate_legacy_calibration(/*recheck*/ true, /*resistive*/ false,
                                                 /*mismatch*/ false) == false);
}

// Read-callback wrapper: context handle, not indev user_data
//
// The calibrated read path keeps its CalibrationContext in its own static
// storage, so a stale or corrupted indev user_data slot cannot reach the
// transform (prestonbrown/helixscreen#1112).

TEST_CASE_METHOD(LVGLTestFixture,
                 "calibrated_read_cb: transforms via static handle, ignores indev user_data",
                 "[touch-calibration][wrapper][regression]") {
    lv_indev_t* indev = lv_indev_create();
    REQUIRE(indev != nullptr);
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);

    // A valid affine calibration: screen_x = x + 100, screen_y = y + 50.
    TouchCalibration cal;
    cal.valid = true;
    cal.a = 1.0f, cal.b = 0.0f, cal.c = 100.0f;
    cal.d = 0.0f, cal.e = 1.0f, cal.f = 50.0f;

    CalibrationContext ctx;
    install_calibration_wrapper(indev, ctx, cal, 800, 480);

    // The read callback must have been installed on the indev.
    CHECK(lv_indev_get_read_cb(indev) == helix::calibrated_read_cb);

    // Poison user_data with non-null garbage (#1112): the callback must not read it.
    lv_indev_set_user_data(indev, reinterpret_cast<void*>(0xDEADBEEFUL));

    lv_indev_data_t data{};
    data.point.x = 10;
    data.point.y = 20;
    data.state = LV_INDEV_STATE_PRESSED;
    calibrated_read_cb(indev, &data);

    const Point expected = transform_point(cal, {10, 20}, 799, 479);
    CHECK(data.point.x == expected.x);
    CHECK(data.point.y == expected.y);

    // After uninstall the callback is silenced and the static handle is dropped,
    // so a subsequent call is an inert passthrough (coordinates untouched).
    uninstall_calibration_wrapper(indev, ctx);
    CHECK(lv_indev_get_read_cb(indev) == nullptr);

    lv_indev_data_t data2{};
    data2.point.x = 10;
    data2.point.y = 20;
    calibrated_read_cb(indev, &data2);
    CHECK(data2.point.x == 10);
    CHECK(data2.point.y == 20);

    lv_indev_delete(indev);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a reopened touch device reads with the calibration live when it dropped",
                 "[touch-calibration][wrapper][2069]") {
    // A valid affine calibration: screen_x = x + 100, screen_y = y + 50.
    TouchCalibration cal;
    cal.valid = true;
    cal.a = 1.0f, cal.b = 0.0f, cal.c = 100.0f;
    cal.d = 0.0f, cal.e = 1.0f, cal.f = 50.0f;

    CalibrationContext ctx;
    lv_indev_t* original = lv_indev_create();
    lv_indev_set_type(original, LV_INDEV_TYPE_POINTER);
    install_calibration_wrapper(original, ctx, cal, 800, 480);
    lv_indev_delete(original);

    auto read_reopened = [&](lv_indev_t* indev) {
        lv_indev_data_t data{};
        data.point.x = 10;
        data.point.y = 20;
        data.state = LV_INDEV_STATE_PRESSED;
        calibrated_read_cb(indev, &data);
        return Point{data.point.x, data.point.y};
    };

    SECTION("a capture in progress keeps reading raw") {
        // What disable_affine_calibration() does while the wizard captures points.
        ctx.calibration.valid = false;
        lv_indev_t* reopened = lv_indev_create();
        lv_indev_set_type(reopened, LV_INDEV_TYPE_POINTER);

        helix::reinstall_calibration_wrapper(reopened, ctx, TouchCalibration{}, 800, 480);

        CHECK(lv_indev_get_read_cb(reopened) == helix::calibrated_read_cb);
        const Point got = read_reopened(reopened);
        CHECK(got.x == 10);
        CHECK(got.y == 20);
        uninstall_calibration_wrapper(reopened, ctx);
        lv_indev_delete(reopened);
    }

    SECTION("an accepted calibration stays applied") {
        lv_indev_t* reopened = lv_indev_create();
        lv_indev_set_type(reopened, LV_INDEV_TYPE_POINTER);

        helix::reinstall_calibration_wrapper(reopened, ctx, TouchCalibration{}, 800, 480);

        const Point want = transform_point(cal, {10, 20}, 799, 479);
        const Point got = read_reopened(reopened);
        CHECK(got.x == want.x);
        CHECK(got.y == want.y);
        uninstall_calibration_wrapper(reopened, ctx);
        lv_indev_delete(reopened);
    }

    SECTION("a panel first seen on a reopen applies the stored calibration") {
        // No device at startup, so nothing ever installed a calibration.
        CalibrationContext fresh;
        lv_indev_t* late = lv_indev_create();
        lv_indev_set_type(late, LV_INDEV_TYPE_POINTER);

        helix::reinstall_calibration_wrapper(late, fresh, cal, 800, 480);

        const Point want = transform_point(cal, {10, 20}, 799, 479);
        const Point got = read_reopened(late);
        CHECK(got.x == want.x);
        CHECK(got.y == want.y);
        uninstall_calibration_wrapper(late, fresh);
        lv_indev_delete(late);
    }
}

// Shipped platform defaults
//
// A printer-embedded package ships for exactly one panel. Where we have measured
// that panel, the coefficients ride along so touch works before the user has
// calibrated anything.

// Only the AD5X and AD5M have a measured panel. The Creator 5's digitizer already spans
// its panel, so the AD5X fit would throw its taps off-screen; every other board runs the
// calibration wizard on first use.
TEST_CASE("shipped touch fits: the AD5X and AD5M only, and the platform default follows",
          "[touch][calibration]") {
    using helix::board::Board;
    struct Row {
        Board board;
        int fit; // index into kShippedFits, -1: none
    };
    const Row rows[] = {
        {Board::Ad5x, 0},         {Board::Ad5m, 1},         {Board::Creator5, -1},
        {Board::Creator5Pro, -1}, {Board::K1, -1},          {Board::K2, -1},
        {Board::Cc1, -1},         {Board::SnapmakerU1, -1}, {Board::Generic, -1},
    };
    for (const Row& row : rows) {
        INFO("board: " << helix::board::info(row.board).key);
        const auto factory = helix::factory_touch_fit(row.board);
        helix::test::ScopedBoard board(row.board);
        const helix::TouchCalibration platform = helix::platform_default_calibration();
        REQUIRE(factory.has_value() == (row.fit >= 0));
        CHECK(platform.valid == (row.fit >= 0));
        if (row.fit >= 0) {
            check_fit_equals(*factory, kShippedFits[row.fit]);
            check_fit_equals(platform, kShippedFits[row.fit]);
        }
    }
}

// The evdev range fit must not run on a rotated display
//
// The 3-point solve maps raw -> LOGICAL screen (the wizard's targets are
// logical, post-rotation), but the solved range executes at the evdev stage
// whose output LVGL rotates again — on a rotated panel the rotation folds
// into the stored (min,max,swap) and every later tap lands through a double
// transform, with the evdev clamp flattening the logical-shaped output
// against the physical extents (prestonbrown/helixscreen#1394). Rotated
// panels keep the affine-only shape, the pre-range-stage path, which composes
// correctly with lv_display_rotate_point().

// Provenance: what an ABSENT rotation key means
//
// The placement above is only as good as the rotation handed to it. A record
// written before the key existed carries none, and the value chosen for it
// decides which basis the matrix lands in.

TEST_CASE_METHOD(LVGLTestFixture,
                 "a calibration without a rotation stamp survives only an unrotated display",
                 "[touch-calibration][rotation][provenance][1394]") {
    struct Row {
        const char* name;
        int stamp; // -1: no rotation key
        lv_display_rotation_t display;
        bool kept;
        int capture_rotation;
    };
    const Row row = GENERATE(values<Row>({
        // No stamp means the matrix was fed panel-space points, which is exact
        // with nothing rotating underneath it.
        {"unstamped, unrotated", -1, LV_DISPLAY_ROTATION_0, true, 0},
        // Solved against a rotation nothing recorded: every tap would land a
        // quarter turn out on a screen the user cannot then navigate.
        {"unstamped, rotated", -1, LV_DISPLAY_ROTATION_270, false, 0},
        {"stamped, rotated", 90, LV_DISPLAY_ROTATION_270, true, 90},
    }));
    INFO(row.name);
    Config* cfg = Config::get_instance();
    write_unstamped_affine(*cfg);
    REQUIRE_FALSE(cfg->exists("/input/calibration/rotation"));
    if (row.stamp >= 0) {
        cfg->set<int>("/input/calibration/rotation", row.stamp);
    }
    ScopedRotation rotation(row.display);

    const TouchCalibration loaded = load_touch_calibration();

    CHECK(loaded.valid == row.kept);
    // The drop is persisted: the wizard step and the Settings row read this key
    // to decide "already calibrated".
    CHECK(cfg->get<bool>("/input/calibration/valid", !row.kept) == row.kept);
    if (row.kept) {
        CHECK(loaded.a == Catch::Approx(1.7f));
        CHECK(loaded.capture_rotation == row.capture_rotation);
    }
    cfg->set<bool>("/input/calibration/valid", false);
}
