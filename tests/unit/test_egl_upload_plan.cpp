// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The EGL DRM flush decides per flushed area whether the display texture gets that
// area, the whole buffer, or nothing. The driver itself only builds for the EGL
// binary; the decision is a header both it and this test include.
//
// TEST_MIRROR_OK: exercises patches/lvgl-egl-partial-upload.patch. The code under test is
// LVGL C that the EGL driver includes, which cannot include a header of ours.

#include "drivers/display/drm/lv_linux_drm_egl_upload.h"

#include "../catch_amalgamated.hpp"

namespace {

constexpr unsigned int kTexture = 7;
constexpr int32_t W = 800;
constexpr int32_t H = 480;

lv_area_t rect(int32_t x1, int32_t y1, int32_t x2, int32_t y2) {
    lv_area_t a;
    a.x1 = x1;
    a.y1 = y1;
    a.x2 = x2;
    a.y2 = y2;
    return a;
}

/// Partial upload on, and kTexture already filled at W x H.
lv_linux_drm_egl_upload_state_t filled_state() {
    lv_linux_drm_egl_upload_state_t s{};
    s.partial = true;
    lv_linux_drm_egl_upload_filled(&s, kTexture, W, H);
    return s;
}

lv_linux_drm_egl_upload_t plan(const lv_linux_drm_egl_upload_state_t& s, bool last,
                               const lv_area_t& area, lv_area_t* clipped = nullptr,
                               unsigned int texture = kTexture, int32_t w = W, int32_t h = H,
                               bool in_place = true) {
    lv_area_t scratch = rect(-1, -1, -1, -1);
    return lv_linux_drm_egl_upload_plan(&s, texture, w, h, in_place, last, &area,
                                        clipped ? clipped : &scratch);
}

} // namespace

TEST_CASE("EGL upload: what each flush sends", "[display][egl_upload]") {
    constexpr auto kNone = LV_LINUX_DRM_EGL_UPLOAD_NONE;
    constexpr auto kArea = LV_LINUX_DRM_EGL_UPLOAD_AREA;
    constexpr auto kFull = LV_LINUX_DRM_EGL_UPLOAD_FULL;
    enum class State { Off, Unfilled, Filled };
    struct Row {
        const char* name;
        State state;
        unsigned int texture;
        int32_t width;
        int32_t height;
        bool in_place;
        lv_linux_drm_egl_upload_t early; ///< a flush that is not the last
        lv_linux_drm_egl_upload_t last;
    };
    const Row rows[] = {
        {"partial upload off", State::Off, kTexture, W, H, true, kNone, kFull},
        {"never filled", State::Unfilled, kTexture, W, H, true, kNone, kFull},
        {"filled", State::Filled, kTexture, W, H, true, kArea, kArea},
        {"new texture", State::Filled, kTexture + 1, W, H, true, kNone, kFull},
        {"new width", State::Filled, kTexture, W + 1, H, true, kNone, kFull},
        {"new height", State::Filled, kTexture, W, H + 1, true, kNone, kFull},
        {"areas not at display coordinates", State::Filled, kTexture, W, H, false, kNone, kFull},
    };
    const lv_area_t area = rect(10, 10, 20, 20);
    for (const Row& row : rows) {
        INFO(row.name);
        lv_linux_drm_egl_upload_state_t s = filled_state();
        if (row.state == State::Unfilled) {
            s = {};
        }
        s.partial = row.state != State::Off;
        CHECK(plan(s, false, area, nullptr, row.texture, row.width, row.height, row.in_place) ==
              row.early);
        CHECK(plan(s, true, area, nullptr, row.texture, row.width, row.height, row.in_place) ==
              row.last);
    }
}

TEST_CASE("EGL upload: a requested full upload waits for the last flush and happens once",
          "[display][egl_upload]") {
    lv_linux_drm_egl_upload_state_t s = filled_state();
    const lv_area_t area = rect(10, 10, 20, 20);
    s.full_pending = true;

    CHECK(plan(s, false, area) == LV_LINUX_DRM_EGL_UPLOAD_NONE);
    REQUIRE(plan(s, true, area) == LV_LINUX_DRM_EGL_UPLOAD_FULL);

    lv_linux_drm_egl_upload_filled(&s, kTexture, W, H);
    CHECK_FALSE(s.full_pending);
    CHECK(plan(s, true, area) == LV_LINUX_DRM_EGL_UPLOAD_AREA);
}

