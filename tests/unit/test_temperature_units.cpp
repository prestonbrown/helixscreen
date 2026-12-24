// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_component_keypad.h"
#include "ui_temp_display.h"
#include "ui_temperature_utils.h"
#include "ui_wizard_region_units.h"

#include "../../src/ui/panel_widgets/callout_chip.h"
#include "../../src/ui/panel_widgets/host_health_layout.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "ams_error.h"
#include "config.h"
#include "core/subject.h"
#include "core/temperature_units.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "dryer_text.h"
#include "fit_check.h"
#include "locale_formats.h"
#include "preset_materials.h"
#include "printer_state.h"
#include "region_defaults.h"
#include "settings_manager.h"
#include "system_settings_manager.h"
#include "unit_conversions_json.h"

#include <ctime>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::DateFormat;
using helix::units::TempUnit;
namespace units = helix::units;
namespace temperature = helix::ui::temperature;
using namespace helix::units;

namespace {

constexpr TempUnit kC = TempUnit::Celsius;

constexpr TempUnit kF = TempUnit::Fahrenheit;

/// Shows °F for one scope; the fixture resets it too, this keeps a failing
/// CHECK from leaking it into the next case.
struct FahrenheitScope {
    FahrenheitScope() {
        units::set_display_temp_unit(kF);
    }
    ~FahrenheitScope() {
        units::set_display_temp_unit(kC);
    }
};

std::tm date(int year, int month, int day) {
    std::tm t{};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_wday = 1;
    return t;
}

int this_year() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    return local.tm_year + 1900;
}

void erase_display_key(const char* key) {
    auto* config = helix::Config::get_instance();
    if (config->exists("/display")) {
        config->get_json("/display").erase(key);
    }
    if (std::string(key) == "date_format") {
        helix::set_saved_date_format(std::nullopt);
    }
}

} // namespace

// Temperature in °F and the date format setting (prestonbrown/helixscreen#2099):
// the one conversion and its rounding, every shared route shown in °F, entry back
// to Celsius, each date order, region defaults and the settings that persist them.

// The conversion and its one rounding rule

TEST_CASE("temperature units: a Celsius axis ticks on round values of the unit shown",
          "[temp_units]") {
    const auto c = units::temp_axis_ticks(0, 300, 50, kC);
    REQUIRE(c.size() == 7);
    CHECK(c.front().label == 0);
    CHECK(c.back().label == 300);

    // 0-300°C reads 32-572°F; a 50°C step is 90°F, so the ticks fall every 100°F.
    const auto f = units::temp_axis_ticks(0, 300, 50, kF);
    REQUIRE(f.size() == 5);
    CHECK(f.front().label == 100);
    CHECK(f.front().celsius == Catch::Approx(37.78).epsilon(0.001));
    CHECK(f.back().label == 500);
    CHECK(units::temp_axis_ticks(0, 300, 0, kF).empty());
}

// Every shared route in °F

