// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "klipper_config_editor.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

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
