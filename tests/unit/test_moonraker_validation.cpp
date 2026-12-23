// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/api/moonraker_api_internal.h"
#include "filament_database.h"
#include "i_moonraker_api.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace moonraker_internal;

TEST_CASE("is_safe_path() takes relative paths and refuses traversal and parser characters",
          "[moonraker_validation][path][security]") {
    const struct {
        std::string path;
        bool safe;
    } rows[] = {
        {"file.gcode", true},
        {"a/b/c/d/file.gcode", true},
        {"my models/test file.gcode", true},
        {"my_models/test-file_v2.gcode", true},
        {"file.v1.2.gcode", true},
        {"", false},
        {"../etc/passwd", false},
        {"models/../../../etc/passwd", false},
        {"models/..", false},
        {"/etc/passwd", false},
        {"/", false},
        {"C:/Windows/System32", false},
        {"d:/data", false},
        {"file|exploit", false},
        {"file<exploit", false},
        {"file>exploit", false},
        {"*.gcode", false},
        {"file?.gcode", false},
        {std::string("file\0.gcode", 11), false},
        {"file\nname", false},
        {"file\tname", false},
        {"file\rname", false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.path);
        CHECK(is_safe_path(r.path) == r.safe);
    }
}

TEST_CASE("is_safe_identifier() takes Klipper object names only",
          "[moonraker_validation][identifier][security]") {
    const struct {
        const char* name;
        bool safe;
    } rows[] = {
        {"extruder1", true},
        {"heater_bed", true},
        {"heater_generic chamber", true},
        {"MyHeater", true},
        {"", false},
        {"heater;G28", false},
        {"heater\nG28", false},
        {"heater\rG28", false},
        {"../etc", false},
        {"heater!", false},
        {"heater@bed", false},
        {"heater#1", false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.name);
        CHECK(is_safe_identifier(r.name) == r.safe);
    }
}

// A spool save sends the material to AFC or Happy Hare. Text params are wider, and
// always go out quoted.
TEST_CASE("material and text params refuse every character Klipper acts on",
          "[moonraker_validation][material][security][gcode_param]") {
    const struct {
        std::string value;
        bool material;
        bool text;
    } rows[] = {
        {"PLA", true, true},
        {"PLA+", true, true},
        {"PA6-CF", true, true},
        {"Silk PLA", true, true},
        {"PLA 1.75", true, true},
        {"PA (dry)", true, true},
        {"PC/ABS", true, true},
        {"wood_fill", true, true},
        {"PLA+ 2.0 (Gold)", true, true},
        {"Overture's", false, true},
        {"Matte PLA, Black", false, true},
        {"R&D", false, true},
        {"PLA LANE=lane2", false, true}, // unquoted, a second parameter
        {"", false, false},
        {"PLA;G28", false, false},
        {"PLA\nG28", false, false},
        {"PLA\rG28", false, false},
        {"PLA\tG28", false, false},
        {std::string("PLA\0G28", 7), false, false},
        {"PLA \x01", false, false},
        {"PLA \x7f", false, false},
        {"Red #1", false, false},
        {"PLA*42", false, false},
        {"PLA\" EXTRUDE=1 X=\"", false, false},
        {"PLA\\", false, false},
        {"Gr\xc3\xbcn", false, false},
        {"PolyTerra\xe2\x84\xa2", false, false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.value);
        CHECK(helix::IMoonrakerAPI::is_safe_material_param(r.value) == r.material);
        CHECK(helix::IMoonrakerAPI::is_safe_text_param(r.value) == r.text);
    }
    // An apostrophe unquoted opens a quote for Klipper's shlex: every value is quoted.
    CHECK(helix::IMoonrakerAPI::quoted_gcode_param_value("Overture's") == "\"Overture's\"");
    CHECK(helix::IMoonrakerAPI::quoted_gcode_param_value("Polymaker") == "\"Polymaker\"");
    // shlex reads a backslash inside double quotes as an escape for '"' and '\'.
    CHECK(helix::IMoonrakerAPI::quoted_gcode_param_value("say \"hi\" a\\b") ==
          "\"say \\\"hi\\\" a\\\\b\"");
}

