// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Versioned config migrations.

#include "app_constants.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "config_migrations.h"
#include "test_helpers/config_migration_fixture.h"
#include "wizard_config_paths.h"

#include <filesystem>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

using helix::test::ConfigMigrationFixture;

namespace {

/// Runs the ladder over @p doc as a document stamped @p from_version.
json migrate(int from_version, json doc) {
    doc["config_version"] = from_version;
    helix::config::detail::run_versioned_migrations(doc, "");
    REQUIRE(doc["config_version"] == kCurrentConfigVersion);
    return doc;
}

} // namespace

// v17 -> v18: touch-calibration recheck

TEST_CASE_METHOD(ConfigMigrationFixture,
                 "Config migration v18: does not throw when calibration is absent",
                 "[config][migration]") {
    json v17 = {{"config_version", 17},
                {"active_printer_id", "default"},
                {"input", {{"touch_device", "/dev/input/event0"}}}};
    REQUIRE_NOTHROW(write_and_init(v17));

    REQUIRE(config.get<bool>("/input/calibration/recheck_pending", false) == true);
    // Sibling input data preserved.
    REQUIRE(config.get<std::string>("/input/touch_device", "") == "/dev/input/event0");
}

TEST_CASE_METHOD(ConfigMigrationFixture,
                 "Config migration v18: a seeded or packaged preset keeps its calibration",
                 "[config][migration]") {
    const json calibration = {{"calibration", {{"valid", true}, {"a", 1.66}, {"e", 1.76}}}};
    const json seed = GENERATE_COPY(
        // seed_from_moonraker_detection's C path: a preset's input/display blocks
        // plus a moonraker_host under printers/default, and no config_version.
        json{{"input", calibration},
             {"display", {{"rotate", 180}}},
             {"active_printer_id", "default"},
             {"printers", {{"default", {{"moonraker_host", "127.0.0.1"}}}}}},
        // A preset shipped as the release tarball's settings.json, on a fresh
        // install with no rolling backup to restore.
        json{{"preset", "artillery-m1-pro"},
             {"wizard_completed", false},
             {"input", calibration},
             {"printer", {{"heaters", {{"bed", "heater_bed"}, {"hotend", "extruder"}}}}}},
        // seed_full_preset_for_printer's B path: the device blocks, the preset's
        // printer block under printers/default, and the root preset marker.
        json{{"input", calibration},
             {"display", {{"rotate", 180}}},
             {"active_printer_id", "default"},
             {"preset", "sovol_sv06_ace"},
             {"printers",
              {{"default", {{"wizard_completed", false}, {"heaters", {{"bed", "heater_bed"}}}}}}}});
    CAPTURE(seed.dump());
    write_and_init(seed);

    REQUIRE(config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE_FALSE(config.get<bool>("/input/calibration/recheck_pending", false));
    REQUIRE(config.get<bool>("/input/calibration/valid", false));
}

TEST_CASE_METHOD(ConfigMigrationFixture,
                 "Config migration v18: a versionless user config with a finished wizard is "
                 "rechecked",
                 "[config][migration]") {
    // v0.9.10 and earlier wrote no config_version: a single /printer, the
    // wizard flag at the root, and the wizard's affine under /display.
    json user = {{"wizard_completed", true},
                 {"printer", {{"moonraker_host", "192.168.1.50"}}},
                 {"display", {{"calibration", {{"valid", true}, {"a", 1.5}, {"e", 1.7}}}}}};
    write_and_init(user);

    REQUIRE(config.get<int>("/config_version") == kCurrentConfigVersion);
    REQUIRE(config.get<bool>("/input/calibration/valid", false));
    REQUIRE(config.get<bool>("/input/calibration/recheck_pending", false));
}

// v22: a root filament setting is read per printer, so it fans out to each of them

TEST_CASE("v22 fans the root value out to EVERY printer", "[config][migration]") {
    const json config =
        migrate(21, {{"active_printer_id", "a"},
                     {"filament", {{"cooldown_delay_seconds", 30}}},
                     {"printers",
                      {{"show_printer_switcher", true}, // mixed-map sibling, must be skipped
                       {"a", {{"moonraker_host", "10.0.0.1"}}},
                       {"b", {{"moonraker_host", "10.0.0.2"}}}}}});

    CHECK(config["printers"]["a"]["filament"]["cooldown_delay_seconds"] == 30);
    CHECK(config["printers"]["b"]["filament"]["cooldown_delay_seconds"] == 30);
    CHECK(config["printers"]["show_printer_switcher"] == true);
}

// v25: phase history is keyed by phase name. Stored ordinals are the ones from
// before SOAKING took slot 4.

TEST_CASE("v25 re-keys stored phase ordinals to phase names", "[config][migration]") {
    const json config = migrate(24, {{"print_start_history",
                                      {{"entries", json::array({
                                                       {{"total", 300},
                                                        {"temp_bucket", 1},
                                                        {"phases",
                                                         {{"2", 31},   // HOMING
                                                          {"5", 62},   // QGL
                                                          {"6", 47},   // Z_TILT
                                                          {"7", 93},   // BED_MESH
                                                          {"8", 21},   // CLEANING
                                                          {"9", 16}}}} // PURGING
                                                   })}}}});
    const json& entry = config["print_start_history"]["entries"][0];
    const json& phases = entry["phases"];
    INFO("phases after migration: " << phases.dump());

    CHECK(phases == json{{"HOMING", 31},
                         {"QGL", 62},
                         {"Z_TILT", 47},
                         {"BED_MESH", 93},
                         {"CLEANING", 21},
                         {"PURGING", 16}});
    CHECK(entry["total"] == 300);
    CHECK(entry["temp_bucket"] == 1);
}

TEST_CASE("v25 drops an unknown ordinal and tolerates entries without phases",
          "[config][migration]") {
    const json config = migrate(
        24, {{"print_start_history",
              {{"entries", json::array({{{"total", 90}},
                                        {{"phases", json::array()}},
                                        {{"total", 60}, {"phases", {{"2", 30}, {"97", 5}}}}})}}}});
    CHECK(config["print_start_history"]["entries"][2]["phases"] == json{{"HOMING", 30}});
}

// v26: the completion alert is the Off/Notification/Alert int, never a bool

TEST_CASE("v26 maps a stored boolean onto the alert mode and leaves a stored int alone",
          "[config][migration]") {
    struct Case {
        json stored;
        helix::CompletionAlertMode mode;
    };
    // 1 (Notification) is a choice made through the UI, never the boolean.
    const auto c = GENERATE(Case{true, helix::CompletionAlertMode::ALERT},
                            Case{false, helix::CompletionAlertMode::OFF},
                            Case{1, helix::CompletionAlertMode::NOTIFICATION});
    CAPTURE(c.stored.dump());
    const json config = migrate(25, {{"completion_alert", c.stored}});
    CHECK(config["completion_alert"] == static_cast<int>(c.mode));
}

// v27: a stored scroll_throw of 25 is the old shipped default, not a user's choice

TEST_CASE("v27 scroll_throw decision: only the old default moves", "[config][migration]") {
    using helix::config::detail::migrated_scroll_throw;

    SECTION("a stored 25 takes the ESP32 default") {
        CHECK(migrated_scroll_throw(25, 35) == 35);
    }
    SECTION("any other stored value is the user's") {
        CHECK(migrated_scroll_throw(40, 35) == 40);
        CHECK(migrated_scroll_throw(24, 35) == 24);
        CHECK(migrated_scroll_throw(35, 35) == 35);
    }
    SECTION("where the platform default is 25 nothing changes") {
        CHECK(migrated_scroll_throw(25, 25) == 25);
    }
}

// v28: /display/screensaver_type holds a stable saver name

namespace {

json screensaver_after_v28(const json& stored) {
    return migrate(27,
                   {{"display", {{"screensaver_type", stored}}}})["display"]["screensaver_type"];
}

} // namespace

TEST_CASE("v28 turns a legacy screensaver type number into its name",
          "[config][migration][screensaver_setting]") {
    CHECK(screensaver_after_v28(0) == "off");
    CHECK(screensaver_after_v28(1) == "toasters");
    CHECK(screensaver_after_v28(7) == "maze");
    CHECK(screensaver_after_v28(8) == "hyperspace");
    CHECK(screensaver_after_v28(9) == "flipclock");
}

TEST_CASE("v28 turns an out-of-range screensaver number into the default saver",
          "[config][migration][screensaver_setting]") {
    CHECK(screensaver_after_v28(10) == "flipclock");
    CHECK(screensaver_after_v28(-3) == "flipclock");
}

TEST_CASE("v28 leaves a stored name and every other value as it is",
          "[config][migration][screensaver_setting]") {
    CHECK(screensaver_after_v28("maze") == "maze");
    CHECK(screensaver_after_v28("Hyperspace") == "Hyperspace");
    CHECK(screensaver_after_v28("lava lamp") == "lava lamp");
    CHECK(screensaver_after_v28(true) == true);
    CHECK(screensaver_after_v28(7.5) == 7.5);
}

// v29 and v30: AMS settings move to backend-neutral keys

namespace {

json printers_after(int from_version, json printers) {
    return migrate(from_version, {{"printers", std::move(printers)}})["printers"];
}

} // namespace

TEST_CASE("v29 moves each printer's afc_unload_after_print to unload_after_print",
          "[config][migration][unload_after_print]") {
    json printers = printers_after(28, {{"a", {{"ams", {{"afc_unload_after_print", true}}}}},
                                        {"b", {{"ams", {{"afc_unload_after_print", false}}}}}});
    CHECK(printers["a"]["ams"]["unload_after_print"] == true);
    CHECK_FALSE(printers["a"]["ams"].contains("afc_unload_after_print"));
    CHECK(printers["b"]["ams"]["unload_after_print"] == false);
    CHECK_FALSE(printers["b"]["ams"].contains("afc_unload_after_print"));
}

TEST_CASE("v29 keeps a printer's existing unload_after_print",
          "[config][migration][unload_after_print]") {
    json printers = printers_after(
        28, {{"a", {{"ams", {{"afc_unload_after_print", false}, {"unload_after_print", true}}}}}});
    CHECK(printers["a"]["ams"]["unload_after_print"] == true);
    CHECK_FALSE(printers["a"]["ams"].contains("afc_unload_after_print"));
}

TEST_CASE("v30 moves each printer's qidi_eject_* to eject_*", "[config][migration][eject]") {
    json printers = printers_after(
        29, {{"a", {{"ams", {{"qidi_eject_distance", 500}, {"qidi_eject_velocity", 60}}}}},
             {"b", {{"ams", {{"qidi_eject_distance", 1200}}}}}});
    CHECK(printers["a"]["ams"]["eject_distance"] == 500);
    CHECK(printers["a"]["ams"]["eject_velocity"] == 60);
    CHECK_FALSE(printers["a"]["ams"].contains("qidi_eject_distance"));
    CHECK_FALSE(printers["a"]["ams"].contains("qidi_eject_velocity"));
    CHECK(printers["b"]["ams"]["eject_distance"] == 1200);
    CHECK_FALSE(printers["b"]["ams"].contains("eject_velocity"));
    CHECK_FALSE(printers["b"]["ams"].contains("qidi_eject_distance"));
}

// v31: screen sharing moves from the root into the active printer only

TEST_CASE("v31 gives sharing to the active printer only", "[config][migration][remote_screen]") {
    json config = migrate(
        30, {{"active_printer_id", "b"},
             {"remote_screen", {{"enabled", true}, {"control", true}, {"port", 7130}}},
             {"printers",
              {{"show_printer_switcher", true}, {"a", json::object()}, {"b", json::object()}}}});
    CHECK(config["printers"]["b"]["remote_screen"]["enabled"] == true);
    CHECK(config["printers"]["b"]["remote_screen"]["control"] == true);
    CHECK_FALSE(config["printers"]["a"].contains("remote_screen"));
    CHECK_FALSE(config["remote_screen"].contains("enabled"));
    CHECK_FALSE(config["remote_screen"].contains("control"));
    CHECK(config["remote_screen"]["port"] == 7130);
}

TEST_CASE("v31 keeps a printer's own sharing value", "[config][migration][remote_screen]") {
    json config = migrate(30, {{"active_printer_id", "a"},
                               {"remote_screen", {{"enabled", true}}},
                               {"printers", {{"a", {{"remote_screen", {{"enabled", false}}}}}}}});
    CHECK(config["printers"]["a"]["remote_screen"]["enabled"] == false);
    CHECK_FALSE(config["remote_screen"].contains("enabled"));
}

// v32: an AD5X's runout_sensor entry, which no Klipper object answers to, gives way to
// head_switch_sensor

namespace {

constexpr const char* kStale = "filament_switch_sensor runout_sensor";
constexpr const char* kHead = "filament_switch_sensor head_switch_sensor";

json sensor(const char* klipper_name, const char* role, bool enabled = true) {
    return {
        {"klipper_name", klipper_name}, {"role", role}, {"type", "switch"}, {"enabled", enabled}};
}

json printer_with(json printer_fields, json sensors) {
    printer_fields["filament_sensors"] = {{"master_enabled", true}, {"sensors", sensors}};
    return printer_fields;
}

const json& sensors_of(const json& config, const char* printer_id) {
    return config["printers"][printer_id]["filament_sensors"]["sensors"];
}

} // namespace

TEST_CASE("v32 drops an AD5X's runout_sensor beside head_switch_sensor",
          "[config][migration][ad5x]") {
    json config = migrate(
        31,
        {{"active_printer_id", "a"},
         {"printers",
          {{"a", printer_with({{"type", "FlashForge Adventurer 5X"}},
                              json::array({sensor(kStale, "runout"), sensor(kHead, "none")}))}}}});
    const json& sensors = sensors_of(config, "a");
    REQUIRE(sensors.size() == 1);
    CHECK(sensors[0]["klipper_name"] == kHead);
    CHECK(sensors[0]["role"] == "none");
}

TEST_CASE("v32 renames a lone runout_sensor and keeps the user's choices",
          "[config][migration][ad5x]") {
    json config =
        migrate(31, {{"active_printer_id", "a"},
                     {"printers",
                      {{"a", printer_with({{"preset", "ad5x"}},
                                          json::array({sensor(kStale, "runout", false)}))}}}});
    const json& sensors = sensors_of(config, "a");
    REQUIRE(sensors.size() == 1);
    CHECK(sensors[0]["klipper_name"] == kHead);
    CHECK(sensors[0]["role"] == "runout");
    CHECK(sensors[0]["enabled"] == false);
}

TEST_CASE("v32 leaves runout_sensor on a printer that is not an AD5X",
          "[config][migration][ad5x]") {
    json config = migrate(
        31,
        {{"active_printer_id", "a"},
         {"printers",
          {{"a", printer_with({{"type", "Voron 2.4"}},
                              json::array({sensor(kStale, "runout"), sensor(kHead, "none")}))}}}});
    const json& sensors = sensors_of(config, "a");
    REQUIRE(sensors.size() == 2);
    CHECK(sensors[0]["klipper_name"] == kStale);
}

TEST_CASE("v32 reads a root ad5x preset for the active printer unless its type says otherwise",
          "[config][migration][ad5x]") {
    struct Row {
        const char* type; // the active printer's own, or null
        const char* expected;
    };
    const Row row = GENERATE(Row{nullptr, kHead}, Row{"Voron 2.4", kStale});
    CAPTURE(row.expected);
    json active = printer_with(json::object(), json::array({sensor(kStale, "runout")}));
    if (row.type != nullptr) {
        active["type"] = row.type;
    }
    const json config =
        migrate(31, {{"preset", "ad5x"},
                     {"active_printer_id", "b"},
                     {"printers",
                      {{"a", printer_with(json::object(), json::array({sensor(kStale, "runout")}))},
                       {"b", active}}}});
    CHECK(sensors_of(config, "a")[0]["klipper_name"] == kStale);
    CHECK(sensors_of(config, "b")[0]["klipper_name"] == row.expected);
}

// v33: an AD5M Pro set up from the Forge-X or Z-Mod preset gets the side fan as its aux fan,
// and on Z-Mod loses the chamber and exhaust roles naming fans the firmware never exposes

namespace {

constexpr const char* kSideFan = "fan_generic chamber_fan";
constexpr const char* kCirculation = "fan_generic internal_fan";
constexpr const char* kExhaust = "fan_generic external_fan";

json old_preset_fans() {
    return {{"hotend", "heater_fan heat_fan"},
            {"part", "fan_generic fanM106"},
            {"chamber", kSideFan},
            {"exhaust", kExhaust},
            {"aux", kCirculation}};
}

json single_printer(json printer) {
    return {{"active_printer_id", "a"}, {"printers", {{"a", printer}}}};
}

} // namespace

TEST_CASE("v33 swaps a Forge-X AD5M Pro's aux and chamber fans, found by preset or type",
          "[config][migration][ad5m]") {
    const json marker = GENERATE(json{{"preset", "ad5m_pro_forgex"}},
                                 json{{"type", "FlashForge Adventurer 5M Pro (ForgeX)"}});
    CAPTURE(marker.dump());
    json printer = marker;
    printer["fans"] = old_preset_fans();
    const json config = migrate(32, single_printer(printer));
    const json& fans = config["printers"]["a"]["fans"];
    CHECK(fans["aux"] == kSideFan);
    CHECK(fans["chamber"] == kCirculation);
    CHECK(fans["exhaust"] == kExhaust);
    CHECK(fans["part"] == "fan_generic fanM106");
}

TEST_CASE("v33 keeps the fan roles a user chose", "[config][migration][ad5m]") {
    struct Row {
        const char* preset;
        json chosen; // the user's changes to the preset's fans
        json moved;  // what the migration still changes
    };
    const Row rows[] = {
        {"ad5m_pro_zmod",
         {{"chamber", "fan_generic nevermore"}, {"exhaust", ""}},
         {{"aux", kSideFan}}},
        {"ad5m_pro_forgex", {{"aux", "fan_generic bed_fan"}}, json::object()},
        {"ad5m_pro_forgex", {{"chamber", "fan_generic nevermore"}}, json::object()},
    };
    for (const Row& row : rows) {
        CAPTURE(row.preset, row.chosen.dump());
        json fans = old_preset_fans();
        fans.update(row.chosen);
        const json config = migrate(32, single_printer({{"preset", row.preset}, {"fans", fans}}));
        json expected = fans;
        expected.update(row.moved);
        CHECK(config["printers"]["a"]["fans"] == expected);
    }
}

TEST_CASE("v33 leaves a Z-Mod AD5M Pro with the fan roles its preset ships",
          "[config][migration][ad5m]") {
    const std::filesystem::path shipped = "assets/config/presets/ad5m_pro_zmod.json";
    INFO("reading " << shipped.string() << " (tests must run from the repo root)");
    std::ifstream in(shipped);
    REQUIRE(in.good());
    const json preset = json::parse(in, nullptr, false);
    REQUIRE(preset.is_object());
    const json& shipped_fans = preset["printer"]["fans"];
    REQUIRE(shipped_fans.is_object());

    json config =
        migrate(32, single_printer({{"preset", "ad5m_pro_zmod"}, {"fans", old_preset_fans()}}));
    CHECK(config["printers"]["a"]["fans"] == shipped_fans);
}

TEST_CASE("v33 touches no other printer", "[config][migration][ad5m]") {
    for (const json& printer : {json{{"preset", "ad5m_pro"}, {"fans", old_preset_fans()}},
                                json{{"type", "FlashForge Adventurer 5M Pro"},
                                     {"fans", old_preset_fans()},
                                     {"wizard_completed", true}},
                                json{{"preset", "ad5x"}, {"fans", old_preset_fans()}},
                                json{{"preset", "ad5m_pro_zmod"},
                                     {"type", "FlashForge Adventurer 5M Pro"},
                                     {"wizard_completed", true}}}) {
        json config = migrate(32, single_printer(printer));
        INFO(printer.dump());
        CHECK(config["printers"]["a"] == printer);
    }
}

TEST_CASE("v33 reads a root-level preset marker for the active printer only",
          "[config][migration][ad5m]") {
    json config = migrate(
        32, {{"active_printer_id", "a"},
             {"preset", "ad5m_pro_zmod"},
             {"printers",
              {{"a", {{"fans", old_preset_fans()}}}, {"b", {{"fans", old_preset_fans()}}}}}});
    CHECK(config["printers"]["a"]["fans"]["aux"] == kSideFan);
    CHECK_FALSE(config["printers"]["a"]["fans"].contains("exhaust"));
    CHECK(config["printers"]["b"]["fans"] == old_preset_fans());
}

// v34: the bypass spool is a lane record in Moonraker's database; a printer's block waits
// under filament/legacy_external_spool for the import into that record

TEST_CASE("v34 retires filament/external_spool and parks each printer's for the import",
          "[config][migration][external_spool]") {
    const json config = migrate(
        33,
        {{"filament", {{"external_spool", {{"material", "PLA"}}}, {"cooldown_delay_seconds", 5}}},
         {"printers",
          {{"a", {{"filament", {{"external_spool", {{"assigned", true}}}, {"keep", 1}}}}},
           {"b", {{"name", "B"}}}}}});
    CHECK_FALSE(config["filament"].contains("external_spool"));
    CHECK(config["filament"]["cooldown_delay_seconds"] == 5);
    CHECK_FALSE(config["printers"]["a"]["filament"].contains("external_spool"));
    CHECK(config["printers"]["a"]["filament"]["legacy_external_spool"] == json{{"assigned", true}});
    CHECK(config["printers"]["a"]["filament"]["keep"] == 1);
    CHECK(config["printers"]["b"]["name"] == "B");
    CHECK_FALSE(config["printers"]["b"].contains("filament"));
}

// v35: a display sleep still at the old 20-minute default moves to one hour

TEST_CASE("v35 moves only the old 20-minute display sleep to an hour",
          "[config][migration][display_sleep]") {
    static_assert(helix::app_constants::display::kDefaultSleepSec == 3600);
    struct Row {
        int stored, expected;
    };
    for (const Row row : {Row{1200, 3600}, Row{0, 0}, Row{600, 600}, Row{1800, 1800}}) {
        CAPTURE(row.stored);
        const json config = migrate(34, {{"display", {{"sleep_sec", row.stored}}}});
        CHECK(config["display"]["sleep_sec"] == row.expected);
    }
    CHECK_FALSE(migrate(34, {{"display", json::object()}})["display"].contains("sleep_sec"));
}

// v36: a printer whose preset was merged without its wizard completing records that preset as
// applied

// The saved-type connect path merges the preset the type resolves to without saving
// its name, and resolving it needs the printer database, so the mark records the type.
TEST_CASE("v36 marks a printer whose preset was merged without the wizard as provisioned",
          "[config][migration][1888]") {
    struct Row {
        const char* preset; // or null
        std::string mark;
    };
    const Row row =
        GENERATE(Row{"cc1", "cc1"}, Row{nullptr, std::string(helix::wizard::kPresetAppliedForType) +
                                                     "Elegoo Centauri Carbon"});
    CAPTURE(row.mark);
    json added = {{"type", "Elegoo Centauri Carbon"}, {"fans", {{"part", "fan_generic aux_fan"}}}};
    if (row.preset != nullptr) {
        added["preset"] = row.preset;
    }
    const json printers = printers_after(35, {{"printer-2", added}});

    json expected = added;
    expected[helix::wizard::kPresetApplied] = row.mark;
    CHECK(printers["printer-2"] == expected);
}

TEST_CASE("v36 leaves printers it cannot call provisioned as they are",
          "[config][migration][1888]") {
    const json printers = {
        {"wizard_done", {{"type", "Voron 2.4"}, {"preset", "voron"}, {"wizard_completed", true}}},
        {"no_type", {{"preset", "cc1"}}},
        {"marked",
         {{"type", "Elegoo Centauri Carbon"},
          {"preset", "cc1"},
          {helix::wizard::kPresetApplied, "cc1_variant"}}}};
    CHECK(printers_after(35, printers) == printers);
}

// v37: each printer's expected, optional, snapshot and seen hardware lists become one
// inventory map

namespace {

json hardware_after_v37(json hardware) {
    return printers_after(36, {{"p", {{"hardware", std::move(hardware)}}}})["p"]["hardware"];
}

} // namespace

TEST_CASE("v37 folds the hardware lists into one inventory", "[config][migration][inventory]") {
    const json hw = hardware_after_v37(
        {{"optional", {"neopixel lights", "fan"}},
         {"expected", {"fan", "heater_fan hotend_fan", "AFC"}},
         {"last_snapshot",
          {{"fans", {"fan", "fan_generic bed_fans"}}, {"sensors", {"temperature_sensor chamber"}}}},
         {"seen_fans", {"controller_fan board"}},
         {"seen_heaters", {"extruder1"}}});
    const json& inv = hw["inventory"];

    // Ignored wins over every other list.
    CHECK(inv["neopixel lights"] == "ignored");
    CHECK(inv["fan"] == "ignored");
    // An expected filament system warns when absent; any other expected name only
    // while a role names it.
    CHECK(inv["AFC"] == "acknowledged");
    CHECK(inv["heater_fan hotend_fan"] == "seen");
    // Hardware the user has lived with is never new after the upgrade.
    CHECK(inv["fan_generic bed_fans"] == "acknowledged");
    CHECK(inv["temperature_sensor chamber"] == "acknowledged");
    CHECK(inv["controller_fan board"] == "acknowledged");
    CHECK(inv["extruder1"] == "acknowledged");

    for (const char* key : {"optional", "expected", "last_snapshot", "seen_fans", "seen_heaters"}) {
        CAPTURE(key);
        CHECK_FALSE(hw.contains(key));
    }
}

TEST_CASE("v37 keeps an inventory entry already there", "[config][migration][inventory]") {
    const json hw = hardware_after_v37({{"inventory", {{"extruder1", "not_a_tool"}}},
                                        {"expected", {"extruder1"}},
                                        {"last_snapshot", "not an object"}});
    CHECK(hw["inventory"]["extruder1"] == "not_a_tool");
    CHECK(hw["inventory"].size() == 1);
}
