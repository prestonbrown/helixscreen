// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_rotation_source.cpp
 * @brief The touch pipeline's rotation answer comes from the live backend
 *
 * A scanout plane that owns the angle leaves lv_display_get_rotation() describing
 * something other than the picture on screen, so display_rotation_degrees() asks
 * the backend that applied the rotation (#1275, #1394).
 */

#include "../lvgl_test_fixture.h"
#include "display_backend.h"
#include "drm_rotation_strategy.h"

#include <array>

#include "../catch_amalgamated.hpp"

namespace {

/// A backend that reports whatever angle it was told to, independent of LVGL.
/// Registers itself as the live backend on construction, like every real one.
class FakeRotatedBackend : public DisplayBackend {
  public:
    explicit FakeRotatedBackend(int degrees) : degrees_(degrees) {}

    int applied_rotation_degrees(lv_display_t* /*disp*/ = nullptr) const override {
        return degrees_;
    }

    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    DisplayBackendType type() const override {
        return DisplayBackendType::FBDEV;
    }
    const char* name() const override {
        return "fake-rotated";
    }
    bool is_available() const override {
        return true;
    }

  private:
    int degrees_;
};

/// An angle LVGL is definitely not reporting right now.
int angle_lvgl_does_not_report() {
    return DisplayBackend::lvgl_rotation_degrees() == 90 ? 180 : 90;
}

/// A backend with nothing special to say about rotation: no override at all,
/// which is SDL's situation and the case the base default has to carry.
class FakePlainBackend : public DisplayBackend {
  public:
    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    DisplayBackendType type() const override {
        return DisplayBackendType::SDL;
    }
    const char* name() const override {
        return "fake-plain";
    }
    bool is_available() const override {
        return true;
    }
};

/// Put the display's rotation back: the fixture shares one display across the
/// whole binary, so a rotation left behind changes what later tests measure.
class ScopedRotation {
  public:
    ScopedRotation() : disp_(lv_display_get_default()), prev_(lv_display_get_rotation(disp_)) {}
    ~ScopedRotation() {
        lv_display_set_rotation(disp_, prev_);
    }

  private:
    lv_display_t* disp_;
    lv_display_rotation_t prev_;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "the live backend owns the applied rotation",
                 "[display][rotation]") {
    const int ambient = display_rotation_degrees();
    const int claimed = angle_lvgl_does_not_report();

    {
        FakeRotatedBackend backend(claimed);
        REQUIRE(display_rotation_degrees() == claimed);
        REQUIRE(display_rotation_degrees() != DisplayBackend::lvgl_rotation_degrees());
        REQUIRE(display_is_rotated());
    }

    // Gone with the backend, not left behind as a cached value.
    REQUIRE(display_rotation_degrees() == ambient);
}

TEST_CASE_METHOD(LVGLTestFixture, "a backend with no rotation override still rotates the display",
                 "[display][rotation]") {
    ScopedRotation restore;
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_0);

    FakePlainBackend backend;
    backend.set_display_rotation(disp, LV_DISPLAY_ROTATION_90, 800, 480);

    // DisplayManager no longer writes this itself, so a backend that overrides
    // nothing has to inherit a default that does.
    REQUIRE(lv_display_get_rotation(disp) == LV_DISPLAY_ROTATION_90);
    REQUIRE(display_rotation_degrees(disp) == 90);
}

// The plane transform has to be the one LVGL would have applied, or touch lands
// somewhere else depending on which device did the rotating. The unrotate
// transform has to be undone by LVGL's own.
TEST_CASE_METHOD(LVGLTestFixture, "the pointer transforms agree with LVGL's own rotation",
                 "[display][rotation]") {
    ScopedRotation restore;
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_0);
    const int32_t panel_w = lv_display_get_horizontal_resolution(disp);
    const int32_t panel_h = lv_display_get_vertical_resolution(disp);
    // A square display would hide a width and height used the wrong way round.
    REQUIRE(panel_w != panel_h);

    const auto corners = [](int32_t w, int32_t h) {
        return std::array<PointerXY, 5>{
            {{0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}, {w / 3, h / 4}}};
    };
    for (lv_display_rotation_t rot : {LV_DISPLAY_ROTATION_0, LV_DISPLAY_ROTATION_90,
                                      LV_DISPLAY_ROTATION_180, LV_DISPLAY_ROTATION_270}) {
        const int degrees = static_cast<int>(rot) * 90;
        lv_display_set_rotation(disp, rot);
        CAPTURE(degrees);
        for (PointerXY raw : corners(panel_w, panel_h)) {
            lv_point_t lvgl_point = {raw.x, raw.y};
            lv_display_rotate_point(disp, &lvgl_point);
            const PointerXY ours = rotate_pointer_for_plane(raw, degrees, panel_w, panel_h);
            CAPTURE(raw.x, raw.y);
            REQUIRE(ours.x == lvgl_point.x);
            REQUIRE(ours.y == lvgl_point.y);
        }
        for (PointerXY on_picture : corners(lv_display_get_horizontal_resolution(disp),
                                            lv_display_get_vertical_resolution(disp))) {
            const PointerXY handed =
                unrotate_pointer_for_display(on_picture, degrees, panel_w, panel_h);
            CAPTURE(on_picture.x, on_picture.y, handed.x, handed.y);
            // What LVGL reads has to be a point on the unrotated display.
            CHECK(handed.x >= 0);
            CHECK(handed.x < panel_w);
            CHECK(handed.y >= 0);
            CHECK(handed.y < panel_h);

            lv_point_t lvgl_point = {handed.x, handed.y};
            lv_display_rotate_point(disp, &lvgl_point);
            REQUIRE(lvgl_point.x == on_picture.x);
            REQUIRE(lvgl_point.y == on_picture.y);
        }
    }
}

