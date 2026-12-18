// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_emergency_stop.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "active_theme.h"
#include "app_globals.h"
#include "probe_sensor_manager.h"
#include "system_settings_manager.h"
#include "temperature_sensor_manager.h"
#include "theme_manager.h"
#include "thermal_rate_model.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(HelixTestFixture,
                 "HelixTestFixture::reset_all resets SystemSettingsManager language",
                 "[test-fixture][isolation]") {
    // Ctor reset already ran — default should be visible.
    REQUIRE(SystemSettingsManager::instance().get_language() == "en");

    // Mutation observable.
    SystemSettingsManager::instance().set_language("fr");
    REQUIRE(SystemSettingsManager::instance().get_language() == "fr");

    // Manual reset restores default — proves reset_all() itself resets, not just ctor.
    HelixTestFixture::reset_all();
    REQUIRE(SystemSettingsManager::instance().get_language() == "en");
}

TEST_CASE_METHOD(HelixTestFixture,
                 "HelixTestFixture::reset_all clears EmergencyStopOverlay recovery state",
                 "[test-fixture][isolation]") {
    // EmergencyStopOverlay is a process-wide singleton and its suppression window
    // is a wall-clock deadline: production arms 10-30s, while a test advances
    // lv_tick by tens of milliseconds. One armed window therefore outlives every
    // test that follows it in the same binary, and each of these gates whether a
    // recovery dialog may appear at all.
    auto& estop = EmergencyStopOverlay::instance();

    REQUIRE_FALSE(estop.is_recovery_suppressed());
    REQUIRE_FALSE(estop.is_expected_restart());

    estop.suppress_recovery_dialog(recovery_suppression::EXTRA);
    EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, true);
    REQUIRE(estop.is_recovery_suppressed());
    REQUIRE(estop.is_expected_restart());

    HelixTestFixture::reset_all();

    REQUIRE_FALSE(estop.is_recovery_suppressed());
    REQUIRE_FALSE(estop.is_expected_restart());
    REQUIRE(EmergencyStopOverlayTestAccess::pending_recovery_reason(estop) == RecoveryReason::NONE);
}

TEST_CASE_METHOD(HelixTestFixture, "HelixTestFixture::reset_all clears every discovered sensor",
                 "[test-fixture][isolation]") {
    // The sensor managers are process-wide singletons with no lifetime hook of
    // their own, so a sensor an earlier case discovered speaks for the next
    // case's printer. A temperature sensor left behind makes the thermistor tile
    // render a live reading and display name where a clean process renders its
    // placeholder strings; a scanning probe prices every bed mesh at one minute.
    const auto hw =
        helix::test::discovery_of({"temperature_sensor helix_reset_all_probe", "cartographer"});
    auto& temps = helix::sensors::TemperatureSensorManager::instance();
    auto& probes = helix::sensors::ProbeSensorManager::instance();

    REQUIRE(temps.get_sensors_sorted().empty());
    REQUIRE_FALSE(probes.active_probe().has_value());

    temps.discover(hw);
    probes.discover(hw);
    REQUIRE_FALSE(temps.get_sensors_sorted().empty());
    REQUIRE(probes.active_probe().has_value());

    HelixTestFixture::reset_all();
    CHECK(temps.get_sensors_sorted().empty());
    CHECK_FALSE(probes.active_probe().has_value());
}