TEST_CASE("temperature units: shared readouts, notices and status text show °F", "[temp_units]") {
    FahrenheitScope f;
    char buf[48];
    helix::FitFinding over;
    over.kind = helix::FitKind::TempOverMax;
    over.heater = "heater_bed";
    over.value = 120;
    over.limit = 110;
    using S = std::string;
    namespace rules = helix::temperature_rules;
    const std::pair<S, const char*> rows[] = {
        {S(temperature::format_temperature(210, buf, sizeof(buf))), "410°F"},
        {S(temperature::format_temperature_pair(25, 210, buf, sizeof(buf))), "77 / 410°F"},
        {S(temperature::format_temperature_pair(25, 0, buf, sizeof(buf))), "77 / —°F"},
        {S(temperature::format_target_or_off(0, buf, sizeof(buf))), "—°F"},
        {S(temperature::format_temperature_range(200, 230, buf, sizeof(buf))), "392-446°F"},
        // The compact rule applies to the shown number: 40°C is 104°F, three digits.
        {S(rules::format_temp_number(40.0f, buf, sizeof(buf))), "104"},
        {S(rules::format_temperature_f(37.5f, buf, sizeof(buf))), "99.5°F"},
        {temperature::heater_display(2100, 2200).temp, "410 / 428°F"},
        {S(temperature::get_extrusion_safety_status(160, 170)), "Heating (18°F below minimum)"},
        {units::format_display_temp(-10), "14°F"},
        {helix::format_cpu_temp(614, 1), "142.5°F"},
        {helix::ui::compact_callout_text("60 / 140°F"), "60 / 140°"},
        {helix::fit_finding_text(over),
         "Heats the bed to 248°F, above this printer's 230°F limit."},
        {helix::drying_cycle_text(50.0f, 55.0f, 90), "122/131°F \xC2\xB7 1:30 left"},
        {helix::drying_preset_label("PLA", 55.0f, 240), "PLA \xC2\xB7 131°F \xC2\xB7 4h"},
    };
    for (const auto& [shown, expected] : rows) {
        CHECK(shown == expected);
    }
    const helix::AmsError cold = helix::AmsErrorHelper::extruder_cold(150, 170);
    CHECK(cold.suggestion.find("338°F") != std::string::npos);
}

TEST_CASE("temperature units: the keypad takes °F and hands back whole Celsius", "[temp_units]") {
    ui_keypad_config_t config{};
    config.initial_value = 210;
    config.min_value = 0;
    config.max_value = 287;
    config.unit_label = "°C";
    config.temperature = true;
    config.default_value = 287; // 548.6°F rounds to 549, past the narrowed range

    const ui_keypad_config_t shown = helix::ui::keypad_config_in_unit(config, kF);
    CHECK(shown.initial_value == 410.0f);
    CHECK(shown.min_value == 32.0f);
    CHECK(shown.max_value == 548.0f); // 548.6, narrowed inside the Celsius range
    CHECK(shown.default_value == 548.0f);
    CHECK(std::string(shown.unit_label) == "°F");

    CHECK(helix::ui::keypad_value_to_celsius(410, 0, 287, kF) == 210.0f);
    CHECK(helix::ui::keypad_value_to_celsius(548, 0, 287, kF) == 287.0f);
    CHECK(helix::ui::keypad_value_to_celsius(999, 0, 287, kF) == 287.0f);
    CHECK(helix::ui::keypad_value_to_celsius(210, 0, 287, kC) == 210.0f);

    config.temperature = false;
    const ui_keypad_config_t plain = helix::ui::keypad_config_in_unit(config, kF);
    CHECK(plain.max_value == 287.0f);
    CHECK(std::string(plain.unit_label) == "°C");

    // 0 still turns a heater off, except where the range (a dryer's) has no off.
    CHECK(helix::ui::keypad_typed_off(0, 0));
    CHECK_FALSE(helix::ui::keypad_typed_off(0, 35));
    CHECK_FALSE(helix::ui::keypad_typed_off(32, 0));
    CHECK(helix::ui::keypad_value_to_celsius(0, 0, 287, kF) == 0.0f);
    CHECK(helix::ui::keypad_value_to_celsius(0, 35, 70, kF) == 35.0f);
}

// Region defaults

