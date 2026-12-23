// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// settings.json is user-editable: a value of the wrong JSON type reads as the
// caller's default, and set() through a scalar parent cannot throw. Either one
// would otherwise crash startup from inside an init_subjects() call.

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "config.h"
#include "input_settings_test_helpers.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Owns a private Config (not the singleton) whose document the case seeds
/// directly, so nothing here depends on a file on disk or on what another test
/// left in the singleton.
class ConfigTypeFixture : public HelixTestFixture {
  protected:
    Config config;

    json& data() {
        return ConfigTestAccess::data(config);
    }

    void seed(const json& doc) {
        ConfigTestAccess::data(config) = doc;
    }
};

/// get() with the type @p fallback holds, handed back as json.
json get_as(Config& config, const std::string& ptr, const json& fallback) {
    if (fallback.is_boolean()) {
        return config.get<bool>(ptr, fallback.get<bool>());
    }
    if (fallback.is_number_float()) {
        return config.get<double>(ptr, fallback.get<double>());
    }
    if (fallback.is_number()) {
        return config.get<int>(ptr, fallback.get<int>());
    }
    if (fallback.is_string()) {
        return config.get<std::string>(ptr, fallback.get<std::string>());
    }
    return config.get<std::vector<std::string>>(ptr, fallback.get<std::vector<std::string>>());
}

} // namespace

TEST_CASE_METHOD(ConfigTypeFixture, "Config: a wrongly typed value reads as the default",
                 "[core][config][get][type_mismatch]") {
    const json names = json::array({"builtin"});
    struct Row {
        const char* name;
        json stored;
        json fallback; // its type is the type asked for
        json expected;
    };
    const Row rows[] = {
        {"quoted true, default true", "true", true, true},
        {"quoted true, default false", "true", false, false},
        {"parseable text is not coerced to int", "5", 9, 9},
        {"object as int", {{"value", 12}}, 30, 30},
        {"object as string", {{"value", 12}}, "fallback", "fallback"},
        {"object as bool", {{"value", 12}}, true, true},
        {"array as int", json::array({90, 180}), 0, 0},
        {"array as string", json::array({90, 180}), "none", "none"},
        {"number as string", 192168, "127.0.0.1", "127.0.0.1"},
        {"scalar as list", "all", names, names},
        {"list of the wrong element", json::array({1, 2}), names, names},
        // nlohmann reads a boolean as an int, but not as a double, and a number
        // is no bool.
        {"bool as int", true, 9, 1},
        {"bool as double", true, 9.0, 9.0},
        {"number as bool", 1, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        seed({{"input", {{"key", row.stored}}}});
        CHECK(get_as(config, "/input/key", row.fallback) == row.expected);
    }
}

TEST_CASE_METHOD(ConfigTypeFixture, "Config: a macro with a mistyped field reads as the default",
                 "[core][config][get][type_mismatch]") {
    seed({{"printers",
           {{"default", {{"default_macros", {{"bad", {{"label", 5}, {"gcode", "G28"}}}}}}}}}});
    CHECK(config.get_macro("bad", {"Fallback", "M117"}).gcode == "M117");
}

TEST_CASE_METHOD(ConfigTypeFixture,
                 "Config: a set() through a scalar parent is refused, logged and leaves no trace",
                 "[core][config][set][type_mismatch]") {
    seed({{"input", "oops"}});

    LogCapture log;
    REQUIRE_NOTHROW(config.set<bool>("/input/calibration/valid", true));
    REQUIRE(config.set<int>("/input/jitter_threshold", 5) == 5);

    REQUIRE(log.has_line_with({"/input/calibration/valid", "will not persist"}));
    REQUIRE(data() == json{{"input", "oops"}});
    REQUIRE(config.get<bool>("/input/home_edit_mode_enabled", true) == true);
    REQUIRE_FALSE(config.exists("/input/calibration"));
}

TEST_CASE_METHOD(ConfigTypeFixture, "Config: malformed and array pointers never throw",
                 "[core][config][get][set][type_mismatch]") {
    seed({{"list", json::array({10, 20})}, {"display", json::object()}});

    // No leading '/', and a '~' that is not ~0 or ~1: json_pointer throws on both.
    REQUIRE(config.get<int>("display/rotate", 4) == 4);
    REQUIRE(config.get<int>("/display/ro~2tate", 4) == 4);
    REQUIRE_FALSE(config.exists("/display/ro~2tate"));
    REQUIRE_NOTHROW(config.set<int>("/display/ro~2tate", 1));
    REQUIRE(data()["display"].empty());

    // Array tokens read like nlohmann's contains(): an index, never "-" or "01".
    REQUIRE(config.get<int>("/list/1", 0) == 20);
    REQUIRE(config.get<int>("/list/-", 0) == 0);
    REQUIRE(config.get<int>("/list/01", 0) == 0);
    REQUIRE(config.get<int>("/list/99999999999999999999999", 0) == 0);

    // Writing appends past the end as nlohmann does; a name into an array is refused.
    config.set<int>("/list/2", 30);
    REQUIRE(data()["list"] == json::array({10, 20, 30}));
    REQUIRE_NOTHROW(config.set<int>("/list/name", 1));
    REQUIRE(data()["list"].size() == 3);

    // An escaped key is still reachable.
    config.set<int>("/display/a~1b", 7);
    REQUIRE(data()["display"]["a/b"] == 7);
    REQUIRE(config.get<int>("/display/a~1b", 0) == 7);
}

namespace {

/// InputSettingsManager reads every one of its values through
/// Config::get(ptr, default) inside init_subjects(). Mirrors the fixture in
/// test_input_settings_manager.cpp: leave the manager initialized on the way
/// out, or later tests that build the Touch & Input overlay lose their subjects.
class MistypedInputSettingsFixture : public LVGLTestFixture {
  public:
    MistypedInputSettingsFixture() {
        helix_test::reset_input_settings_to_defaults();
    }
    ~MistypedInputSettingsFixture() override {
        helix_test::reset_input_settings_to_defaults();
    }
};

} // namespace