TEST_CASE("is_safe_material_param() accepts every material HelixScreen offers",
          "[moonraker_validation][material]") {
    // Any name the filament
    // database offers must survive the validator that persists it, or picking it
    // in the UI silently writes nothing.
    for (const auto& mat : *filament::materials()) {
        INFO("material: " << mat.name);
        REQUIRE(is_safe_material_param(mat.name) == true);
    }
}

TEST_CASE("gcode_param_value() quotes only what Klipper would tokenize",
          "[moonraker_validation][material]") {
    SECTION("values without whitespace go out unchanged") {
        REQUIRE(gcode_param_value("PLA") == "PLA");
        REQUIRE(gcode_param_value("PLA+") == "PLA+");
        REQUIRE(gcode_param_value("PA6-CF") == "PA6-CF");
    }

    SECTION("values with whitespace are quoted so shlex keeps them as one token") {
        REQUIRE(gcode_param_value("Silk PLA") == "\"Silk PLA\"");
        REQUIRE(gcode_param_value("Matte PLA") == "\"Matte PLA\"");
    }
}

// A power device is a config section name such as `[power -Power-]` (#1241), and it
// is percent-encoded into a query string, so only control characters are refused.
TEST_CASE("is_safe_url_param() is looser than is_safe_identifier for power devices",
          "[moonraker_validation][url_param][security][1241]") {
    const struct {
        std::string value;
        bool safe;
    } rows[] = {
        {"-Power-", true},
        {"shelly.plug.1", true},
        {"Printer PSU", true},
        {"Light (Back)", true},
        {"psu[0]", true},
        {"psu;light", true},
        {"a&b=c", true},
        {"100%", true},
        {"Beleuchtung Küche", true},
        {"电源", true},
        {"", false},
        {"psu\nX-Evil: 1", false},
        {"psu\rX-Evil: 1", false},
        {"psu\tlight", false},
        {std::string("psu\0light", 9), false},
        {"psu\x7F", false},
        {"psu\x01", false},
        {"\x1B[31mpsu", false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.value);
        CHECK(is_safe_url_param(r.value) == r.safe);
    }
    CHECK_FALSE(is_safe_identifier("-Power-"));
}

TEST_CASE("is_valid_axis() accepts X, Y, Z and E in either case", "[moonraker_validation][axis]") {
    for (char axis : std::string("XYZExyze")) {
        CAPTURE(axis);
        CHECK(is_valid_axis(axis));
    }
    for (char axis : std::string("ABW1 \0", 6)) {
        CAPTURE(axis);
        CHECK_FALSE(is_valid_axis(axis));
    }
}

TEST_CASE("reject_invalid_path() and reject_invalid_identifier() report through the callback",
          "[moonraker_validation][reject]") {
    int errors = 0;
    MoonrakerError captured;
    MoonrakerAPI::ErrorCallback on_error = [&](const MoonrakerError& err) {
        ++errors;
        captured = err;
    };

    CHECK_FALSE(reject_invalid_path("models/file.gcode", "file_op", on_error));
    CHECK_FALSE(reject_invalid_identifier("heater_bed", "set_temp", on_error));
    CHECK(errors == 0);

    CHECK(reject_invalid_path("../secret", "file_op", on_error, true));
    CHECK(errors == 1);
    CHECK(captured.type == MoonrakerErrorType::VALIDATION_ERROR);
    CHECK(captured.method == "file_op");
    CHECK(reject_invalid_identifier("heater;G28", "set_temp", on_error, true));
    CHECK(errors == 2);
    CHECK(captured.type == MoonrakerErrorType::VALIDATION_ERROR);
    CHECK(captured.method == "set_temp");

    CHECK(reject_invalid_path("../bad", "test", nullptr, true));
    CHECK_FALSE(reject_invalid_path("good/path", "test", nullptr));
    CHECK(reject_invalid_identifier("bad;id", "test", nullptr, true));
    CHECK_FALSE(reject_invalid_identifier("good_id", "test", nullptr));
}