TEST_CASE("temperature units: region defaults follow the zone, then the language", "[temp_units]") {
    using helix::region_defaults;
    CHECK(region_defaults("en", "America/Chicago").temp_unit == kF);
    CHECK(region_defaults("en", "America/Chicago").date_format == DateFormat::MDY);
    CHECK(region_defaults("zh", "Pacific/Honolulu").temp_unit == kF);
    CHECK(region_defaults("en", "US/Eastern").temp_unit == kF);
    CHECK(region_defaults("en", "Europe/London").temp_unit == kC);
    CHECK(region_defaults("en", "Europe/London").date_format == DateFormat::DMY);
    CHECK(region_defaults("en", "America/Mexico_City").temp_unit == kC);
    CHECK(region_defaults("en", "").date_format == DateFormat::MDY);
    CHECK(region_defaults("en", "").temp_unit == kC);
    CHECK(region_defaults("de", "").date_format == DateFormat::DMY);
    CHECK(helix::default_date_format_for_language("xx") == DateFormat::MDY);
    CHECK(region_defaults("ja", "Asia/Tokyo").date_format == DateFormat::YMD);
    // British English writes the day first with no zone; a US zone still wins.
    CHECK(region_defaults("en-GB", "").date_format == DateFormat::DMY);
    CHECK(region_defaults("en-GB", "").temp_unit == kC);
    CHECK(region_defaults("en-GB", "America/Chicago").date_format == DateFormat::MDY);
    // A variant with no row of its own takes its base language's.
    CHECK(helix::default_date_format_for_language("zh-TW") == DateFormat::YMD);
    CHECK(helix::default_date_format_for_language("en-US") == DateFormat::MDY);
}

// The date formatter, for each order

TEST_CASE_METHOD(LVGLTestFixture, "temperature units: dates follow the chosen order",
                 "[temp_units][date_format]") {
    auto& display = helix::DisplaySettingsManager::instance();
    helix::locale::locale_set_language("en");
    const std::tm now_year = date(this_year(), 3, 9);
    const std::tm old_year = date(2024, 3, 9);

    display.set_date_format(DateFormat::MDY);
    CHECK(helix::locale::format_localized_month_day(&now_year) == "Mar 9");
    CHECK(helix::locale::format_localized_short_date(&old_year) == "Mar 09 '24");
    CHECK(helix::locale::format_localized_long_date(&now_year).find("March 9, ") == 0);

    display.set_date_format(DateFormat::DMY);
    CHECK(helix::locale::format_localized_month_day(&now_year) == "9 Mar");
    CHECK(helix::locale::format_localized_short_date(&old_year) == "09 Mar '24");
    CHECK(helix::locale::format_localized_long_date(&old_year) == "9 March 2024");

    display.set_date_format(DateFormat::YMD);
    CHECK(helix::locale::format_localized_month_day(&now_year) == "3/9");
    CHECK(helix::locale::format_localized_short_date(&old_year) == "2024/3/9");
    CHECK(helix::locale::format_localized_long_date(&old_year) == "2024 March 9");
    CHECK(helix::locale::format_localized_date(&now_year) == "3/9 (Mon)");

    erase_display_key("date_format");
}

// Settings persistence

