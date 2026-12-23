// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_backend_fallback.cpp
 * @brief Backend selection, the fbdev fallback, and the rotation a start uses
 */

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_board.h"
#include "../test_helpers/scoped_env.h"
#include "core/file_io.h"
#include "display_backend.h"

#include "../catch_amalgamated.hpp"

namespace {

class MockBackend : public DisplayBackend {
  public:
    explicit MockBackend(DisplayBackendType type) : type_(type) {}
    lv_display_t* create_display(int, int) override {
        return nullptr;
    }
    lv_indev_t* create_input_pointer() override {
        return nullptr;
    }
    DisplayBackendType type() const override {
        return type_;
    }
    const char* name() const override {
        return "MockBackend";
    }
    bool is_available() const override {
        return true;
    }

  private:
    DisplayBackendType type_;
};

/// Stands for a display that was made; only its address matters.
lv_display_t* made_display() {
    static int sentinel = 0;
    return reinterpret_cast<lv_display_t*>(&sentinel);
}

} // namespace

// The predicate DisplayManager::init() branches on; init() itself opens real devices.
TEST_CASE("only a backend that made no display and is not fbdev falls back to fbdev",
          "[display][fallback][crash_hardening]") {
    lv_display_t* const made = made_display();
    struct Row {
        const char* name;
        DisplayBackendType type;
        lv_display_t* display;
        bool fallback;
    };
    const Row rows[] = {
        {"DRM failed", DisplayBackendType::DRM, nullptr, true},
        {"fbdev has nothing further to fall back to", DisplayBackendType::FBDEV, nullptr, false},
        // Only fbdev is excluded; on a desktop the fbdev attempt is simply unavailable.
        {"SDL failed", DisplayBackendType::SDL, nullptr, true},
        {"DRM succeeded", DisplayBackendType::DRM, made, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const MockBackend backend(row.type);
        CHECK(DisplayBackend::should_try_fbdev_fallback(&backend, row.display) == row.fallback);
    }
}

// DRM Auto-Detection Fallback Tests
// When no suitable DRM device exists, auto_detect_drm_device() returns empty
// and is_available() rejects it, allowing create_auto() to fall through to fbdev.

#ifdef HELIX_DISPLAY_DRM
#include "display_backend_drm.h"

// init() skips create_display() on an unavailable DRM backend and goes on to fbdev.
TEST_CASE("DRM backend: no usable device reports unavailable", "[display][drm][crash_hardening]") {
    for (const char* device : {"", "/dev/dri/card99"}) {
        CAPTURE(device);
        DisplayBackendDRM backend(device);
        CHECK_FALSE(backend.is_available());
        CHECK(DisplayBackend::should_try_fbdev_fallback(&backend, nullptr));
    }
}

#endif // HELIX_DISPLAY_DRM

TEST_CASE("HELIX_DISPLAY_BACKEND names a display path", "[display][fallback]") {
    CHECK(helix::parse_forced_display_backend(nullptr) == helix::ForcedDisplayBackend::None);
    CHECK(helix::parse_forced_display_backend("drm") == helix::ForcedDisplayBackend::Drm);
    // The launcher's EGL rung: the same binary, presenting through EGL.
    CHECK(helix::parse_forced_display_backend("egl") == helix::ForcedDisplayBackend::DrmEgl);
    CHECK(helix::parse_forced_display_backend("fbdev") == helix::ForcedDisplayBackend::Fbdev);
    CHECK(helix::parse_forced_display_backend("fb") == helix::ForcedDisplayBackend::Fbdev);
    CHECK(helix::parse_forced_display_backend("sdl") == helix::ForcedDisplayBackend::Sdl);
    CHECK(helix::parse_forced_display_backend("") == helix::ForcedDisplayBackend::Unknown);
    CHECK(helix::parse_forced_display_backend("EGL") == helix::ForcedDisplayBackend::Unknown);
    CHECK(helix::parse_forced_display_backend("drm ") == helix::ForcedDisplayBackend::Unknown);
}

TEST_CASE("The watchdog's splash decision: DRM owns the panel only when it is available",
          "[display][fallback]") {
    using helix::drm_will_own_panel;
    using helix::ForcedDisplayBackend;
    // Both DRM presentation paths skip the fbdev splash when DRM is usable.
    CHECK(drm_will_own_panel(ForcedDisplayBackend::Drm, true));
    CHECK(drm_will_own_panel(ForcedDisplayBackend::DrmEgl, true));
    CHECK(drm_will_own_panel(ForcedDisplayBackend::None, true));
    CHECK(drm_will_own_panel(ForcedDisplayBackend::Unknown, true));
    // A forced drm or egl rung without DRM falls back to fbdev, which needs the splash.
    CHECK_FALSE(drm_will_own_panel(ForcedDisplayBackend::Drm, false));
    CHECK_FALSE(drm_will_own_panel(ForcedDisplayBackend::DrmEgl, false));
    CHECK_FALSE(drm_will_own_panel(ForcedDisplayBackend::None, false));
    // fbdev and SDL never present through DRM.
    CHECK_FALSE(drm_will_own_panel(ForcedDisplayBackend::Fbdev, true));
    CHECK_FALSE(drm_will_own_panel(ForcedDisplayBackend::Sdl, true));
}

TEST_CASE("create_auto takes HELIX_DISPLAY_BACKEND=egl as the EGL rung, not an unknown value",
          "[display][fallback]") {
    // This build has no EGL presentation path, so the forced rung is declined
    // by name and auto-detection takes over, which must not read as a typo.
    helix::ScopedEnv backend("HELIX_DISPLAY_BACKEND", "egl");
    helix::LogCapture log;
    auto chosen = DisplayBackend::create_auto();

    CHECK(log.count_containing("EGL presentation forced but not compiled in") == 1);
    CHECK(log.count_containing("Unknown HELIX_DISPLAY_BACKEND value") == 0);
#ifdef HELIX_DISPLAY_SDL
    REQUIRE(chosen != nullptr);
    CHECK(chosen->type() == DisplayBackendType::SDL);
#endif
}

TEST_CASE("create_auto reports a value it does not know", "[display][fallback]") {
    helix::ScopedEnv backend("HELIX_DISPLAY_BACKEND", "gpu");
    helix::LogCapture log;
    auto chosen = DisplayBackend::create_auto();

    CHECK(log.count_containing("Unknown HELIX_DISPLAY_BACKEND value: gpu") == 1);
    CHECK(log.count_containing("EGL presentation forced") == 0);
}

TEST_CASE("read_config_rotation takes the first \"rotate\": <digits> in settings.json",
          "[display][rotation]") {
    helix::ConfigDirGuard guard("rotation_scan");
    const std::string settings = (guard.dir / "settings.json").string();
    auto rotation_for = [&](const std::string& json) {
        REQUIRE(helix::text_io::write_file(settings, json));
        return read_config_rotation(-1);
    };

    CHECK(rotation_for(R"({"display": {"rotate": 90}})") == 90);
    CHECK(rotation_for(R"({"display":{"rotate":180}})") == 180);
    CHECK(rotation_for("{\"display\": {\"rotate\"\n :\t270}}") == 270);
    // A "rotate" key without a number does not stop the search.
    CHECK(rotation_for(R"({"a": {"rotate": "x"}, "display": {"rotate": 90}})") == 90);
    // Digits with no colon before them are not a value.
    CHECK(rotation_for(R"({"rotate" 45, "display": {"rotate": 180}})") == 180);
    // A number that is not a quarter turn means no rotation.
    CHECK(rotation_for(R"({"display": {"rotate": 45}})") == 0);
    // No key: the caller's default.
    CHECK(rotation_for(R"({"display": {}})") == -1);
}

TEST_CASE("settings reads return the first value that parses, then try the legacy file",
          "[display][rotation]") {
    helix::ConfigDirGuard guard("settings_scan");
    const std::string settings = (guard.dir / "settings.json").string();
    const std::string legacy = (guard.dir / "helixconfig.json").string();

    REQUIRE(helix::text_io::write_file(settings, R"({"brightness": 75, "dark_mode" : false})"));
    CHECK(helix::read_settings_int("brightness") == 75);
    CHECK(helix::read_settings_scalar("dark_mode") == "false");
    CHECK_FALSE(helix::read_settings_scalar("auto_restart_sec").has_value());

    // A key settings.json lacks is looked up in the legacy file.
    REQUIRE(helix::text_io::write_file(legacy, R"({"auto_restart_sec": 12})"));
    std::string from;
    CHECK(helix::read_settings_int("auto_restart_sec", &from) == 12);
    CHECK(from == legacy);

    // A string value is not a scalar token; a non-numeric token is not an int.
    REQUIRE(helix::text_io::write_file(settings, R"({"brightness": "80", "dark_mode": true})"));
    CHECK_FALSE(helix::read_settings_int("brightness").has_value());
    CHECK_FALSE(helix::read_settings_int("dark_mode").has_value());

    // An occurrence whose value does not parse is passed over.
    REQUIRE(helix::text_io::write_file(
        settings, R"({"a": {"brightness": null, "dark_mode": null, "rotate": null},
                      "brightness": 60, "dark_mode": false, "rotate": 270})"));
    CHECK(helix::read_settings_int("brightness") == 60);
    CHECK(helix::read_settings_bool("dark_mode") == false);
    CHECK(read_config_rotation(-1) == 270);
}

TEST_CASE("standalone_rotation takes the CLI value, then the saved one, then the board's mount",
          "[display][rotation]") {
    helix::ConfigDirGuard guard("standalone_rotation");
    helix::test::ScopedBoard board(helix::board::Board::K1);
    helix::ScopedEnv no_force("HELIX_FORCE_ROTATION_PROBE", nullptr);
    struct Row {
        const char* name;
        const char* settings;
        int cli, width, height, want;
    };
    const Row rows[] = {
        {"CLI wins over saved", R"({"display": {"rotate": 180}})", 90, 480, 800, 90},
        {"saved", R"({"display": {"rotate": 180}})", 0, 480, 800, 180},
        {"a saved 0 wins over the mount", R"({"display": {"rotate": 0}})", 0, 480, 800, 0},
        {"first boot: the K1 mount", R"({"display": {}})", 0, 480, 800, 270},
        {"another framebuffer: no mount", R"({"display": {}})", 0, 800, 480, 0},
        {"CLI wins over the mount", R"({"display": {}})", 90, 480, 800, 90},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        REQUIRE(helix::text_io::write_file((guard.dir / "settings.json").string(), row.settings));
        CHECK(helix::standalone_rotation(row.cli, row.width, row.height) == row.want);
    }
}

TEST_CASE("first_boot_board_mount applies only a board's known panel, unprompted",
          "[display][rotation]") {
    using helix::board::Board;
    struct Row {
        const char* name;
        Board board;
        const char* force_probe; // HELIX_FORCE_ROTATION_PROBE
        int kernel_orientation, width, height, mount;
    };
    const Row rows[] = {
        {"K1", Board::K1, nullptr, -1, 480, 800, 270},
        {"a forced probe skips the mount", Board::K1, "1", -1, 480, 800, -1},
        {"kernel orientation Normal", Board::K1, nullptr, 0, 480, 800, -1},
        {"kernel orientation 90", Board::K1, nullptr, 90, 480, 800, -1},
        {"Creator 5", Board::Creator5, nullptr, -1, 480, 800, 90},
        {"Creator 5 Pro", Board::Creator5Pro, nullptr, -1, 480, 800, 90},
        {"Creator 5, another framebuffer", Board::Creator5, nullptr, -1, 800, 480, -1},
        {"AD5X, landscape", Board::Ad5x, nullptr, -1, 800, 480, -1},
        {"AD5X, portrait", Board::Ad5x, nullptr, -1, 480, 800, -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::test::ScopedBoard board(row.board);
        helix::ScopedEnv force("HELIX_FORCE_ROTATION_PROBE", row.force_probe);
        CHECK(helix::first_boot_board_mount(row.kernel_orientation, row.width, row.height) ==
              row.mount);
    }
}

// The kernel's panel_orientation has to reach DisplayManager::init() as the
// startup rotation: the backends gate the stored touch range and calibration on
// the display's rotation inside create_input_pointer(), so a rotation applied
// after init() leaves a range fit to the unrotated frame
// (prestonbrown/helixscreen#1428).
TEST_CASE("startup_rotation hands a first-boot panel_orientation to display init",
          "[display][rotation]") {
    struct Row {
        int requested;
        bool first_boot;
        int kernel, want;
    };
    const Row rows[] = {
        {0, true, 90, 90},    {0, true, 270, 270},   // first boot adopts the kernel's
        {180, true, 90, 180}, {180, false, 90, 180}, // an explicit request wins
        {0, false, 90, 0},                           // already probed: ignored
        {0, true, -1, 0},     {0, true, 0, 0},       // none, or Normal
    };
    for (const Row& row : rows) {
        CAPTURE(row.requested, row.first_boot, row.kernel);
        CHECK(helix::startup_rotation(row.requested, row.first_boot, row.kernel) == row.want);
    }
}