TEST_CASE("reject_invalid_file_root() accepts hidden Moonraker roots",
          "[moonraker_validation][reject]") {
    bool error_called = false;
    MoonrakerAPI::ErrorCallback on_error = [&](const MoonrakerError&) { error_called = true; };

    REQUIRE(reject_invalid_file_root("gcodes", "list_files", on_error) == false);
    REQUIRE(reject_invalid_file_root(".temp", "list_files", on_error) == false);
    REQUIRE(error_called == false);

    // Keep generic identifier validation unchanged for non-file-root callers.
    REQUIRE(reject_invalid_identifier(".temp", "other_method", nullptr, true) == true);
}

TEST_CASE("reject_invalid_file_root() rejects unsafe roots", "[moonraker_validation][reject]") {
    MoonrakerError captured_error;
    MoonrakerAPI::ErrorCallback on_error = [&](const MoonrakerError& err) { captured_error = err; };

    REQUIRE(reject_invalid_file_root("../secret", "list_files", on_error, true) == true);
    REQUIRE(captured_error.type == MoonrakerErrorType::VALIDATION_ERROR);
    REQUIRE(captured_error.method == "list_files");

    REQUIRE(reject_invalid_file_root(".temp/shadow", "list_files", nullptr, true) == true);
    REQUIRE(reject_invalid_file_root(".temp\n", "list_files", nullptr, true) == true);
    REQUIRE(reject_invalid_file_root(".temp;G28", "list_files", nullptr, true) == true);
    REQUIRE(reject_invalid_file_root(".", "list_files", nullptr, true) == true);
}

TEST_CASE("reject_out_of_range() accepts both bounds and reports outside them",
          "[moonraker_validation][reject]") {
    const struct {
        double value;
        bool rejected;
    } rows[] = {{0.0, false}, {50.0, false}, {100.0, false}, {-1.0, true}, {101.0, true}};
    for (const auto& r : rows) {
        CAPTURE(r.value);
        MoonrakerError captured;
        int errors = 0;
        MoonrakerAPI::ErrorCallback on_error = [&](const MoonrakerError& err) {
            ++errors;
            captured = err;
        };
        CHECK(reject_out_of_range(r.value, 0.0, 100.0, "temperature", "set_temp", on_error, true) ==
              r.rejected);
        CHECK(errors == (r.rejected ? 1 : 0));
        if (r.rejected) {
            CHECK(captured.type == MoonrakerErrorType::VALIDATION_ERROR);
            CHECK(captured.method == "set_temp");
            CHECK(captured.message.find("temperature") != std::string::npos);
        }
    }
}

TEST_CASE("the safety limit checks take their bounds and refuse past them",
          "[moonraker_validation][safety]") {
    SafetyLimits limits;
    limits.min_temperature_celsius = 0.0;
    limits.max_temperature_celsius = 350.0;
    limits.min_fan_speed_percent = 0.0;
    limits.max_fan_speed_percent = 100.0;
    limits.min_feedrate_mm_min = 0.0;
    limits.max_feedrate_mm_min = 10000.0;
    limits.min_relative_distance_mm = -500.0;
    limits.max_relative_distance_mm = 500.0;
    limits.min_absolute_position_mm = 0.0;
    limits.max_absolute_position_mm = 300.0;

    const struct {
        const char* name;
        bool (*check)(double, const SafetyLimits&);
        double min, max, below, above;
    } rows[] = {
        {"temperature", is_safe_temperature, 0.0, 350.0, -10.0, 400.0},
        {"fan speed", is_safe_fan_speed, 0.0, 100.0, -1.0, 101.0},
        {"feedrate", is_safe_feedrate, 0.0, 10000.0, -100.0, 15000.0},
        {"relative distance", is_safe_distance, -500.0, 500.0, -600.0, 600.0},
        {"absolute position", is_safe_position, 0.0, 300.0, -10.0, 350.0},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        CHECK(r.check(r.min, limits));
        CHECK(r.check(r.max, limits));
        CHECK_FALSE(r.check(r.below, limits));
        CHECK_FALSE(r.check(r.above, limits));
    }
}
