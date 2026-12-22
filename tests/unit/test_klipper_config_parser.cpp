// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_klipper_config_parser.cpp
 * @brief Unit tests for KlipperConfigParser
 */

#include "klipper_config_parser.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("KlipperConfigParser: typed reads", "[klipper_config]") {
    KlipperConfigParser p;
    REQUIRE(p.parse("[s]\na: True\nb: False\nc: true\nd: false\ne: yes\nf: no\ng: 1\nh: 0\n"
                    "f1: 33.5\nf2: -1.5\ni: -10\n"));
    const std::pair<const char*, bool> bools[] = {{"a", true},  {"b", false}, {"c", true},
                                                  {"d", false}, {"e", true},  {"f", false},
                                                  {"g", true},  {"h", false}};
    for (const auto& [key, expected] : bools) {
        CAPTURE(key);
        CHECK(p.get_bool("s", key, !expected) == expected);
    }
    CHECK(p.get_bool("s", "missing", true));
    CHECK_FALSE(p.get_bool("s", "missing", false));
    CHECK(p.get_float("s", "f1") == Catch::Approx(33.5f));
    CHECK(p.get_float("s", "f2") == Catch::Approx(-1.5f));
    CHECK(p.get_float("s", "missing", 99.9f) == Catch::Approx(99.9f));
    CHECK(p.get_int("s", "i") == -10);
    CHECK(p.get_int("s", "missing", 42) == 42);
    CHECK(p.get("s", "missing", "fallback") == "fallback");
    CHECK(p.get("nonexistent", "a", "fallback") == "fallback");
}

TEST_CASE("KlipperConfigParser: an AFC file is read, edited and written back intact",
          "[klipper_config]") {
    const std::string content = R"(# AFC Configuration
[AFC]
Type: Box_Turtle
tool_stn = 72

[AFC_hub hub1]
switch_pin: mcu:PA0 # hub switch

[AFC_stepper lane1]
led_index: AFC_Indicator:1

[AFC_stepper lane2]
led_index: AFC_Indicator:2

[gcode_macro AFC_Macro_Vars]
variable_ramming_volume: 0
gcode:
    G28
    G1 Z5
)";
    KlipperConfigParser p;
    REQUIRE(p.parse(content));
    CHECK(p.serialize() == content);
    CHECK_FALSE(p.is_modified());

    CHECK(p.get_sections() == std::vector<std::string>{"AFC", "AFC_hub hub1", "AFC_stepper lane1",
                                                       "AFC_stepper lane2",
                                                       "gcode_macro AFC_Macro_Vars"});
    CHECK(p.has_section("AFC_hub hub1"));
    CHECK_FALSE(p.has_section("extruder"));
    CHECK(p.get_sections_matching("AFC_stepper") ==
          std::vector<std::string>{"AFC_stepper lane1", "AFC_stepper lane2"});
    CHECK(p.get_sections_matching("nonexistent").empty());
    CHECK(p.get_keys("AFC") == std::vector<std::string>{"type", "tool_stn"});
    CHECK(p.get_keys("nonexistent").empty());
    CHECK(p.get("AFC_hub hub1", "switch_pin") == "mcu:PA0");

    p.set("AFC", "tool_stn", "80");
    p.set("gcode_macro AFC_Macro_Vars", "variable_ramming_volume", "20");
    p.set("AFC_stepper lane1", "hub", "hub1");
    CHECK(p.is_modified());
    CHECK(p.get("AFC", "tool_stn") == "80");
    CHECK(p.get("AFC_stepper lane1", "hub") == "hub1");

    std::string expected = content;
    auto swap = [&](const std::string& from, const std::string& to) {
        const size_t at = expected.find(from);
        REQUIRE(at != std::string::npos);
        expected.replace(at, from.size(), to);
    };
    swap("tool_stn = 72", "tool_stn = 80");
    swap("ramming_volume: 0", "ramming_volume: 20");
    swap("AFC_Indicator:1\n", "AFC_Indicator:1\nhub: hub1\n");
    CHECK(p.serialize() == expected);
}

