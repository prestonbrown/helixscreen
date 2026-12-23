// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "config.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "runtime_config.h"
#include "settings_manager.h"
#include "timezone_env.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// An explicit render-mode pick is a clear "retry GPU features" signal, so it must
// clear BOTH persistent crash-loop blocks (3D GLES viewer + 2D backdrop blur) so
// a user isn't stuck on the CPU paths forever after one prior driver crash.
TEST_CASE_METHOD(
    LVGLTestFixture,
    "DisplaySettingsManager set_gcode_render_mode clears GPU crash-loop blocks on a new mode",
    "[display_settings]") {
    DisplaySettingsManager::instance().init_subjects();
    DisplaySettingsManager::instance().set_gcode_render_mode(0);

    Config* config = Config::get_instance();
    config->set<bool>("/display/gpu_3d_blocked", true);
    config->set<bool>("/display/gpu_blur_blocked", true);

    // The mode in use set again is no pick: the blocks stay.
    DisplaySettingsManager::instance().set_gcode_render_mode(0);
    CHECK(config->get<bool>("/display/gpu_3d_blocked", false) == true);
    CHECK(config->get<bool>("/display/gpu_blur_blocked", false) == true);

    DisplaySettingsManager::instance().set_gcode_render_mode(1);

    REQUIRE(config->get<bool>("/display/gpu_3d_blocked", true) == false);
    REQUIRE(config->get<bool>("/display/gpu_blur_blocked", true) == false);

    DisplaySettingsManager::instance().deinit_subjects();
}

namespace {

// Restores /display/timezone, the process TZ and the subjects around a test.
struct TimezoneSettingScope {
    Config* config = Config::get_instance();
    std::optional<nlohmann::json> stored;
    std::optional<std::string> saved_tz;

    TimezoneSettingScope() {
        config->set<int>("/display/sleep_sec", 1200); // makes sure the /display group exists
        if (const nlohmann::json* node = config->try_get_json("/display/timezone")) {
            stored = *node;
        }
        if (const char* tz = std::getenv("TZ")) {
            saved_tz = tz;
        }
        helix::timezone_env::reset_probe_state();
    }
    void erase_setting() {
        config->get_json("/display").erase("timezone");
    }
    ~TimezoneSettingScope() {
        if (stored) {
            config->set<nlohmann::json>("/display/timezone", *stored);
        } else {
            erase_setting();
        }
        helix::timezone_env::reset_probe_state();
        if (saved_tz) {
            ::setenv("TZ", saved_tz->c_str(), 1);
        }
        ::tzset();
        DisplaySettingsManager::instance().deinit_subjects();
        DisplaySettingsManager::instance().init_subjects();
    }
};

std::string env_tz() {
    const char* tz = std::getenv("TZ");
    return tz ? tz : "<unset>";
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "an unpicked timezone follows the system zone",
                 "[display_settings][timezone]") {
    REQUIRE(DisplaySettingsManager::kSystemTimezoneAvailable);
    TimezoneSettingScope scope;
    DisplaySettingsManager& mgr = DisplaySettingsManager::instance();
    ::setenv("TZ", "EST5EDT", 1); // the zone the host gave the process
    scope.erase_setting();
    mgr.deinit_subjects();
    mgr.init_subjects();

    SECTION("startup leaves the process zone alone and the row reads System") {
        CHECK(env_tz() == "EST5EDT");
        CHECK(mgr.get_timezone().empty());
        CHECK(mgr.get_timezone_index() == 0);
        CHECK(DisplaySettingsManager::get_timezone_options().rfind(lv_tr("System"), 0) == 0);
        CHECK_FALSE(scope.config->exists("/display/timezone"));
    }

    SECTION("an explicit UTC is a pick, not the system zone") {
        mgr.set_timezone("UTC");
        CHECK(env_tz() == "UTC");
        CHECK(mgr.get_timezone() == "UTC");
        CHECK(mgr.get_timezone_index() != 0);
        CHECK(scope.config->get<std::string>("/display/timezone", "") == "UTC");
    }

    SECTION("choosing System again restores the host zone and forgets the pick") {
        mgr.set_timezone("Asia/Tokyo");
        CHECK(env_tz() == "Asia/Tokyo");
        mgr.set_timezone_by_index(0);
        CHECK(env_tz() == "EST5EDT");
        CHECK(mgr.get_timezone().empty());
        CHECK_FALSE(scope.config->exists("/display/timezone"));
    }

    SECTION("the startup apply follows the same rule") {
        helix::timezone_env::reset_probe_state();
        ::setenv("TZ", "JST-9", 1);
        CHECK(DisplaySettingsManager::apply_configured_timezone() == 0);
        CHECK(env_tz() == "JST-9");
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a browser-reported zone is adopted only while none is picked",
                 "[display_settings][timezone]") {
    TimezoneSettingScope scope;
    DisplaySettingsManager& mgr = DisplaySettingsManager::instance();

    SECTION("unpicked: the matched zone is applied and saved") {
        scope.erase_setting();
        mgr.deinit_subjects();
        mgr.init_subjects();
        mgr.adopt_timezone_if_unset("America/Toronto", -300, -240);
        CHECK(mgr.get_timezone() == "America/New_York");
        CHECK(env_tz() == "America/New_York");
        CHECK(scope.config->get<std::string>("/display/timezone", "") == "America/New_York");
    }
    SECTION("an existing pick wins") {
        mgr.set_timezone("Asia/Tokyo");
        mgr.adopt_timezone_if_unset("America/Toronto", -300, -240);
        CHECK(mgr.get_timezone() == "Asia/Tokyo");
        CHECK(scope.config->get<std::string>("/display/timezone", "") == "Asia/Tokyo");
    }
    SECTION("an unmatched zone changes nothing") {
        scope.erase_setting();
        mgr.deinit_subjects();
        mgr.init_subjects();
        mgr.adopt_timezone_if_unset("Mars/Olympus_Mons", 17, 17);
        CHECK(mgr.get_timezone().empty());
        CHECK_FALSE(scope.config->exists("/display/timezone"));
    }
}

#if HELIX_ENABLE_SCREENSAVER

namespace {

// Puts the screensaver keys back and re-derives the live subject from them: a later
// init_subjects() without a deinit is a no-op while subjects are up.
struct ScreensaverKeysScope {
    static constexpr const char* kKeys[2] = {"screensaver_type", "screensaver_enabled"};
    Config* config = Config::get_instance();
    std::optional<nlohmann::json> stored[2];

    ScreensaverKeysScope() {
        config->set<int>("/display/sleep_sec", 1200); // makes sure the /display group exists
        for (int i = 0; i < 2; ++i) {
            if (const nlohmann::json* node =
                    config->try_get_json(std::string("/display/") + kKeys[i])) {
                stored[i] = *node;
            }
        }
    }
    ~ScreensaverKeysScope() {
        for (int i = 0; i < 2; ++i) {
            if (stored[i]) {
                config->set<nlohmann::json>(std::string("/display/") + kKeys[i], *stored[i]);
            } else {
                config->get_json("/display").erase(kKeys[i]);
            }
        }
        DisplaySettingsManager::instance().deinit_subjects();
        DisplaySettingsManager::instance().init_subjects();
    }
};

} // namespace

#endif // HELIX_ENABLE_SCREENSAVER
