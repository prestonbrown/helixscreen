// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_touch_calibration_rotation.cpp
 * @brief The evdev range fit must not run on a rotated display
 *
 * The 3-point solve maps raw -> LOGICAL screen (the wizard's targets are
 * logical, post-rotation), but the solved range executes at the evdev stage
 * whose output LVGL rotates again — on a rotated panel the rotation folds
 * into the stored (min,max,swap) and every later tap lands through a double
 * transform, with the evdev clamp flattening the logical-shaped output
 * against the physical extents (prestonbrown/helixscreen#1394). Rotated
 * panels keep the affine-only shape, the pre-range-stage path, which composes
 * correctly with lv_display_rotate_point().
 */

#include "../lvgl_test_fixture.h"
#include "config.h"
#include "display_backend.h"
#include "touch_calibration.h"
#include "touch_calibration_panel.h"
#include "touch_calibration_wrapper.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Drive the panel through a full capture with pre-scale digitizer readings
/// that are AFFINE-CONSISTENT with the panel's own crosshair targets: the
/// range fit solves device_raw vs screen_points_, and screen_points_ are the
/// TARGETS (compute_target_position), not the tap coordinates. A true raw
/// axis of 2.5 units per pixel on both axes, no swap, reproduces the targets
/// exactly, so the implied ABS range (0..2000 both axes) is plausible and the
/// fit computes wherever the gate allows it.
void capture_three_points_with_raw(TouchCalibrationPanel& panel) {
    // compute_target_position() on 800x480: ratios (0.15,0.20) (0.50,0.78)
    // (0.85,0.20) -> (120,96) (400,374) (680,96). Hardcoded so the derivation
    // is visible; if the ratios change, this test's raws must move with them.
    const Point targets[3] = {{120, 96}, {400, 374}, {680, 96}};
    Point raws[3];
    for (int i = 0; i < 3; i++) {
        raws[i] = Point{targets[i].x * 5 / 2, targets[i].y * 5 / 2};
    }

    for (int i = 0; i < 3; i++) {
        panel.capture_point(raws[i], &raws[i]);
    }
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

// The solver and the backends both answer "is the display rotated?" through
// display_rotation_degrees(), which asks LVGL. CLI and env rotate the display
// without writing /display/rotate, and a failed fbdev rotation leaves the key
// over an unrotated display, so the key can say the opposite in both directions.
TEST_CASE_METHOD(LVGLTestFixture, "the range fit runs only on a display that is not rotated",
                 "[touch-calibration][rotation][1394]") {
    struct Row {
        const char* name;
        lv_display_rotation_t display;
        int degrees;
        int key; // /display/rotate
    };
    const Row row = GENERATE(values<Row>({
        {"unrotated", LV_DISPLAY_ROTATION_0, 0, 0},
        {"rotated by key", LV_DISPLAY_ROTATION_90, 90, 90},
        {"rotated from CLI or env, key 0", LV_DISPLAY_ROTATION_270, 270, 0},
        {"key 90 the display never applied", LV_DISPLAY_ROTATION_0, 0, 90},
    }));
    INFO(row.name);
    helix::Config::get_instance()->set("/display/rotate", row.key);
    ScopedRotation rotation(row.display);
    CHECK(display_rotation_degrees() == row.degrees);
    CHECK(display_is_rotated() == (row.degrees != 0));

    TouchCalibrationPanel panel;
    panel.set_screen_size(800, 480);
    panel.start();
    capture_three_points_with_raw(panel);

    REQUIRE(panel.get_state() == TouchCalibrationPanel::State::VERIFY);
    CHECK(panel.get_range_fit().valid == (row.degrees == 0));
    // The affine half is unaffected, and names the rotation it was solved at: a
    // record without it cannot be placed on the next boot.
    REQUIRE(panel.get_calibration() != nullptr);
    CHECK(panel.get_calibration()->valid);
    CHECK(panel.get_calibration()->capture_rotation == row.degrees);
    helix::Config::get_instance()->set("/display/rotate", 0);
}

// Affine composition with display rotation
//
// The affine runs in the read callback, BEFORE lv_display_rotate_point(), so it
// receives panel-space coordinates. The wizard solves it against logical-space
// targets. Everything below pins the two together.

TEST_CASE("panel/logical rotation matches lv_display_rotate_point and back",
          "[touch-calibration][rotation]") {
    // Panel 480x800 (K2 shape): hor_res=480, ver_res=800.
    struct Row {
        int degrees;
        Point logical; // where panel point (100, 200) lands
        int w, h;      // logical extent
    };
    const Row rows[] = {
        {0, {100, 200}, 480, 800},
        {90, {599, 100}, 800, 480},
        {180, {379, 599}, 480, 800},
        {270, {200, 379}, 800, 480},
    };
    for (const Row& row : rows) {
        INFO("rotation " << row.degrees);
        const Point out = rotate_panel_to_logical({100, 200}, row.degrees, 480, 800);
        CHECK(out.x == row.logical.x);
        CHECK(out.y == row.logical.y);
        const Point back = rotate_logical_to_panel(row.logical, row.degrees, 480, 800);
        CHECK(back.x == 100);
        CHECK(back.y == 200);
        int w = 0;
        int h = 0;
        logical_extent(row.degrees, 480, 800, w, h);
        CHECK(w == row.w);
        CHECK(h == row.h);
    }
}

TEST_CASE("a calibration lands on its taught point through a 270 degree rotation",
          "[touch-calibration][rotation]") {
    // K2 shape: a 480x800 panel presented as 800x480. The matrix shifts the
    // space it was solved in by (10, -5).
    struct Row {
        const char* name;
        int capture_rotation;
        Point delivered; // logical point for panel touch (100, 200)
    };
    const Row rows[] = {
        // Solved against logical targets: (200, 379) shifted.
        {"solved rotated", 270, {210, 374}},
        // Solved in panel space: (110, 195) carried through the rotation.
        {"solved before the rotation", 0, {195, 369}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        TouchCalibration cal;
        cal.valid = true;
        cal.a = 1.0f;
        cal.c = 10.0f;
        cal.e = 1.0f;
        cal.f = -5.0f;
        cal.capture_rotation = row.capture_rotation;

        const Point panel_out =
            apply_calibration_in_panel_space(cal, {100, 200}, row.capture_rotation, 480, 800);
        const Point delivered = rotate_panel_to_logical(panel_out, 270, 480, 800);
        CHECK(delivered.x == row.delivered.x);
        CHECK(delivered.y == row.delivered.y);
    }
}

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
