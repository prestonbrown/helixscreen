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
