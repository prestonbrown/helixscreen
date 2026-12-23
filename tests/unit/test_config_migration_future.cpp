// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A config_version newer than this build (a channel switch back to an older binary)
// is neither migrated nor stamped. A stamp rolled backward, as builds before
// 0.99.112 did, replays the ladder over data already in the new shape.

#include "../test_helpers/sample_checks.h"
#include "config.h"
#include "test_helpers/config_migration_fixture.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;

namespace {

class MigrationFutureFixture : public helix::test::ConfigMigrationFixture {
  protected:
    /// One boot of a build against @p contents: write it, run the real load +
    /// migration path on a throwaway Config, flush, and hand back the document
    /// that ended up on disk.
    ///
    /// A fresh Config per call rather than the fixture's member, because these
    /// tests boot repeatedly against the same file and a reused instance would
    /// carry the previous boot's in-memory document into the next assertion.
    json boot(const json& contents) const {
        {
            std::ofstream f(config_path);
            f << contents.dump(2);
        }
        Config c;
        c.init(config_path);
        c.save();
        c.clear_path();
        std::ifstream f(config_path);
        return json::parse(f);
    }

    /// Boot against @p doc with its version stamp rewritten to @p stamp — i.e.
    /// what an upgrade back to this build sees after an older build stamped the
    /// config down to its own version.
    json replay_from(const json& doc, int stamp) const {
        json rolled = doc;
        rolled["config_version"] = stamp;
        return boot(rolled);
    }