TEST_CASE("EGL upload: a flushed area is clipped to the texture", "[display][egl_upload]") {
    struct Row {
        lv_area_t area;
        bool sent;
        lv_area_t clipped;
    };
    const Row rows[] = {
        {rect(100, 40, 299, 79), true, rect(100, 40, 299, 79)},
        {rect(-5, -3, 40, 30), true, rect(0, 0, 40, 30)},
        {rect(W - 10, H - 4, W + 50, H + 9), true, rect(W - 10, H - 4, W - 1, H - 1)},
        {rect(W, 0, W + 10, 10), false, {}},
        {rect(0, H, 10, H + 10), false, {}},
        {rect(-20, 0, -1, 10), false, {}},
        {rect(0, -20, 10, -1), false, {}},
    };
    const lv_linux_drm_egl_upload_state_t s = filled_state();
    for (const Row& row : rows) {
        CAPTURE(row.area.x1, row.area.y1, row.area.x2, row.area.y2);
        lv_area_t clipped = rect(0, 0, 0, 0);
        REQUIRE(plan(s, false, row.area, &clipped) ==
                (row.sent ? LV_LINUX_DRM_EGL_UPLOAD_AREA : LV_LINUX_DRM_EGL_UPLOAD_NONE));
        if (row.sent) {
            CHECK(clipped.x1 == row.clipped.x1);
            CHECK(clipped.y1 == row.clipped.y1);
            CHECK(clipped.x2 == row.clipped.x2);
            CHECK(clipped.y2 == row.clipped.y2);
        }
    }
}

TEST_CASE("EGL upload: only a direct-mode buffer without matrix rotation holds areas in place",
          "[display][egl_upload][rotation][egl]") {
    // Direct mode draws the whole frame at the texture's size and the presentation pass turns
    // it, so a display rotation does not move a flushed area. Matrix rotation draws at the
    // original resolution, which is not the texture's.
    CHECK(lv_linux_drm_egl_upload_in_place(LV_DISPLAY_RENDER_MODE_DIRECT, false));

    CHECK_FALSE(lv_linux_drm_egl_upload_in_place(LV_DISPLAY_RENDER_MODE_DIRECT, true));
    CHECK_FALSE(lv_linux_drm_egl_upload_in_place(LV_DISPLAY_RENDER_MODE_FULL, false));
    CHECK_FALSE(lv_linux_drm_egl_upload_in_place(LV_DISPLAY_RENDER_MODE_PARTIAL, false));
}

TEST_CASE("EGL upload: the buffer offset of an area, and what marks the texture filled",
          "[display][egl_upload]") {
    // A stride wider than width * pixel size tells a row step apart from a recomputed pitch.
    constexpr uint32_t kStride32 = W * 4 + 4;
    constexpr uint32_t kStride16 = W * 2 + 2;
    const lv_area_t both = rect(7, 2, 10, 10);
    CHECK(lv_linux_drm_egl_upload_first_byte(&both, kStride32, 4) == 2 * kStride32 + 7 * 4);
    CHECK(lv_linux_drm_egl_upload_first_byte(&both, kStride16, 2) == 2 * kStride16 + 7 * 2);

    lv_linux_drm_egl_upload_state_t s = filled_state();
    s.full_pending = true;
    lv_linux_drm_egl_upload_record(&s, LV_LINUX_DRM_EGL_UPLOAD_NONE, kTexture + 1, W + 1, H + 1);
    lv_linux_drm_egl_upload_record(&s, LV_LINUX_DRM_EGL_UPLOAD_AREA, kTexture + 1, W + 1, H + 1);
    CHECK(s.full_pending);
    CHECK(s.texture_id == kTexture);
    CHECK(s.width == W);
    CHECK(s.height == H);

    lv_linux_drm_egl_upload_record(&s, LV_LINUX_DRM_EGL_UPLOAD_FULL, kTexture + 1, W, H);
    CHECK_FALSE(s.full_pending);
    CHECK(s.texture_id == kTexture + 1);
}
