// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "klipper_config_editor.h"
#include "klipper_config_parser.h"
#include "klipper_error_table.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::system;

TEST_CASE("KlipperConfigEditor - section parsing", "[config][parser]") {
    KlipperConfigEditor editor;

    SECTION("Finds simple section") {
        std::string content = "[printer]\nkinematics: corexy\n\n[probe]\npin: PA1\nz_offset: 1.5\n";
        auto result = editor.parse_structure(content);
        REQUIRE(result.sections.count("probe") == 1);
        REQUIRE(result.sections["probe"].line_start > 0);
    }

    SECTION("Handles section with space in name") {
        std::string content = "[bed_mesh default]\nversion: 1\n";
        auto result = editor.parse_structure(content);
        REQUIRE(result.sections.count("bed_mesh default") == 1);
    }

    SECTION("Finds key within section") {
        std::string content = "[probe]\npin: PA1\nz_offset: 1.5\nsamples: 3\n";
        auto result = editor.parse_structure(content);
        auto key = result.find_key("probe", "z_offset");
        REQUIRE(key.has_value());
        REQUIRE(key->value == "1.5");
    }

    SECTION("Handles both : and = delimiters") {
        std::string content = "[probe]\npin: PA1\nz_offset = 1.5\n";
        auto result = editor.parse_structure(content);
        auto key1 = result.find_key("probe", "pin");
        auto key2 = result.find_key("probe", "z_offset");
        REQUIRE(key1->delimiter == ":");
        REQUIRE(key2->delimiter == "=");
    }

    SECTION("Skips multi-line values correctly") {
        std::string content =
            "[gcode_macro START]\ngcode:\n    G28\n    G1 Z10\n\n[probe]\npin: PA1\n";
        auto result = editor.parse_structure(content);
        auto key = result.find_key("probe", "pin");
        REQUIRE(key.has_value());
        REQUIRE(key->value == "PA1");
    }

    SECTION("Identifies SAVE_CONFIG boundary") {
        std::string content = "[probe]\npin: PA1\n\n"
                              "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
                              "#*# DO NOT EDIT THIS BLOCK OR BELOW.\n"
                              "#*#\n"
                              "#*# [probe]\n"
                              "#*# z_offset = 1.234\n";
        auto result = editor.parse_structure(content);
        REQUIRE(result.save_config_line > 0);
    }

    SECTION("Preserves comments - not treated as keys") {
        std::string content = "# My config\n[probe]\n# Z offset\nz_offset: 1.5\n";
        auto result = editor.parse_structure(content);
        auto key = result.find_key("probe", "z_offset");
        REQUIRE(key.has_value());
        // Should only have z_offset as a key, not comments
        REQUIRE(result.sections["probe"].keys.size() == 1);
    }

    SECTION("Detects include directives") {
        std::string content =
            "[include hardware/*.cfg]\n[include macros.cfg]\n[printer]\nkinematics: corexy\n";
        auto result = editor.parse_structure(content);
        REQUIRE(result.includes.size() == 2);
        REQUIRE(result.includes[0] == "hardware/*.cfg");
        REQUIRE(result.includes[1] == "macros.cfg");
    }

    SECTION("Option names are lowercased") {
        std::string content = "[probe]\nZ_Offset: 1.5\n";
        auto result = editor.parse_structure(content);
        auto key = result.find_key("probe", "z_offset");
        REQUIRE(key.has_value());
    }

    SECTION("Handles empty file") {
        auto result = editor.parse_structure("");
        REQUIRE(result.sections.empty());
        REQUIRE(result.includes.empty());
    }

    SECTION("Handles file with only comments") {
        auto result = editor.parse_structure("# Just a comment\n; Another\n");
        REQUIRE(result.sections.empty());
    }

    SECTION("Multi-line value with empty lines preserved") {
        std::string content =
            "[gcode_macro M]\ngcode:\n    G28\n\n    G1 Z10\n\n[probe]\npin: PA1\n";
        auto result = editor.parse_structure(content);
        // The gcode macro's multi-line value spans across the empty line
        auto gcode_key = result.find_key("gcode_macro M", "gcode");
        REQUIRE(gcode_key.has_value());
        REQUIRE(gcode_key->is_multiline);
        // probe section should still be found after the multi-line value
        REQUIRE(result.sections.count("probe") == 1);
    }

    SECTION("Section line ranges are correct") {
        std::string content =
            "[printer]\nkinematics: corexy\nmax_velocity: 300\n\n[probe]\npin: PA1\n";
        auto result = editor.parse_structure(content);
        auto& printer = result.sections["printer"];
        auto& probe = result.sections["probe"];
        REQUIRE(printer.line_start < probe.line_start);
        REQUIRE(printer.line_end < probe.line_start);
    }
}

