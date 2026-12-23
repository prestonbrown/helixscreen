// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_display.h"
#include "ui_test_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "config.h"
#include "display_backend.h"
#include "display_settings_manager.h"
#include "rotation_probe.h"
#include "screensaver_registry.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"

// The touch pipeline's rotation answer comes from the live backend
//
// A scanout plane that owns the angle leaves lv_display_get_rotation() describing
// something other than the picture on screen, so display_rotation_degrees() asks
// the backend that applied the rotation (#1275, #1394).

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

// Screen rotation setting: persistence, validation, and the settings row

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture,
                 "DisplayRotation: a value that is no quarter turn is refused, and reads as 0",
                 "[display_settings][rotation]") {
    Config* config = Config::get_instance();
    auto& dsm = DisplaySettingsManager::instance();
    for (int bad : {45, -90, 360, 1, 271, 12345}) {
        CAPTURE(bad);
        dsm.set_display_rotation(180);
        CHECK_FALSE(dsm.set_display_rotation(bad));
        CHECK(config->get<int>("/display/rotate", -1) == 180);
        // Hand-edited settings.json: the getter reports what the screen really does.
        config->set<int>("/display/rotate", bad);
        CHECK(dsm.get_display_rotation() == 0);
    }
}

// Screen Orientation: the apps' live rotation policy (#1261, #2122)

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ScreenOrientation: the row shows only in the apps and follows the setting",
                 "[display_settings][runtime-rotation][ui]") {
    auto& dsm = DisplaySettingsManager::instance();
    lv_subject_t* is_app = lv_xml_get_subject(nullptr, "settings_is_sandboxed_app");
    REQUIRE(is_app != nullptr);
    const int was_app = lv_subject_get_int(is_app);

    helix::settings::get_display_settings_overlay().register_callbacks();
    lv_subject_set_int(is_app, 1);
    lv_obj_t* overlay = static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "settings_display_overlay", nullptr));
    REQUIRE(overlay != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(overlay, "row_screen_orientation");
    REQUIRE(row != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(row));

    lv_obj_t* dropdown = lv_obj_find_by_name(row, "dropdown");
    REQUIRE(dropdown != nullptr);
    dsm.set_screen_orientation(0);
    CHECK(lv_dropdown_get_selected(dropdown) == 0);

    // Choosing Portrait in the dropdown stores it.
    lv_dropdown_set_selected(dropdown, 2);
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(dsm.get_screen_orientation() == 2);

    // A stored choice shows in the dropdown.
    dsm.set_screen_orientation(1);
    CHECK(lv_dropdown_get_selected(dropdown) == 1);

    lv_subject_set_int(is_app, 0);
    CHECK(lv_obj_is_hidden(row));

    dsm.set_screen_orientation(0);
    lv_subject_set_int(is_app, was_app);
    lv_obj_delete(overlay);
}

// The rows follow their subjects from XML; nothing in C++ hides them. Without a dimmable
// backlight the dim-timeout row also tracks the screensaver choice live.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "DimRow: the dim and screensaver rows follow their subjects and the saver choice",
                 "[display_settings][dim_row][ui]") {
    lv_subject_t* kind = lv_xml_get_subject(nullptr, "settings_dim_row_kind");
    lv_subject_t* has_saver = lv_xml_get_subject(nullptr, "settings_has_screensaver");
    lv_subject_t* type = lv_xml_get_subject(nullptr, "settings_screensaver_type");
    REQUIRE(kind != nullptr);
    REQUIRE(has_saver != nullptr);
    REQUIRE(type != nullptr);

    helix::settings::DisplaySettingsOverlay overlay;
    lv_obj_t* root = overlay.create(lv_screen_active());
    REQUIRE(root != nullptr);
    lv_obj_t* dim = lv_obj_find_by_name(root, "row_display_dim");
    lv_obj_t* saver_after = lv_obj_find_by_name(root, "row_screensaver_after");
    lv_obj_t* picker = lv_obj_find_by_name(root, "row_screensaver");
    lv_obj_t* test_btn = lv_obj_find_by_name(root, "container_test_screensaver");
    REQUIRE(dim != nullptr);
    REQUIRE(saver_after != nullptr);
    REQUIRE(picker != nullptr);
    REQUIRE(test_btn != nullptr);

    using Kind = DisplaySettingsManager::DimRowKind;
    const int kind_before = lv_subject_get_int(kind);
    for (Kind k : {Kind::Hidden, Kind::ScreenDim, Kind::ScreensaverAfter}) {
        CAPTURE(static_cast<int>(k));
        lv_subject_set_int(kind, static_cast<int>(k));
        CHECK(lv_obj_is_hidden(dim) == (k != Kind::ScreenDim));
        CHECK(lv_obj_is_hidden(saver_after) == (k != Kind::ScreensaverAfter));
    }
    lv_subject_set_int(kind, kind_before);

    const int has_before = lv_subject_get_int(has_saver);
    const int type_before = lv_subject_get_int(type);
    for (int on : {0, 1}) {
        lv_subject_set_int(has_saver, on);
        lv_subject_set_int(type, on * 2);
        CHECK(lv_obj_is_hidden(picker) == (on == 0));
        CHECK(lv_obj_is_hidden(test_btn) == (on == 0));
    }
    lv_subject_set_int(has_saver, has_before);
    lv_subject_set_int(type, type_before);

#if HELIX_ENABLE_SCREENSAVER
    DisplaySettingsManager& mgr = DisplaySettingsManager::instance();
    REQUIRE_FALSE(mgr.has_dimming_control());
    Config* config = Config::get_instance();
    const std::string stored_name = config->get<std::string>("/display/screensaver_type", "");
    const int saver_before = mgr.get_screensaver_type();
    const int stored_dim = mgr.get_display_dim_sec();
    const int stored_sleep = mgr.get_display_sleep_sec();

    mgr.set_screensaver_type(static_cast<int>(ScreensaverType::STARFIELD));
    CHECK_FALSE(lv_obj_is_hidden(saver_after));
    CHECK(lv_obj_is_hidden(dim));

    mgr.set_screensaver_type(static_cast<int>(ScreensaverType::OFF));
    CHECK(lv_obj_is_hidden(saver_after));
    CHECK(lv_obj_is_hidden(dim));

    // The first saver after Off, with the timeout on Never, seeds the default timeout,
    // and the open overlay's row shows it at once.
    mgr.set_display_dim_sec(0);
    overlay.init_screensaver_dropdown();
    lv_obj_t* after_dropdown = lv_obj_find_by_name(saver_after, "dropdown");
    REQUIRE(after_dropdown != nullptr);
    overlay.handle_screensaver_changed(1);
    REQUIRE(mgr.get_screensaver_type() != static_cast<int>(ScreensaverType::OFF));
    CHECK(mgr.get_display_dim_sec() == DisplaySettingsManager::kDefaultDimSec);
    CHECK(lv_dropdown_get_selected(after_dropdown) ==
          static_cast<uint32_t>(DisplaySettingsManager::dim_seconds_to_index(
              DisplaySettingsManager::kDefaultDimSec)));

    mgr.set_screensaver_type(saver_before);
    mgr.set_display_dim_sec(stored_dim);
    mgr.set_display_sleep_sec(stored_sleep);
    if (stored_name.empty()) {
        config->get_json("/display").erase("screensaver_type");
    } else {
        config->set<std::string>("/display/screensaver_type", stored_name);
    }
#endif
    lv_obj_delete(root);
}