TEST_CASE_METHOD(LVGLUITestFixture,
                 "temperature units: the wizard's unit rows follow the region until picked",
                 "[temp_units][wizard]") {
    SettingsManager::instance().init_subjects();
    auto& display = helix::DisplaySettingsManager::instance();
    erase_display_key("temp_unit");
    erase_display_key("date_format");
    display.set_timezone("America/Chicago");

    auto* step = helix::wizard::get_wizard_region_units_step();
    step->register_callbacks();
    REQUIRE(step->create(test_screen()) != nullptr);
    CHECK(display.get_temp_unit() == kF);
    CHECK(display.get_date_format() == DateFormat::MDY);

    // Another zone moves both rows while nobody has picked them.
    display.set_timezone("Europe/Berlin");
    step->apply_region_defaults();
    CHECK(display.get_temp_unit() == kC);
    CHECK(display.get_date_format() == DateFormat::DMY);

    // A pick holds against the next zone.
    step->on_temp_unit_picked(static_cast<int>(kF));
    display.set_timezone("Europe/Paris");
    step->apply_region_defaults();
    CHECK(display.get_temp_unit() == kF);
    step->cleanup();

    display.set_temp_unit(kC);
    display.set_timezone("");
    erase_display_key("temp_unit");
    erase_display_key("date_format");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "temperature units: a shown reading and the presets switch unit live",
                 "[temp_units][temp_display]") {
    auto& display = helix::DisplaySettingsManager::instance();
    helix::presets::init_subjects();
    const char* attrs[] = {"show_target", "true", "size", "md", nullptr};
    auto* td = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "temp_display", attrs));
    REQUIRE(td != nullptr);
    ui_temp_display_set(td, 25, 210);
    // Children in creation order: current, separator, target, unit.
    auto text = [td](int child) {
        return std::string(lv_label_get_text(lv_obj_get_child(td, child)));
    };
    REQUIRE(text(2) == "210");
    REQUIRE(text(3) == "°C");

    display.set_temp_unit(kF);
    CHECK(text(2) == "410");
    CHECK(text(3) == "°F");
    CHECK(text(0) == "77.0");
    lv_subject_t* preset = lv_xml_get_subject(nullptr, "preset_material_0_temps");
    REQUIRE(preset != nullptr);
    REQUIRE(helix::presets::slot_temps(0).has_value());
    CHECK(std::string(lv_subject_get_string(preset)) ==
          units::format_display_temp(helix::presets::slot_temps(0)->nozzle) + " / " +
              units::format_display_temp(helix::presets::slot_temps(0)->bed));
    display.set_temp_unit(kC);
    CHECK(text(2) == "210");
    erase_display_key("temp_unit");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "temperature units: a target-only string follows a switch without a reading",
                 "[temp_units]") {
    auto& display = helix::DisplaySettingsManager::instance();
    lv_subject_t* target_c = lv_xml_get_subject(nullptr, "chamber_air_target_c");
    lv_subject_t* target_text = lv_xml_get_subject(nullptr, "chamber_air_target_text");
    REQUIRE(target_c != nullptr);
    REQUIRE(target_text != nullptr);
    lv_subject_set_int(target_c, 50);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(std::string(lv_subject_get_string(target_text)) == "50°C");

    // Every printer temperature subject, counted: a switch must not wake them.
    int raw_fires = 0;
    std::vector<lv_observer_t*> counters;
    std::vector<lv_subject_t*> raws{state().temperature_state().get_chamber_target_subject(),
                                    target_c};
    for (const char* name :
         {"extruder_temp", "extruder_target", "bed_temp", "bed_target", "chamber_temp"}) {
        raws.push_back(lv_xml_get_subject(nullptr, name));
    }
    for (lv_subject_t* raw : raws) {
        REQUIRE(raw != nullptr);
        counters.push_back(lv_subject_add_observer(
            raw,
            [](lv_observer_t* o, lv_subject_t*) {
                ++*static_cast<int*>(lv_observer_get_user_data(o));
            },
            &raw_fires));
    }
    raw_fires = 0; // registration fires each once

    display.set_temp_unit(kF);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(std::string(lv_subject_get_string(target_text)) == "122°F");
    display.set_temp_unit(kC);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(std::string(lv_subject_get_string(target_text)) == "50°C");
    CHECK(raw_fires == 0);

    for (auto* o : counters) {
        lv_observer_delete(o);
    }
    erase_display_key("temp_unit");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "temperature units: a date formats off the main thread from the saved order alone",
                 "[temp_units][date_format]") {
    helix::locale::locale_set_language("en");
    const std::tm day = date(2024, 3, 9);
    // Config alone does not change the order: formatting never reads it.
    helix::Config::get_instance()->set<int>("/display/date_format", 2);
    CHECK(helix::locale::format_localized_short_date(&day) == "Mar 09 '24");

    helix::set_saved_date_format(DateFormat::YMD);
    std::string from_thread;
    std::thread([&] { from_thread = helix::locale::format_localized_short_date(&day); }).join();
    CHECK(from_thread == "2024/3/9");

    helix::set_saved_date_format(std::nullopt);
    erase_display_key("date_format");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "temperature units: a reading with a unit of its own is never converted",
                 "[temp_units][temp_display]") {
    FahrenheitScope f;
    lv_subject_t* raw = helix::test::xml_stand_in("test_temp_units_raw", 0);
    lv_subject_set_int(raw, 0);
    const char* attrs[] = {"show_target", "true", "bind_raw", "test_temp_units_raw", nullptr};
    auto* td = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "temp_display", attrs));
    REQUIRE(td != nullptr);
    ui_temp_display_set(td, 40, 50);
    auto text = [td](int child) {
        return std::string(lv_label_get_text(lv_obj_get_child(td, child)));
    };
    REQUIRE(text(0) == "104");
    lv_subject_set_int(raw, 1);
    CHECK(text(0) == "40.0");
    CHECK(text(2) == "50");

    char buf[16];
    CHECK(std::string(helix::temperature_rules::format_number_compact(40.0, buf, sizeof(buf))) ==
          "40.0");
    lv_obj_delete(td);
}

