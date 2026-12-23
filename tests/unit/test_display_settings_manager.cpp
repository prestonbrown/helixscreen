// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/scoped_board.h"
#include "app_globals.h"
#include "config.h"
#include "display_settings_manager.h"
#include "gcode_preview_gate.h"
#include "gcode_preview_setup.h"
#include "gcode_render_mode_policy.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "runtime_config.h"
#include "screensaver_registry.h"
#include "settings_manager.h"
#include "timezone_env.h"
#include "translation_loader.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Pure policy: software-rotated displays (fbdev + rotation) repaint through a
// per-frame CPU rotate that makes transition animations jerky, so the DEFAULT
// for animations_enabled is forced off there regardless of platform tier
// (#986). Not-rotated displays follow the platform capability. This is only a
// default — an explicit user setting is applied ahead of it in init_subjects().
TEST_CASE("DisplaySettingsManager::animations_default policy", "[display_settings]") {
    // Software rotation forces the default off, even on a capable platform.
    REQUIRE(DisplaySettingsManager::animations_default(true, true) == false);
    REQUIRE(DisplaySettingsManager::animations_default(false, true) == false);
    // No software rotation: follow the platform capability verbatim.
    REQUIRE(DisplaySettingsManager::animations_default(true, false) == true);
    REQUIRE(DisplaySettingsManager::animations_default(false, false) == false);
}