namespace {

class StandaloneBackend : public DisplayBackend {
  public:
    StandaloneBackend(DisplayBackendType t, bool turns_it, bool available = true)
        : type_(t), turns_it_(turns_it), available_(available) {}

    lv_display_t* create_display(int w, int h) override {
        created = lv_display_create(w, h);
        return created;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    DisplayBackendType type() const override {
        return type_;
    }
    const char* name() const override {
        return "standalone";
    }
    bool is_available() const override {
        return available_;
    }
    bool supports_hardware_rotation(lv_display_rotation_t) const override {
        return turns_it_;
    }
    void set_display_rotation(lv_display_t*, lv_display_rotation_t r, int, int) override {
        applied = r;
        ++apply_calls;
    }

    lv_display_t* created = nullptr;
    lv_display_rotation_t applied = LV_DISPLAY_ROTATION_0;
    int apply_calls = 0;

  private:
    DisplayBackendType type_;
    bool turns_it_;
    bool available_;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a standalone screen is turned by DRM, or moves to fbdev",
                 "[display][rotation][crash_dialog]") {
    struct Row {
        const char* name;
        bool drm_turns_it;
        bool fbdev_available;
        int degrees;
        lv_display_rotation_t rotation;
        bool turned;
        bool moves_to_fbdev;
    };
    const Row rows[] = {
        {"DRM turns it", true, false, 90, LV_DISPLAY_ROTATION_90, true, false},
        {"DRM cannot, fbdev takes over", false, true, 270, LV_DISPLAY_ROTATION_270, true, true},
        {"no fbdev, stays unrotated", false, false, 90, LV_DISPLAY_ROTATION_0, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto owned = std::make_unique<StandaloneBackend>(DisplayBackendType::DRM, row.drm_turns_it);
        auto* drm = owned.get();
        std::unique_ptr<DisplayBackend> backend = std::move(owned);
        lv_display_t* display = backend->create_display(800, 480);
        lv_display_t* const before = display;
        StandaloneBackend* fb = nullptr;

        CHECK(helix::settle_standalone_rotation(backend, display, row.degrees, 800, 480, [&] {
                  auto next = std::make_unique<StandaloneBackend>(DisplayBackendType::FBDEV, false,
                                                                  row.fbdev_available);
                  fb = next.get();
                  return std::unique_ptr<DisplayBackend>(std::move(next));
              }) == row.turned);
        if (row.moves_to_fbdev) {
            REQUIRE(fb != nullptr);
            CHECK(backend.get() == fb);
            CHECK(display == fb->created);
            CHECK(fb->applied == row.rotation);
        } else {
            CHECK(backend.get() == drm);
            CHECK(display == before);
            CHECK(drm->applied == row.rotation);
            CHECK(drm->apply_calls == (row.turned ? 1 : 0));
        }
        lv_display_delete(display);
    }
}