TEST_CASE("KlipperConfigEditor::load_config_files stops at a printer teardown mid-walk",
          "[config][editor][include_walk_lifetime]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    auto api = std::make_unique<MoonrakerAPIMock>(client, state);
    api->set_config_files({{"printer.cfg", "[include hardware.cfg]\n[printer]\n"},
                           {"hardware.cfg", "[stepper_x]\nstep_pin: PA1\n"}});

    KlipperConfigEditor editor;
    bool completed = false;
    std::string error;
    editor.load_config_files(
        *api, [&](std::map<std::string, SectionLocation>) { completed = true; },
        [&](const std::string& err) { error = err; });

    helix::ui::UpdateQueue::instance().drain(); // printer.cfg arrives
    api.reset();
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(completed);
    CHECK(error.find("could not be read") != std::string::npos);
}

TEST_CASE("KlipperConfigEditor::load_config_files still resolves plain includes",
          "[config][editor][glob]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    // Non-glob chain, two levels deep — the shape the probe overlay and the PID
    // migration path rely on.
    api.set_config_files({
        {"printer.cfg", "[include hardware.cfg]\n[printer]\nkinematics: cartesian\n"},
        {"hardware.cfg", "[include probe.cfg]\n[stepper_x]\nstep_pin: PA1\n"},
        {"probe.cfg", "[probe]\npin: PB6\nz_offset: 1.5\n"},
        {"orphan.cfg", "[bed_mesh]\nspeed: 120\n"},
    });

    KlipperConfigEditor editor;
    std::map<std::string, SectionLocation> section_map;
    bool completed = false;

    editor.load_config_files(
        api,
        [&](std::map<std::string, SectionLocation> map) {
            section_map = std::move(map);
            completed = true;
        },
        [](const std::string&) {});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(completed);
    REQUIRE(section_map.count("probe") == 1);
    CHECK(section_map["probe"].file_path == "probe.cfg");
    CHECK(section_map["stepper_x"].file_path == "hardware.cfg");
    CHECK(section_map["printer"].file_path == "printer.cfg");

    // A .cfg sitting in the config dir that nothing includes must NOT be active.
    CHECK(section_map.count("bed_mesh") == 0);
    // Nor downloaded: config_backups/ alone holds dozens of these on a real printer.
    CHECK_FALSE(editor.get_cached_file("orphan.cfg").has_value());

    CHECK(editor.get_cached_file("probe.cfg").has_value());
}

// The FIRMWARE_RESTART health monitor must not outlive the editor
//
// The monitor runs on an HttpExecutor::fast() worker and captures `this` (a
// KlipperConfigEditor that is a MEMBER of InputShaperPanel / PIDCalibrationPanel)
// and `api` BY REFERENCE, then polls for up to 30s. Shutdown destroys the panels
// (StaticPanelRegistry::destroy_all, application.cpp) well before the executor
// workers are stopped, so the destructor is what has to cancel the monitor and
// wait for it - otherwise the poll loop dereferences a freed editor.