    /// Read the on-disk document directly, bypassing Config's accessors, so a
    /// test can prove what was actually persisted.
    json read_raw() const {
        std::ifstream f(config_path);
        return json::parse(f);
    }
};

/// A config as a NEWER build would have written it: a version this build has
/// never heard of, plus a settings block introduced after this build shipped.
json future_config(int version) {
    return json{{"config_version", version},
                {"active_printer_id", "voronv2"},
                {"appearance", {{"show_widget_labels", true}}},
                // A key this build knows nothing about — stands in for whatever
                // the devel track added.
                {"feature_from_the_future", {{"enabled", true}, {"threshold", 42}}},
                {"printers", {{"voronv2", {{"moonraker_host", "192.168.1.112"}}}}}};
}

/// A lived-in config in the current shape, with several values set to what a
/// migration's trigger looks for, so a replay is visible rather than a no-op.
json populated_config() {
    return json{
        {"config_version", kCurrentConfigVersion},
        {"active_printer_id", "voronv2"},
        {"sounds_enabled", true},
        {"brightness", 50},
        {"dark_mode", true},
        {"telemetry_enabled", true},
        {"wizard_completed", true},
        {"input",
         {{"jitter_threshold", 15},
          {"scroll_limit", 10},
          {"touch_device", "/dev/input/event3"},
          {"calibration",
           {{"a", 1.0021},
            {"b", 0.0013},
            {"c", -4.5},
            {"d", 0.0009},
            {"e", 0.9987},
            {"f", 2.25},
            {"valid", true},
            {"recheck_pending", false}}}}},
        {"display",
         {{"sleep_sec", 900},
          {"dim_sec", 300},
          {"dim_brightness", 25},
          {"rotate", 0},
          {"drm_device", "/dev/dri/card0"},
          {"gcode_render_mode", 1},
          {"screensaver_type", "toasters"},
          {"sleep_backlight_off", false},
          {"hardware_blank", 0}}},
        {"preset_materials",
         json::array({json{{"type", "PLA"}, {"brand", "GenericCo"}, {"nozzle_temp", 210}},
                      json{{"type", "PETG"}, {"brand", "GenericCo"}, {"nozzle_temp", 240}},
                      json{{"type", "ABS"}}, json{{"type", "TPU"}}})},
        {"thermal",
         {{"rates", {{"extruder", {{"heat_rate", 2.75}}}, {"heater_bed", {{"heat_rate", 0.55}}}}}}},
        {"calibration", {{"pid_history", {{"extruder", {{"oscillation_duration", 12.5}}}}}}},
        {"print_start_history",
         {{"entries",
           json::array({json{{"total", 88.0}, {"phases", {{"HOMING", 3.0}, {"QGL", 40.0}}}}})}}},
        {"console", {{"filter_temps", true}, {"filter_user_add", json::array({"prefix:KEEP"})}}},
        {"scanner", {{"usb_vendor_product", "1a2b:3c4d"}, {"keymap", "qwerty"}}},
        {"printers",
         {{"show_printer_switcher", true},
          {"voronv2",
           {{"moonraker_host", "10.0.0.11"},
            {"moonraker_port", 7125},
            {"name", "Voron V2"},
            {"type", "Voron 2.4"},
            {"wizard_completed", true},
            {"preset", "voron"},
            {"printer_image", "shipped:voron-v2"},
            {"appearance", {{"toolhead_style", 2}}},
            {"detection", {{"policy_u1", 1}}},
            {"heaters",
             {{"bed", "heater_bed"},
              {"hotend", "extruder"},
              {"chamber", "heater_generic chamber"}}},
            {"temp_sensors", {{"chamber", "temperature_sensor chamber"}}},
            {"leds",
             {{"selected", json::array({"neopixel caselight"})},
              {"selected_strips", json::array({"neopixel caselight"})},
              {"last_color", "#FF8800"},
              {"last_brightness", 70},
              {"color_presets", json::array({"#FFFFFF", "#FF0000"})},
              {"led_on_at_start", true},
              {"auto_state", {{"enabled", true}, {"mappings", {{"printing", "#00FF00"}}}}}}},
            {"panel_widgets",
             {{"home",
               {{"pages", json::array({json{
                              {"widgets", json::array({json{{"id", "power_device:1"},
                                                            {"config", {{"device", "__all__"}}}},
                                                       json{{"id", "temperature"}}})}}})}}}}},
            {"default_macros",
             {{"cooldown", "TURN_OFF_HEATERS"},
              {"load_filament", {{"macro", "LOAD"}, {"params", "LEN=100"}}}}},
            {"filament_sensors",
             {{"master_enabled", true},
              {"sensors", json::array({"filament_switch_sensor runout"})}}},
            {"filament_slots",
             {{"0", {{"material", "PLA"}, {"color", "#00AAFF"}, {"brand", "GenericCo"}}}}}}},
          {"prusamk4",
           {{"moonraker_host", "10.0.0.12"},
            {"name", "MK4"},
            {"printer_image", "shipped:voron-v0"},
            {"appearance", {{"toolhead_style", 3}}},
            {"detection", {{"policy_u1", 1}}},
            {"leds", {{"selected", json::array()}}}}}}}};
}

/// Every setting in populated_config() that NO migration targets — the bulk of
/// a real user's config. None of these may change at any replay depth.
const std::vector<std::pair<std::string, json>>& untargeted_settings() {
    static const std::vector<std::pair<std::string, json>> settings = {
        {"/active_printer_id", "voronv2"},
        {"/dark_mode", true},
        {"/telemetry_enabled", true},
        {"/input/scroll_limit", 10},
        {"/input/touch_device", "/dev/input/event3"},
        {"/input/calibration/a", 1.0021},
        {"/input/calibration/f", 2.25},
        {"/input/calibration/valid", true},
        {"/display/sleep_sec", 900},
        {"/display/dim_brightness", 25},
        {"/display/drm_device", "/dev/dri/card0"},
        {"/preset_materials/0/brand", "GenericCo"},
        {"/preset_materials/1/nozzle_temp", 240},
        {"/thermal/rates/extruder/heat_rate", 2.75},
        {"/calibration/pid_history/extruder/oscillation_duration", 12.5},
        {"/print_start_history/entries/0/total", 88.0},
        {"/print_start_history/entries/0/phases/QGL", 40.0},
        {"/console/filter_user_add/0", "prefix:KEEP"},
        {"/scanner/usb_vendor_product", "1a2b:3c4d"},
        {"/scanner/keymap", "qwerty"},
        {"/printers/show_printer_switcher", true},
        {"/printers/voronv2/moonraker_host", "10.0.0.11"},
        {"/printers/voronv2/moonraker_port", 7125},
        {"/printers/voronv2/name", "Voron V2"},
        {"/printers/voronv2/preset", "voron"},
        {"/printers/voronv2/printer_image", "shipped:voron-v2"},
        {"/printers/voronv2/detection/policy_u1", 1},
        {"/printers/voronv2/heaters/chamber", "heater_generic chamber"},
        {"/printers/voronv2/temp_sensors/chamber", "temperature_sensor chamber"},
        {"/printers/voronv2/leds/selected/0", "neopixel caselight"},
        {"/printers/voronv2/leds/last_color", "#FF8800"},
        {"/printers/voronv2/leds/last_brightness", 70},
        {"/printers/voronv2/leds/color_presets/1", "#FF0000"},
        {"/printers/voronv2/leds/auto_state/mappings/printing", "#00FF00"},
        {"/printers/voronv2/panel_widgets/home/pages/0/widgets/0/id", "power_device:1"},
        {"/printers/voronv2/panel_widgets/home/pages/0/widgets/0/config/device", "__all__"},
        {"/printers/voronv2/default_macros/cooldown", "TURN_OFF_HEATERS"},
        {"/printers/voronv2/default_macros/load_filament/params", "LEN=100"},
        {"/printers/voronv2/filament_sensors/sensors/0", "filament_switch_sensor runout"},
        {"/printers/voronv2/filament_slots/0/material", "PLA"},
        {"/printers/voronv2/filament_slots/0/color", "#00AAFF"},
        {"/printers/prusamk4/moonraker_host", "10.0.0.12"},
        {"/printers/prusamk4/printer_image", "shipped:voron-v0"},
    };
    return settings;
}

void check_untargeted_survived(const json& doc, int stamp) {
    helix::test::SampleChecks samples;
    const auto& settings = untargeted_settings();
    for (const auto& [pointer, expected] : settings) {
        const json::json_pointer ptr(pointer);
        const std::string label =
            "replayed from stamp " + std::to_string(stamp) + ", setting " + pointer;
        SAMPLE_REQUIRE(samples, doc.contains(ptr), label);
        SAMPLE_CHECK(samples, doc.at(ptr) == expected, label);
    }
    samples.done(settings.size() * 2);
}

} // namespace