TEST_CASE("KlipperConfigParser: empty and comment-only files", "[klipper_config]") {
    for (const std::string content : {"", "# Comment 1\n# Comment 2\n"}) {
        CAPTURE(content);
        KlipperConfigParser p;
        REQUIRE(p.parse(content));
        CHECK(p.get_sections().empty());
        CHECK(p.serialize() == content);
    }
}

// Klipper configfile.py semantics (RawConfigParser, strict=False)

TEST_CASE("KlipperConfigParser: values follow Klipper's configparser", "[klipper_config]") {
    struct Case {
        const char* name;
        const char* content;
        const char* key;
        const char* expected;
    };
    const Case cases[] = {
        {"first separator wins over a later colon", "[s]\na=b: c\n", "a", "b: c"},
        {"option names are case-insensitive", "[s]\nFoo: 1\n", "foo", "1"},
        {"lookup name is case-insensitive", "[s]\nfoo: 1\n", "FOO", "1"},
        {"semicolon full-line comment is not a key", "[s]\n; x: y\na: 1\n", "; x", ""},
        {"inline semicolon comment", "[s]\na: 1 ; note\n", "a", "1"},
        {"inline hash comment", "[s]\na: 1 # note\n", "a", "1"},
        {"duplicate key: last wins", "[s]\na: 1\na: 2\n", "a", "2"},
        {"duplicate section merges", "[s]\na: 1\n[t]\nb: 2\n[s]\nc: 3\n", "c", "3"},
        {"blank line inside a multi-line value", "[s]\ng:\n  A\n\n  B\n", "g", "A\n\nB"},
        {"comment inside a multi-line value is dropped", "[s]\ng:\n  A\n  # c\n  B\n", "g", "A\nB"},
        {"section header with trailing comment", "[s] # hi\na: 1\n", "a", "1"},
        {"tab around the separator", "[s]\na\t=\t1\n", "a", "1"},
        {"empty value after a colon", "[s]\ne:\nnext: 1\n", "e", ""},
        {"empty value after equals", "[s]\ne =\n", "e", ""},
        {"bare hash is part of the value", "[s]\na: #FF0000\n", "a", "#FF0000"},
        {"spaces around key and value", "[s]\n  a  :  b  \n", "a", "b"},
        {"colons inside a value", "[s]\na: http://h:7125/v\n", "a", "http://h:7125/v"},
        {"gcode block", "[s]\ngcode:\n    G28\n    G1 Z5\nother: 1\n", "gcode", "G28\nG1 Z5"},
        {"gcode block ends at a section", "[s]\ng:\n    G28\n\n[t]\nk: 1\n", "g", "G28"},
        {"missing section", "[t]\na: 1\n", "a", ""},
    };
    for (const auto& c : cases) {
        DYNAMIC_SECTION(c.name) {
            KlipperConfigParser p;
            REQUIRE(p.parse(c.content));
            CHECK(p.get("s", c.key) == c.expected);
        }
    }
}

TEST_CASE("KlipperConfigParser: duplicate sections and includes", "[klipper_config]") {
    KlipperConfigParser p;
    p.parse("[include extra.cfg]\n[s]\na: 1\n[t]\nb: 2\n[s]\nc: 3\n");
    CHECK(p.get_sections() == std::vector<std::string>{"s", "t"});
    CHECK_FALSE(p.has_section("include extra.cfg"));
    CHECK(p.get_keys("s") == std::vector<std::string>{"a", "c"});
}

TEST_CASE("KlipperConfigParser: set on a duplicated key edits the copy get() reads",
          "[klipper_config]") {
    KlipperConfigParser p;
    p.parse("[s]\ncut: False\ng: A\ncut:\n  B\n  C\n[t]\nx: 1\n");
    p.set("s", "cut", "True");
    CHECK(p.get("s", "cut") == "True");
    CHECK(p.serialize() == "[s]\ncut: False\ng: A\ncut: True\n[t]\nx: 1\n");
}