TEST_CASE_METHOD(LVGLTestFixture,
                 "KlipperConfigEditor destructor cancels and joins the restart health monitor",
                 "[config][editor]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    api.set_config_files({
        {"printer.cfg", "[printer]\nkinematics: corexy\n[input_shaper]\nshaper_freq_x: 40\n"},
    });

    // At real-time speed the mock's restart sits in STARTUP for 3s, so the
    // monitor is still polling for READY. That poll is the window in which
    // shutdown destroys the panel that owns the editor.
    helix::MoonrakerClientTestAccess::force_connection_state(client,
                                                             helix::ConnectionState::CONNECTED);

    // Idempotent - an earlier test may have left the lane stopped.
    helix::http::HttpExecutor::fast().start();

    bool succeeded = false;
    std::string error;

    auto editor = std::make_unique<KlipperConfigEditor>();
    editor->safe_multi_edit(
        api, "input_shaper", {{ConfigEdit::Type::SET_VALUE, "shaper_freq_x", "41.6"}},
        [&]() { succeeded = true; }, [&](const std::string& err) { error = err; },
        /*restart_timeout_ms=*/3000);

    // Assert the monitor is genuinely running before destroying the editor.
    // Without this, a regression that never submits it would pass everything
    // below vacuously.
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 1; }, 2000));

    auto t0 = std::chrono::steady_clock::now();
    editor.reset(); // The destructor must cancel the monitor AND wait for it.
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);

    // Provably finished by the time ~KlipperConfigEditor() returned. The 250ms
    // budget is slack for HttpExecutor's inflight counter, which the worker
    // decrements a few instructions AFTER satisfying the future the destructor
    // waited on - it is not time for a live monitor to finish, since one polls
    // at 500ms and runs for 3000ms.
    CHECK(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 250));
    // Cancelled at the next poll wake-up, not after the full 3000ms timeout -
    // this runs on the main thread during shutdown, so it may not stall.
    CHECK(elapsed < std::chrono::milliseconds(1500));

    // Cancelled means cancelled: no success, no error. Both callbacks capture
    // panel state that shutdown is in the middle of freeing.
    CHECK_FALSE(succeeded);
    CHECK(error.empty());

    // Safety net for a red run (no-op once green): never return into the next
    // test with a monitor still polling a freed editor.
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 8000));

    // The mock's FIRMWARE_RESTART queued a deferred SHUTDOWN with a 1s timer.
    // Run it out here so it doesn't land inside the next test.
    process_lvgl(1200);
    helix::ui::UpdateQueue::instance().drain();
}

// safe_edit_value() arms its own copy of the same monitor. It is a separate
// submit() call site, so it needs its own coverage - wiring one site and not the
// other compiles and passes every test above.
TEST_CASE_METHOD(LVGLTestFixture,
                 "KlipperConfigEditor destructor also joins the safe_edit_value monitor",
                 "[config][editor]") {
    helix::PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);

    api.set_config_files({
        {"printer.cfg", "[printer]\nkinematics: corexy\n[input_shaper]\nshaper_freq_x: 40\n"},
    });
    helix::MoonrakerClientTestAccess::force_connection_state(client,
                                                             helix::ConnectionState::CONNECTED);
    helix::http::HttpExecutor::fast().start();

    bool succeeded = false;
    std::string error;

    auto editor = std::make_unique<KlipperConfigEditor>();

    // safe_edit_value() edits through the cached section map (safe_multi_edit()
    // loads it itself), so prime it first or the edit bails before the restart.
    bool loaded = false;
    editor->load_config_files(
        api, [&](std::map<std::string, SectionLocation>) { loaded = true; },
        [&](const std::string& err) { error = err; });
    REQUIRE(wait_until([&]() { return loaded; }, 2000));

    editor->safe_edit_value(
        api, "input_shaper", "shaper_freq_x", "41.6", [&]() { succeeded = true; },
        [&](const std::string& err) { error = err; }, /*restart_timeout_ms=*/3000);

    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 1; }, 2000));

    auto t0 = std::chrono::steady_clock::now();
    editor.reset();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0);

    // Same inflight-counter slack as the safe_multi_edit case above.
    CHECK(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 250));
    CHECK(elapsed < std::chrono::milliseconds(1500));
    CHECK_FALSE(succeeded);
    CHECK(error.empty());

    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 8000));
    process_lvgl(1200);
    helix::ui::UpdateQueue::instance().drain();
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

using helix::ErrorSeverity;
using helix::printer::klipper_error_classify;
using helix::printer::klipper_error_lookup;
using helix::printer::klipper_error_modal_title;
using helix::printer::KlipperErrorEntry;