// With a saver selected the dim timeout is what starts it, dimmable backlight or not, so
// the row carries that name; with neither a saver nor dimming, it would set nothing.
TEST_CASE("DisplaySettingsManager::dim_row_kind policy", "[display_settings]") {
    using Kind = DisplaySettingsManager::DimRowKind;
    CHECK(DisplaySettingsManager::dim_row_kind(true, true) == Kind::ScreensaverAfter);
    CHECK(DisplaySettingsManager::dim_row_kind(true, false) == Kind::ScreenDim);
    CHECK(DisplaySettingsManager::dim_row_kind(false, true) == Kind::ScreensaverAfter);
    CHECK(DisplaySettingsManager::dim_row_kind(false, false) == Kind::Hidden);
    // settings_display_overlay.xml binds the two rows to these values.
    CHECK(static_cast<int>(Kind::Hidden) == 0);
    CHECK(static_cast<int>(Kind::ScreenDim) == 1);
    CHECK(static_cast<int>(Kind::ScreensaverAfter) == 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "DisplaySettingsManager setters reach getter, subject and config",
                 "[display_settings]") {
    using M = DisplaySettingsManager;
    struct Row {
        const char* name;
        const char* path;
        void (*set)(M&, int);
        int (*get)(M&);
        lv_subject_t* (*subject)(M&);
        int in;
        int out;
        bool stored_as_bool;
    };
#define INT_ROW(label, path, setter, getter, subj, in, out, is_bool)                               \
    Row{label,                                                                                     \
        path,                                                                                      \
        [](M& m, int v) { m.setter(v); },                                                          \
        [](M& m) { return static_cast<int>(m.getter()); },                                         \
        [](M& m) { return m.subj(); },                                                             \
        in,                                                                                        \
        out,                                                                                       \
        is_bool}
#define BRIGHTNESS(label, in, out)                                                                 \
    INT_ROW(label, "/brightness", set_brightness, get_brightness, subject_brightness, in, out,     \
            false)
    const Row rows[] = {
        BRIGHTNESS("brightness", 75, 75),
        BRIGHTNESS("brightness below 10", 5, 10),
        BRIGHTNESS("brightness negative", -10, 10),
        BRIGHTNESS("brightness above 100", 200, 100),
        INT_ROW("animations", "/display/animations_enabled", set_animations_enabled,
                get_animations_enabled, subject_animations_enabled, 0, 0, true),
        INT_ROW("navbar", "/display/keep_navbar_visible", set_keep_navbar_visible,
                get_keep_navbar_visible, subject_keep_navbar_visible, 1, 1, true),
        INT_ROW("dim", "/display/dim_sec", set_display_dim_sec, get_display_dim_sec,
                subject_display_dim, 120, 120, false),
        INT_ROW("sleep", "/display/sleep_sec", set_display_sleep_sec, get_display_sleep_sec,
                subject_display_sleep, 1200, 1200, false),
        INT_ROW("sleep while printing", "/display/sleep_while_printing", set_sleep_while_printing,
                get_sleep_while_printing, subject_sleep_while_printing, 0, 0, true),
        INT_ROW("screensaver print progress", "/display/screensaver_print_progress",
                set_screensaver_print_progress, get_screensaver_print_progress,
                subject_screensaver_print_progress, 0, 0, true),
        INT_ROW("bed mesh mode", "/display/bed_mesh_render_mode", set_bed_mesh_render_mode,
                get_bed_mesh_render_mode, subject_bed_mesh_render_mode, 2, 2, false),
        INT_ROW("gcode mode", "/display/gcode_render_mode", set_gcode_render_mode,
                get_gcode_render_mode, subject_gcode_render_mode, 1, 1, false),
        {"time format", "/display/time_format",
         [](M& m, int v) { m.set_time_format(static_cast<TimeFormat>(v)); },
         [](M& m) { return static_cast<int>(m.get_time_format()); },
         [](M& m) { return m.subject_time_format(); }, 1, 1, false},
    };
#undef BRIGHTNESS
#undef INT_ROW
    Config* config = Config::get_instance();
    M& mgr = M::instance();
    mgr.init_subjects();
    for (const Row& row : rows) {
        INFO(row.name);
        const int before = row.get(mgr);
        row.set(mgr, row.in);
        CHECK(row.get(mgr) == row.out);
        CHECK(lv_subject_get_int(row.subject(mgr)) == row.out);
        const nlohmann::json* stored = config->try_get_json(row.path);
        REQUIRE(stored != nullptr);
        CHECK(*stored ==
              (row.stored_as_bool ? nlohmann::json(row.out != 0) : nlohmann::json(row.out)));
        row.set(mgr, before);
        CHECK(row.get(mgr) == before);
    }
    mgr.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "DisplaySettingsManager keeps a stored one-hour dim",
                 "[display_settings]") {
    Config::get_instance()->set<int>("/display/dim_sec", 3600);
    Config::get_instance()->set<int>("/display/sleep_sec", 3600);
    DisplaySettingsManager::instance().deinit_subjects();
    DisplaySettingsManager::instance().init_subjects();
    CHECK(DisplaySettingsManager::instance().get_display_dim_sec() == 3600);
    DisplaySettingsManager::instance().deinit_subjects();
    Config::get_instance()->set<int>("/display/dim_sec", 600);
}

// The preview asks one question before it fetches anything: is the G-code viewer
// used at all. Thumbnail Only answers no, and that answer has to reach the live
// reader, because the whole G-code pipeline - download, layer index, background
// render pass - hangs off it.
TEST_CASE_METHOD(LVGLTestFixture, "preview_viewer_enabled follows the persisted render mode",
                 "[display_settings][render_mode]") {
    DisplaySettingsManager::instance().init_subjects();

    // The ladder puts a command-line mode above the setting, so this test only
    // says anything about the settings tier while nothing is pinned above it.
    const RuntimeConfig* runtime = get_runtime_config();
    REQUIRE((runtime == nullptr || runtime->gcode_render_mode < 0));
    REQUIRE(std::getenv("HELIX_GCODE_MODE") == nullptr);

    DisplaySettingsManager::instance().set_gcode_render_mode(
        helix::gcode_viewer::kRenderModeThumbnailOnly);
    CHECK_FALSE(helix::ui::preview_viewer_enabled());

    DisplaySettingsManager::instance().set_gcode_render_mode(2);
    CHECK(helix::ui::preview_viewer_enabled());

    DisplaySettingsManager::instance().set_gcode_render_mode(0);
    CHECK(helix::ui::preview_viewer_enabled());

    // A K1 previews nothing while a print holds the machine, unless the user picked a mode.
    const helix::test::ScopedBoard k1(helix::board::Board::K1);
    CHECK(helix::ui::preview_viewer_enabled());
    get_printer_state().init_subjects(false);
    const ObserverGuard print_start = helix::ui::init_preview_print_start_observer();
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(test_screen());
    helix::ui::gcode_viewer_load_file(viewer, "assets/test_gcodes/pause_markers_demo.gcode");
    REQUIRE(helix::ui::gcode_viewer_is_loading(viewer));
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    process_lvgl(50);
    CHECK_FALSE(helix::ui::gcode_viewer_is_loading(viewer));
    CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
    CHECK_FALSE(helix::ui::preview_viewer_enabled());
    CHECK(helix::ui::preview_gate(1, "test") == helix::ui::PreviewGate::TooExpensive);
    DisplaySettingsManager::instance().set_gcode_render_mode(2);
    CHECK(helix::ui::preview_viewer_enabled());
    DisplaySettingsManager::instance().set_gcode_render_mode(0);
    helix::board::set_current_override(helix::board::Board::Ad5x);
    CHECK(helix::ui::preview_viewer_enabled());

    DisplaySettingsManager::instance().deinit_subjects();
}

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

TEST_CASE("DisplaySettingsManager timeout options convert both ways", "[display_settings]") {
    using M = DisplaySettingsManager;
    // Index is the position in the row's option list.
    const int dim[] = {0, 30, 60, 120, 300, 600, 1200, 1800, 3600};
    for (int i = 0; i < 9; ++i) {
        CAPTURE(i);
        CHECK(M::dim_seconds_to_index(dim[i]) == i);
        CHECK(M::index_to_dim_seconds(i) == dim[i]);
    }
    const int sleep[] = {0, 60, 300, 600, 1200, 1800, 3600};
    for (int i = 0; i < 7; ++i) {
        CAPTURE(i);
        CHECK(M::sleep_seconds_to_index(sleep[i]) == i);
        CHECK(M::index_to_sleep_seconds(i) == sleep[i]);
    }
    // Unknown values and out-of-range indices land on the default: 10 minutes to
    // dim, an hour to sleep.
    CHECK(M::dim_seconds_to_index(999) == 5);
    CHECK(M::index_to_dim_seconds(-1) == 600);
    CHECK(M::index_to_dim_seconds(99) == 600);
    CHECK(M::sleep_seconds_to_index(999) == 6);
    CHECK(M::index_to_sleep_seconds(-1) == 3600);
    CHECK(M::index_to_sleep_seconds(99) == 3600);
}

// The slider previews on every drag tick and commits once on release: set_brightness()
// fsyncs settings.json, which per tick stutters on flash-backed hardware.
TEST_CASE_METHOD(LVGLTestFixture, "DisplaySettingsManager preview_brightness does not persist",
                 "[display_settings]") {
    Config* config = Config::get_instance();
    config->set<int>("/brightness", 55);
    DisplaySettingsManager& mgr = DisplaySettingsManager::instance();
    mgr.deinit_subjects();
    mgr.init_subjects();

    CHECK(mgr.preview_brightness(0) == 10);
    CHECK(mgr.preview_brightness(500) == 100);
    CHECK(mgr.preview_brightness(73) == 73);
    CHECK(mgr.get_brightness() == 73); // visible to the UI at once
    CHECK(config->get<int>("/brightness", -1) == 55);

    mgr.set_brightness(70);
    CHECK(config->get<int>("/brightness", -1) == 70);
}

TEST_CASE("DisplaySettingsManager::match_timezone resolves a browser zone to an offered one",
          "[display_settings][timezone]") {
    using M = DisplaySettingsManager;
    SECTION("an offered IANA id matches itself, whatever the offsets say") {
        CHECK(M::match_timezone("America/New_York", -300, -240) == "America/New_York");
        CHECK(M::match_timezone("America/Phoenix", -420, -420) == "America/Phoenix");
        CHECK(M::match_timezone("Asia/Tokyo", 0, 0) == "Asia/Tokyo");
    }
    SECTION("an unlisted id falls back to the zone with the same January and July offsets") {
        CHECK(M::match_timezone("America/Toronto", -300, -240) == "America/New_York");
        CHECK(M::match_timezone("America/Edmonton", -420, -360) == "America/Denver");
        CHECK(M::match_timezone("Asia/Calcutta", 330, 330) == "Asia/Kolkata");
        CHECK(M::match_timezone("Australia/Melbourne", 660, 600) == "Australia/Sydney");
        CHECK(M::match_timezone("Europe/Paris", 60, 120) == "Europe/Berlin");
        CHECK(M::match_timezone("America/Punta_Arenas", -180, -180) == "America/Sao_Paulo");
        CHECK(M::match_timezone("", 0, 60) == "Europe/London");
    }
    SECTION("no offered zone has those offsets") {
        CHECK(M::match_timezone("Mars/Olympus_Mons", 17, 17).empty());
        CHECK(M::match_timezone("", -300, -300 + 30).empty());
    }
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

// The default saver comes from the registry on every tier, not from a platform probe:
// the gate steps a too-heavy default down on the device.
TEST_CASE_METHOD(LVGLTestFixture, "screensaver type defaults to the registry default on every tier",
                 "[display_settings][screensaver]") {
    ScreensaverKeysScope scope;
    Config* config = scope.config;
    config->get_json("/display").erase("screensaver_type");
    config->get_json("/display").erase("screensaver_enabled");
    DisplaySettingsManager& mgr = DisplaySettingsManager::instance();
    mgr.deinit_subjects();
    const int registry_default = static_cast<int>(helix::ui::kDefaultScreensaverType);

    SECTION("a fresh install runs the registry default") {
        mgr.init_subjects();
        REQUIRE(mgr.get_screensaver_type() == registry_default);
    }

    SECTION("legacy screensaver_enabled=true migrates onto the registry default") {
        config->set<bool>("/display/screensaver_enabled", true);
        mgr.init_subjects();
        REQUIRE(mgr.get_screensaver_type() == registry_default);
        // The migration persists its answer, by name, so the legacy key is read once.
        REQUIRE(config->get<std::string>("/display/screensaver_type", "") ==
                helix::ui::screensaver_name(helix::ui::kDefaultScreensaverType));
    }

    SECTION("legacy screensaver_enabled=false migrates to Off") {
        config->set<bool>("/display/screensaver_enabled", false);
        mgr.init_subjects();
        REQUIRE(mgr.get_screensaver_type() == 0);
    }

    SECTION("a stored name selects its saver, in any case") {
        config->set<std::string>("/display/screensaver_type", "Fireworks");
        mgr.init_subjects();
        REQUIRE(mgr.get_screensaver_type() == static_cast<int>(ScreensaverType::FIREWORKS));
    }

    SECTION("a legacy type number still selects the saver it stood for") {
        config->set<int>("/display/screensaver_type", 7);
        mgr.init_subjects();
        REQUIRE(mgr.get_screensaver_type() == static_cast<int>(ScreensaverType::MAZE_3D));
    }

    SECTION("an unknown name or an out-of-range number reads as the registry default") {
        config->set<std::string>("/display/screensaver_type", "lava lamp");
        mgr.init_subjects();
        CHECK(mgr.get_screensaver_type() == registry_default);
        mgr.deinit_subjects();
        config->set<int>("/display/screensaver_type", 42);
        mgr.init_subjects();
        CHECK(mgr.get_screensaver_type() == registry_default);
    }

    SECTION("a choice persists as its stable name") {
        mgr.init_subjects();
        mgr.set_screensaver_type(static_cast<int>(ScreensaverType::HYPERSPACE));
        CHECK(config->get<std::string>("/display/screensaver_type", "") == "hyperspace");
        mgr.set_screensaver_type(static_cast<int>(ScreensaverType::OFF));
        CHECK(config->get<std::string>("/display/screensaver_type", "") == "off");
    }
}

// Without a dimmable backlight the dim timeout only starts a screensaver, so with the
// saver Off there is no dim stage: no row to offer and no sleep >= dim coupling.
TEST_CASE_METHOD(LVGLTestFixture, "dim row and sleep coupling follow the screensaver type",
                 "[display_settings][dim_row][screensaver]") {
    ScreensaverKeysScope scope;
    Config* config = scope.config;
    using Kind = DisplaySettingsManager::DimRowKind;
    DisplaySettingsManager& mgr = DisplaySettingsManager::instance();
    mgr.deinit_subjects();
    config->set<std::string>("/display/screensaver_type", "off");
    mgr.init_subjects();
    REQUIRE_FALSE(mgr.has_dimming_control());
    lv_subject_t* kind = lv_xml_get_subject(nullptr, "settings_dim_row_kind");
    REQUIRE(kind != nullptr);
    const int stored_dim = mgr.get_display_dim_sec();
    const auto pick = [&mgr](ScreensaverType type) {
        mgr.set_screensaver_type(static_cast<int>(type));
    };

    CHECK(lv_subject_get_int(kind) == static_cast<int>(Kind::Hidden));
    CHECK_FALSE(mgr.should_couple_sleep_to_dim());

    // Turning a saver on while the timeout is Never seeds the default timeout.
    mgr.set_display_dim_sec(0);
    pick(ScreensaverType::FIREWORKS);
    CHECK(lv_subject_get_int(kind) == static_cast<int>(Kind::ScreensaverAfter));
    CHECK(mgr.should_couple_sleep_to_dim());
    CHECK(mgr.get_display_dim_sec() == DisplaySettingsManager::kDefaultDimSec);
    CHECK(config->get<int>("/display/dim_sec", -1) == DisplaySettingsManager::kDefaultDimSec);

    // Switching between savers keeps a timeout of Never.
    mgr.set_display_dim_sec(0);
    pick(ScreensaverType::HYPERSPACE);
    CHECK(mgr.get_display_dim_sec() == 0);

    pick(ScreensaverType::OFF);
    CHECK(lv_subject_get_int(kind) == static_cast<int>(Kind::Hidden));
    CHECK_FALSE(mgr.should_couple_sleep_to_dim());

    // Turning a saver on keeps a timeout already set.
    mgr.set_display_dim_sec(60);
    pick(ScreensaverType::FIREWORKS);
    CHECK(mgr.get_display_dim_sec() == 60);
    mgr.set_display_dim_sec(stored_dim);
}

#endif // HELIX_ENABLE_SCREENSAVER

TEST_CASE("DisplaySettingsManager: every G-code preview option maps to its mode and back",
          "[settings][web_setup]") {
    const std::string options = DisplaySettingsManager::gcode_mode_options();
    const int count = static_cast<int>(std::count(options.begin(), options.end(), '\n')) + 1;
    REQUIRE(count >= 3);
    CHECK(DisplaySettingsManager::gcode_mode_for_index(0) == 0); // Auto
    for (int i = 0; i < count; ++i) {
        INFO(i);
        CHECK(DisplaySettingsManager::gcode_index_for_mode(
                  DisplaySettingsManager::gcode_mode_for_index(i)) == i);
    }
    // Thumbnail Only is the last option in every build.
    CHECK(DisplaySettingsManager::gcode_mode_for_index(count - 1) == 3);
}

// The G-code Preview row binds these two subjects by name: the list is the modes this
// build renders, and the selection follows the saved mode.
TEST_CASE_METHOD(LVGLTestFixture,
                 "DisplaySettingsManager publishes the G-code Preview list and pick",
                 "[display_settings]") {
    auto& dsm = DisplaySettingsManager::instance();
    dsm.init_subjects();
    lv_subject_t* options = lv_xml_get_subject(nullptr, "settings_gcode_mode_options");
    lv_subject_t* index = lv_xml_get_subject(nullptr, "settings_gcode_mode_index");
    REQUIRE(options != nullptr);
    REQUIRE(index != nullptr);
    const int saved_mode = dsm.get_gcode_render_mode();

    CHECK(std::string(lv_subject_get_string(options)) ==
          DisplaySettingsManager::gcode_mode_options());
    dsm.set_gcode_render_mode(3); // Thumbnail Only: offered in every build, never first
    const int picked = lv_subject_get_int(index);

    dsm.set_gcode_render_mode(saved_mode);
    dsm.deinit_subjects();
    CHECK(picked == DisplaySettingsManager::gcode_index_for_mode(3));
    CHECK(picked > 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a language change republishes the timezone and G-code Preview lists",
                 "[display_settings][i18n]") {
    auto& dsm = DisplaySettingsManager::instance();
    dsm.init_subjects();
    const std::string english_gcode = DisplaySettingsManager::gcode_mode_options();
    const std::string english_zones = DisplaySettingsManager::get_timezone_options();
    helix::ui::ensure_translation_loaded("fr");
    lv_translation_set_language("fr");
    dsm.on_language_changed();
    const std::string french_gcode = DisplaySettingsManager::gcode_mode_options();
    const std::string french_zones = DisplaySettingsManager::get_timezone_options();

    lv_subject_t* gcode = lv_xml_get_subject(nullptr, "settings_gcode_mode_options");
    lv_subject_t* zones = lv_xml_get_subject(nullptr, "settings_timezone_options");
    REQUIRE(gcode != nullptr);
    REQUIRE(zones != nullptr);
    const std::string gcode_list = lv_subject_get_string(gcode);
    const std::string zone_list = lv_subject_get_string(zones);

    lv_translation_set_language(helix::ui::kIdentityLocale);
    dsm.on_language_changed();
    dsm.deinit_subjects();

    // The lists really differ between the two languages, so following one is visible.
    REQUIRE(french_gcode != english_gcode);
    REQUIRE(french_zones != english_zones);
    CHECK(gcode_list == french_gcode);
    CHECK(zone_list == french_zones);
}