TEST_CASE("unit conversions scale each way, truncating or rounding as each needs",
          "[unit_conversions][temperature][percent][length][speed]") {
    using Convert = double (*)(double);
    const Convert to_deci = [](double v) { return static_cast<double>(to_decidegrees(v)); };
    const Convert from_deci = [](double v) { return from_decidegrees(static_cast<int>(v)); };
    const Convert to_pct = [](double v) { return static_cast<double>(to_percent(v)); };
    const Convert from_pct = [](double v) { return from_percent(static_cast<int>(v)); };
    const Convert to_cmm = [](double v) { return static_cast<double>(to_centimm(v)); };
    const Convert from_cmm = [](double v) { return from_centimm(static_cast<int>(v)); };
    const Convert speed = [](double v) { return static_cast<double>(speed_factor_to_percent(v)); };
    const Convert per_min = [](double v) {
        return static_cast<double>(mm_per_sec_to_mm_per_min(v));
    };
    struct Case {
        const char* name;
        Convert convert;
        double input;
        double expected;
    };
    const Case cases[] = {
        {"to_decidegrees zero", to_deci, 0.0, 0},
        {"to_decidegrees", to_deci, 210.7, 2107},
        {"to_decidegrees truncates", to_deci, 25.15, 251},
        {"to_decidegrees truncates, not rounds", to_deci, 25.99, 259},
        {"to_decidegrees negative", to_deci, -10.0, -100},
        {"to_decidegrees small negative", to_deci, -0.5, -5},
        {"from_decidegrees", from_deci, 255, 25.5},
        {"from_decidegrees negative", from_deci, -100, -10.0},
        {"to_percent", to_pct, 0.75, 75},
        {"to_percent over 100", to_pct, 1.5, 150},
        {"to_percent small rounds to zero", to_pct, 0.001, 0},
        {"to_percent 0.8999999999 rounds up", to_pct, 0.8999999999, 90},
        {"to_percent 89.5 rounds up", to_pct, 0.895, 90},
        {"to_percent 89.4 rounds down", to_pct, 0.894, 89},
        {"to_percent 0.5 rounds up", to_pct, 0.005, 1},
        {"to_percent 0.4 rounds down", to_pct, 0.004, 0},
        {"from_percent", from_pct, 150, 1.5},
        {"to_centimm", to_cmm, 10.5, 1050},
        {"to_centimm truncates", to_cmm, 0.001, 0},
        {"to_centimm negative", to_cmm, -1.0, -100},
        {"from_centimm", from_cmm, 125, 1.25},
        {"from_centimm negative", from_cmm, -100, -1.0},
        {"speed factor", speed, 0.5, 50},
        {"speed factor overdrive", speed, 1.5, 150},
        {"mm/s to mm/min", per_min, 0.5, 30},
        {"mm/s to mm/min large", per_min, 100.0, 6000},
    };
    for (const auto& c : cases) {
        CAPTURE(c.name);
        CHECK(c.convert(c.input) == c.expected);
    }
}