// This file is deliberately NOT guarded by HELIX_HAS_CFS. The codes below
// arrive on Klipper's gcode-error channel, which every printer has, and the
// consumer is the application-layer error router. A build with no filament
// hardware compiled in still has to translate them.

TEST_CASE("each Klipper error code has its level, severity, title and recovery",
          "[klipper][errors]") {
    struct Row {
        const char* code;
        bool in_table;
        ErrorSeverity severity;
        const char* title;  ///< nullptr: not asserted
        const char* action; ///< recovery button label, "" for none
        const char* gcode;
        const char* log_tag;
    };
    constexpr auto Toast = ErrorSeverity::WARNING;
    constexpr auto Blocks = ErrorSeverity::CRITICAL;
    const Row rows[] = {
        // Machine-wide Klipper faults, reported with no filament box present.
        {"key111", true, Toast, "", "", "", ""},
        {"key585", true, Toast, "", "", "", ""},
        {"key777", false, Toast, "", "", "", ""},
        {"key298", true, Toast, nullptr, "Recover", "",
         helix::printer::kKlipperErrorRecoveryServiceTag},
        // Box faults.
        {"key835", true, Blocks, "Filament System Error", "", "", ""},
        {"key899", false, Blocks, "Filament System Error", "", "", ""},
        {"key839", true, Toast, nullptr, "", "", ""},
        {"key843", true, Toast, nullptr, "", "", ""},
        {"key840", true, Toast, nullptr, "Reset CFS", "BOX_ERROR_CLEAR",
         "error_classify::key840_reset"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.code);
        const KlipperErrorEntry* entry = klipper_error_lookup(row.code);
        if (row.in_table) {
            REQUIRE(entry != nullptr);
            CHECK_FALSE(std::string(entry->message).empty());
        }
        const auto c = klipper_error_classify(row.code);
        CHECK(c.severity == row.severity);
        if (row.title)
            CHECK(c.title == row.title);
        if (std::string(row.action).empty()) {
            CHECK(c.recovery_actions.empty());
        } else {
            REQUIRE(c.recovery_actions.size() == 1);
            CHECK(c.recovery_actions[0].label == row.action);
            CHECK(c.recovery_actions[0].gcode == row.gcode);
            CHECK(c.recovery_actions[0].log_tag == row.log_tag);
        }
    }
    CHECK(klipper_error_lookup("key899") == nullptr);
    CHECK(klipper_error_classify("key835").source == helix::ErrorSource::CFS);
    for (const char* code : {"key111", "key298", "key585"}) {
        CAPTURE(code);
        CHECK(klipper_error_lookup(code)->level == helix::AmsAlertLevel::SYSTEM);
    }
    CHECK(klipper_error_modal_title("key111") == nullptr);
    REQUIRE(klipper_error_modal_title("key899") != nullptr);
    CHECK(std::string(klipper_error_modal_title("key899")) == "Filament System Error");

    const KlipperErrorEntry* preheat = klipper_error_lookup("key111");
    CHECK(std::string(preheat->message) == "Pre-heat the extruder first");
    CHECK(std::string(preheat->hint).find("minimum extrude temperature") != std::string::npos);

    // A hardware code addresses a bay: `!! {"code":"key849","values":[1,"B"]}`.
    const KlipperErrorEntry* slot = klipper_error_lookup("key849");
    REQUIRE(slot != nullptr);
    CHECK(slot->level == helix::AmsAlertLevel::SLOT);
    REQUIRE(slot->format_values != nullptr);
    CHECK(slot->format_values(nlohmann::json::array({1, "B"})) == " in unit 1 slot B");

    for (const char* unknown : {"key000", "", "not-a-code"}) {
        CAPTURE(unknown);
        CHECK(klipper_error_lookup(unknown) == nullptr);
    }
}