TEST_CASE_METHOD(MigrationFutureFixture,
                 "Config migration: unknown keys from a newer build survive a save",
                 "[config][migration]") {
    const int future = kCurrentConfigVersion + 1;
    write_and_init(future_config(future));

    // The older build reads and writes settings it knows about...
    config.set<bool>("/appearance/show_widget_labels", false);
    REQUIRE(config.save());

    // ...and the block it has never heard of is still on disk afterwards. If
    // this fails, switching channels back and forth silently destroys settings.
    json raw = read_raw();
    REQUIRE(raw.contains("feature_from_the_future"));
    CHECK(raw["feature_from_the_future"]["enabled"] == true);
    CHECK(raw["feature_from_the_future"]["threshold"] == 42);

    // And the version is still the future one, not ours.
    CHECK(raw["config_version"] == future);

    // The known key really was written (proves the save actually happened and
    // the assertions above are not passing against an untouched file).
    CHECK(raw["appearance"]["show_widget_labels"] == false);
}

TEST_CASE_METHOD(MigrationFutureFixture,
                 "Config round trip: a populated config is byte-identical after repeated boots",
                 "[config][migration][roundtrip]") {
    // Booting the same build twice must be a fixed point. Everything below
    // compares a replay against this, so if the no-op case is not stable the
    // rest of the file is measuring noise.
    const json first = boot(populated_config());
    const json second = boot(first);

    CHECK(second == first);
    CHECK(first["config_version"] == kCurrentConfigVersion);
    check_untargeted_survived(first, kCurrentConfigVersion);
}

// Stamps below kMinMigratableConfigVersion are not replayed (init() starts from
// defaults), and stamp 0 takes the tarball-default restore path instead.

TEST_CASE_METHOD(MigrationFutureFixture,
                 "Config round trip: settings no migration targets survive every stamp rollback",
                 "[config][migration][roundtrip]") {
    const json baseline = boot(populated_config());

    for (int stamp = kCurrentConfigVersion - 1; stamp >= kMinMigratableConfigVersion; --stamp) {
        const json replayed = replay_from(baseline, stamp);

        // The replay must re-stamp to current; a config stuck at an old version
        // would replay again on every subsequent boot.
        INFO("replayed from stamp " << stamp);
        CHECK(replayed["config_version"] == kCurrentConfigVersion);

        check_untargeted_survived(replayed, stamp);
    }
}

// Pre-migration snapshot (#1305): a migrating boot keeps the document it
// started from beside settings.json, since the save that follows refreshes the
// rolling backup with the migrated one.

namespace {

std::string read_bytes(const std::string& file) {
    std::ifstream f(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE_METHOD(MigrationFutureFixture,
                 "Config: a migrating boot snapshots the original document first",
                 "[config][migration][backup]") {
    json old_doc = populated_config();
    old_doc["config_version"] = kCurrentConfigVersion - 1;
    const std::string original = old_doc.dump(2);
    std::ofstream(config_path) << original;
    config.init(config_path);

    const std::string snapshot = config_path + ".pre-migration";
    REQUIRE(fs::exists(snapshot));
    CHECK(read_bytes(snapshot) == original);
    CHECK(read_raw()["config_version"] == kCurrentConfigVersion);
}

TEST_CASE_METHOD(MigrationFutureFixture,
                 "Config: a boot with nothing to migrate writes no snapshot",
                 "[config][migration][backup]") {
    SECTION("current version") {
        write_and_init(populated_config());
    }
    SECTION("future version") {
        write_and_init(future_config(kCurrentConfigVersion + 1));
    }
    SECTION("unversioned packaged default") {
        json packaged = populated_config();
        packaged.erase("config_version");
        write_and_init(packaged);
    }
    CHECK_FALSE(fs::exists(config_path + ".pre-migration"));
}

TEST_CASE_METHOD(MigrationFutureFixture,
                 "Config: a snapshot at the starting version outlives a repeat migrating boot",
                 "[config][migration][backup]") {
    // A migration that throws leaves settings.json partly migrated but still
    // stamped with its starting version, so the next boot migrates from that
    // version again. The copy taken before the first attempt is the original.
    const std::string snapshot = config_path + ".pre-migration";
    json old_doc = populated_config();
    old_doc["config_version"] = kCurrentConfigVersion - 1;

    SECTION("a snapshot at the same version is kept") {
        const std::string original =
            json{{"config_version", kCurrentConfigVersion - 1}, {"marker", "original"}}.dump();
        std::ofstream(snapshot) << original;
        write_and_init(old_doc);
        CHECK(read_bytes(snapshot) == original);
    }
    SECTION("a snapshot from an older version is replaced") {
        std::ofstream(snapshot) << json{
            {"config_version", kCurrentConfigVersion - 2},
            {"marker", "older"}}.dump();
        write_and_init(old_doc);
        CHECK(read_bytes(snapshot) == old_doc.dump(2));
    }
}