TEST_CASE_METHOD(HelixTestFixture, "HelixTestFixture::reset_all forgets the heating rates",
                 "[test-fixture][isolation]") {
    // The rates price every pre-print phase and its fallback timeout, so one
    // left set moves the next test's deadlines.
    auto& rates = ThermalRateManager::instance();
    const float fresh = rates.estimate_heating_seconds("heater_bed", 0.0f, 100.0f);

    rates.get_model("heater_bed").set_default_rate(7.0f);
    REQUIRE(rates.estimate_heating_seconds("heater_bed", 0.0f, 100.0f) != fresh);

    HelixTestFixture::reset_all();
    REQUIRE(rates.estimate_heating_seconds("heater_bed", 0.0f, 100.0f) == fresh);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "HelixTestFixture::reset_all returns the app-global subjects to startup values",
                 "[test-fixture][isolation]") {
    REQUIRE(lv_subject_get_int(&get_wizard_active_subject()) == 0);

    set_wizard_active(true);
    bool completion_fired = false;
    set_wizard_completion_callback([&completion_fired] { completion_fired = true; });
    set_wizard_cancel_callback([] {});
    lv_subject_t* beta = lv_xml_get_subject(nullptr, "show_beta_features");
    REQUIRE(beta != nullptr);
    const int beta_at_start = lv_subject_get_int(beta);
    lv_subject_set_int(beta, beta_at_start ? 0 : 1);
    lv_subject_set_int(&get_home_edit_mode_subject(), 1);
    lv_subject_set_int(&get_home_edit_page_deletable_subject(), 1);

    HelixTestFixture::reset_all();

    CHECK(lv_subject_get_int(&get_wizard_active_subject()) == 0);
    CHECK_FALSE(is_wizard_active());
    CHECK_FALSE(get_wizard_cancel_callback());
    CHECK(lv_subject_get_int(beta) == beta_at_start);
    // The completion callback has no getter: a cleared one stays silent on completion.
    set_wizard_active(true);
    set_wizard_active(false);
    CHECK_FALSE(completion_fired);
    CHECK(lv_subject_get_int(&get_home_edit_mode_subject()) == 0);
    CHECK(lv_subject_get_int(&get_home_edit_page_deletable_subject()) == 0);
}

TEST_CASE("A fixture hands the next case the theme every case starts from",
          "[test-fixture][isolation]") {
    helix::ThemeData started_with;
    bool dark = false;
    bool glass = false;
    {
        LVGLUITestFixture fixture;
        started_with = helix::active_theme();
        dark = theme_manager_is_dark_mode();
        glass = ThemeManager::instance().is_glass();

        // What a case leaves when it changes the theme and then fails before
        // putting it back: the other mode, another theme, glass, and a preview
        // still showing, on either side of the theme manager.
        theme_manager_toggle_dark_mode();
        helix::ThemeData other = started_with;
        other.name += " (changed by a case)";
        helix::set_active_theme(other);
        ThemeManager::instance().set_glass(!glass);
        theme_manager_preview(helix::active_theme(), theme_manager_is_dark_mode());
        ThemeManager::instance().preview_palette(ThemeManager::instance().dark_palette());
        REQUIRE(theme_manager_is_dark_mode() != dark);
        REQUIRE(helix::active_theme().name != started_with.name);
        REQUIRE(ThemeManager::instance().is_glass() != glass);
        REQUIRE(helix::theme_preview_active());
        REQUIRE(ThemeManager::instance().is_previewing());
    }

    CHECK(theme_manager_is_dark_mode() == dark);
    CHECK(ThemeManager::instance().is_dark_mode() == dark);
    CHECK(helix::active_theme().name == started_with.name);
    CHECK(helix::active_theme().filename == started_with.filename);
    CHECK(helix::active_theme().light.primary == started_with.light.primary);
    CHECK(ThemeManager::instance().is_glass() == glass);
    CHECK_FALSE(helix::theme_preview_active());
    CHECK_FALSE(ThemeManager::instance().is_previewing());

    // A case that replaces only the palettes leaves the theme and the mode as
    // they were, so nothing above puts them back.
    const lv_color_t primary = ThemeManager::instance().light_palette().primary;
    {
        LVGLUITestFixture fixture;
        ThemePalette replaced = ThemeManager::instance().light_palette();
        replaced.primary = lv_color_hex(0x123456);
        ThemeManager::instance().set_palettes(replaced, replaced);
    }
    CHECK(lv_color_eq(ThemeManager::instance().light_palette().primary, primary));
}

TEST_CASE("A fixture repaints the layout a case resolved for another size",
          "[test-fixture][isolation]") {
    // 480x1000 is the fixture's tier on its short side, so only the resolved
    // size tells the tokens apart: the overlay widths follow the width.
    auto transient = [] {
        const char* value = lv_xml_get_const(nullptr, "overlay_width_transient");
        REQUIRE(value != nullptr);
        return std::string(value);
    };
    std::string started_with;
    {
        LVGLUITestFixture fixture;
        started_with = transient();
        {
            ScopedResolution tall(lv_display_get_default(), 480, 1000);
            theme_manager_refresh_layout_constants(lv_display_get_default());
        }
        REQUIRE(transient() != started_with);
    }
    LVGLTestFixture next;
    CHECK(transient() == started_with);
}