TEST_CASE("apply_edits creates an absent section", "[config][editor]") {
    KlipperConfigEditor editor;

    SECTION("Appends the section and its keys, preserving what was there") {
        std::string content = "# my printer\n[printer]\nkinematics: corexy\nmax_velocity: 300\n";

        std::vector<ConfigEdit> edits = {
            {ConfigEdit::Type::ADD_KEY, "shaper_type_x", "mzv"},
            {ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "47.4"},
        };

        auto result = editor.apply_edits(content, "input_shaper", edits);
        REQUIRE(result.has_value());

        // Original content survives, comment included
        CHECK(result->find("# my printer") != std::string::npos);
        CHECK(result->find("kinematics: corexy") != std::string::npos);
        CHECK(result->find("max_velocity: 300") != std::string::npos);

        // The new section parses back with both keys attached to it
        auto structure = editor.parse_structure(*result);
        REQUIRE(structure.sections.count("input_shaper") == 1);
        auto type_key = structure.find_key("input_shaper", "shaper_type_x");
        auto freq_key = structure.find_key("input_shaper", "shaper_freq_x");
        REQUIRE(type_key.has_value());
        REQUIRE(freq_key.has_value());
        CHECK(type_key->value == "mzv");
        CHECK(freq_key->value == "47.4");

        // Section header appears exactly once
        CHECK(result->find("[input_shaper]") == result->rfind("[input_shaper]"));
    }

    SECTION("Inserts before the SAVE_CONFIG block, never inside or after it") {
        std::string content =
            "[printer]\nkinematics: corexy\n"
            "\n"
            "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
            "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
            "#*#\n"
            "#*# [probe]\n"
            "#*# z_offset = 1.234\n";

        std::vector<ConfigEdit> edits = {
            {ConfigEdit::Type::ADD_KEY, "shaper_type_x", "mzv"},
        };

        auto result = editor.apply_edits(content, "input_shaper", edits);
        REQUIRE(result.has_value());

        auto section_pos = result->find("[input_shaper]");
        auto save_pos = result->find("#*# <-");
        REQUIRE(section_pos != std::string::npos);
        REQUIRE(save_pos != std::string::npos);
        CHECK(section_pos < save_pos);

        // The key landed with the section, also above the block
        auto key_pos = result->find("shaper_type_x: mzv");
        REQUIRE(key_pos != std::string::npos);
        CHECK(key_pos < save_pos);

        // Klipper's block is untouched
        CHECK(result->find("#*# z_offset = 1.234") != std::string::npos);
        CHECK(result->find("#*# [probe]") != std::string::npos);
    }

    SECTION("Edits an existing section in place instead of duplicating it") {
        std::string content = "[input_shaper]\n# tuned by hand\nshaper_type_x: ei\n"
                              "shaper_freq_x: 60.0\n\n[printer]\nkinematics: corexy\n";

        std::vector<ConfigEdit> edits = {
            {ConfigEdit::Type::ADD_KEY, "shaper_type_x", "mzv"},
            {ConfigEdit::Type::ADD_KEY, "shaper_freq_y", "35.0"},
        };

        auto result = editor.apply_edits(content, "input_shaper", edits);
        REQUIRE(result.has_value());

        // Exactly one [input_shaper] header
        CHECK(result->find("[input_shaper]") == result->rfind("[input_shaper]"));
        CHECK(result->find("shaper_type_x: mzv") != std::string::npos);
        CHECK(result->find("shaper_type_x: ei") == std::string::npos);
        CHECK(result->find("shaper_freq_x: 60.0") != std::string::npos);
        CHECK(result->find("shaper_freq_y: 35.0") != std::string::npos);
        CHECK(result->find("# tuned by hand") != std::string::npos);
    }

    SECTION("SET_VALUE on an absent section is still an error") {
        std::string content = "[printer]\nkinematics: corexy\n";
        std::vector<ConfigEdit> edits = {
            {ConfigEdit::Type::SET_VALUE, "shaper_type_x", "mzv"},
        };
        CHECK_FALSE(editor.apply_edits(content, "input_shaper", edits).has_value());
    }

    SECTION("Empty edit list does not invent a section") {
        std::string content = "[printer]\nkinematics: corexy\n";
        CHECK_FALSE(editor.apply_edits(content, "input_shaper", {}).has_value());
    }
}
