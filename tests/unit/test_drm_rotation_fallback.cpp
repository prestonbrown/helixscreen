// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// DRM plane rotation: choose_drm_rotation_strategy() is pure logic, kept free of
// HELIX_DISPLAY_DRM and libdrm headers.

#include "drm_rotation_strategy.h"
#include "touch_calibration.h"

#include "../catch_amalgamated.hpp"

// Bits mirrored from drm_mode.h.
static constexpr uint64_t kRot0 = (1 << 0);   // 0x1
static constexpr uint64_t kRot90 = (1 << 1);  // 0x2
static constexpr uint64_t kRot180 = (1 << 2); // 0x4
static constexpr uint64_t kRot270 = (1 << 3); // 0x8

static constexpr uint64_t kMaskAll = kRot0 | kRot90 | kRot180 | kRot270; // 0xF
static constexpr uint64_t kMask0180 = kRot0 | kRot180;                   // 0x5 (VC4)
static constexpr uint64_t kMask0Only = kRot0;                            // 0x1
static constexpr uint64_t kMaskNone = 0;                                 // no rotation property

// The plane's SRC and CRTC rectangles stay at the panel's own width and height while LVGL
// keeps laying out at that resolution, so a quarter turn never goes to the plane, whatever
// its mask advertises (amdgpu reports 0xF, Pi 3B vc4 0x35).
TEST_CASE("the DRM rotation strategy follows angle, plane mask and presentation",
          "[display][drm][rotation][egl]") {
    using S = DrmRotationStrategy;
    constexpr uint64_t kMaskPi3b = kRot0 | kRot180 | (1 << 4) | (1 << 5); // 0x35, with reflections
    struct Row {
        uint64_t angle;
        uint64_t mask;
        bool egl;
        S strategy;
    };
    const Row rows[] = {
        {kRot0, kMaskAll, false, S::NONE},        {kRot0, kMaskNone, false, S::NONE},
        {kRot180, kMaskAll, false, S::HARDWARE},  {kRot180, kMask0180, false, S::HARDWARE},
        {kRot180, kMaskPi3b, false, S::HARDWARE}, {kRot180, kMask0Only, false, S::SOFTWARE},
        {kRot180, kMaskNone, false, S::SOFTWARE}, {kRot90, kMaskAll, false, S::SOFTWARE},
        {kRot90, kRot90, false, S::SOFTWARE},     {kRot90, kMaskPi3b, false, S::SOFTWARE},
        {kRot90, kMask0180, false, S::SOFTWARE},  {kRot90, kMaskNone, false, S::SOFTWARE},
        {kRot270, kMaskAll, false, S::SOFTWARE},  {kRot270, kRot270, false, S::SOFTWARE},
        {kRot0, kMaskNone, true, S::NONE},        {kRot90, kMaskNone, true, S::GPU},
        {kRot180, kMask0Only, true, S::GPU},      {kRot270, kMask0180, true, S::GPU},
    };
    for (const Row& row : rows) {
        CAPTURE(row.angle, row.mask, row.egl);
        CHECK(choose_drm_rotation_strategy(row.angle, row.mask, row.egl) == row.strategy);
    }
}

TEST_CASE("each DRM rotation strategy sets LVGL's rotation and render mode",
          "[display][drm][rotation][egl]") {
    // The plane rotating and LVGL rotating too applies the transform twice (#1275). The
    // dumb-buffer flush reads LVGL's angle to reverse the pixels, which needs a full frame.
    struct Row {
        DrmRotationStrategy strategy;
        LvglRotationAction action;
        bool full_render;
    };
    const Row rows[] = {
        {DrmRotationStrategy::NONE, LvglRotationAction::CLEAR_TO_ZERO, false},
        {DrmRotationStrategy::HARDWARE, LvglRotationAction::CLEAR_TO_ZERO, false},
        {DrmRotationStrategy::SOFTWARE, LvglRotationAction::APPLY_REQUESTED, true},
        {DrmRotationStrategy::GPU, LvglRotationAction::APPLY_REQUESTED, false},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.strategy));
        CHECK(lvgl_rotation_action_for(row.strategy) == row.action);
        CHECK(drm_rotation_needs_full_render(row.strategy) == row.full_render);
    }
}

TEST_CASE("The plane transform composes over an affine placed in panel space",
          "[display][drm][rotation][touch-calibration]") {
    // DisplayBackendDRM chains the plane transform P over the calibration
    // wrapper, which places a logical-space affine A on the panel-space sample
    // it is handed. Composed that way a sample lands at A(P(raw)), the frame the
    // wizard solved A in. Composed the other way A runs on a sample P already
    // turned, and a translation lands doubled and mirrored.
    static constexpr int32_t kPanelW = 800;
    static constexpr int32_t kPanelH = 480;
    static constexpr int kPlaneDegrees = 180;

    helix::TouchCalibration cal;
    cal.valid = true;
    cal.c = 12.0f; // a = e = 1 and b = d = 0: a pure translation
    cal.f = -7.0f;
    // The wizard stamps display_rotation_degrees(), which is the plane's angle.
    cal.capture_rotation = kPlaneDegrees;

    const helix::Point raw{100, 50};

    const auto plane = [](helix::Point p) {
        const PointerXY turned =
            rotate_pointer_for_plane({p.x, p.y}, kPlaneDegrees, kPanelW, kPanelH);
        return helix::Point{turned.x, turned.y};
    };
    const auto calibrate = [&cal](helix::Point p) {
        return helix::apply_calibration_in_panel_space(cal, p, cal.capture_rotation, kPanelW,
                                                       kPanelH);
    };

    const helix::Point expected = helix::transform_point(cal, plane(raw), kPanelW - 1, kPanelH - 1);
    // Inside the panel on both axes, so no clamp can hide the translation.
    REQUIRE(expected.x == 799 - 100 + 12);
    REQUIRE(expected.y == 479 - 50 - 7);

    const helix::Point hook_over_calibration = plane(calibrate(raw));
    CHECK(hook_over_calibration.x == expected.x);
    CHECK(hook_over_calibration.y == expected.y);

    const helix::Point calibration_over_hook = calibrate(plane(raw));
    CHECK(calibration_over_hook.x == expected.x - 2 * 12);
    CHECK(calibration_over_hook.y == expected.y + 2 * 7);
}
