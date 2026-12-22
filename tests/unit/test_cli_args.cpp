// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_cli_args.cpp
 * @brief Unit tests for CLI argument struct helpers
 *
 * Tests the CliArgs struct defaults and parse_cli_args() for flags that do
 * not require graphics or printer state.
 */

#include "../test_helpers/scoped_runtime_config.h"
#include "cli_args.h"
#include "runtime_config.h"
#include "test_helpers/scoped_env.h"
#include "wizard_step.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

bool parse(std::vector<const char*> argv, CliArgs& args) {
    int w = 0, h = 0;
    return parse_cli_args(static_cast<int>(argv.size()), const_cast<char**>(argv.data()), args, w,
                          h);
}

} // namespace

TEST_CASE("parse_cli_args: detect and remote-control flags", "[cli_args][detect][remote]") {
    struct Row {
        std::vector<const char*> argv;
        bool accepted;
        bool remote_control;
        const char* transport; // "socket" is the default
        const char* socket;
        const char* bind;
        int port; // 0: not given
    };
    // FIXED_TMP_OK: read-only input: the argument parser only reads the option
    const char* const sock = "/tmp/custom.sock";
    const Row rows[] = {
        {{"--remote"}, true, true, "socket", "", "", 0},
        {{"--remote-socket", sock}, true, true, "socket", sock, "", 0},
        {{"--remote-transport", "http"}, true, true, "http", "", "", 0},
        {{"--remote-transport", "carrierpigeon"}, false, false, "", "", "", 0},
        {{"--remote-http-bind", "0.0.0.0"}, true, true, "http", "", "0.0.0.0", 0},
        {{"--remote-http-port", "8080"}, true, true, "http", "", "", 8080},
        {{"--remote-http-port", "0"}, false, false, "", "", "", 0},
        {{"--remote-http-port", "70000"}, false, false, "", "", "", 0},
    };
    const CliArgs unset;
    for (const auto& row : rows) {
        CAPTURE(row.argv);
        std::vector<const char*> argv = {"helix-screen"};
        argv.insert(argv.end(), row.argv.begin(), row.argv.end());
        CliArgs args;
        REQUIRE(parse(argv, args) == row.accepted);
        if (!row.accepted) {
            continue;
        }
        CHECK(args.remote_transport == row.transport);
        CHECK(args.remote_control == row.remote_control);
        CHECK(args.remote_socket == (*row.socket ? row.socket : unset.remote_socket));
        CHECK(args.remote_http_bind == (*row.bind ? row.bind : unset.remote_http_bind));
        CHECK(args.remote_http_port == (row.port ? row.port : unset.remote_http_port));
    }

    CliArgs args;
    REQUIRE(
        parse({"helix-screen", "--detect-printer", "--host", "127.0.0.1", "--port", "7125"}, args));
    CHECK(args.detect_printer);
    CHECK(args.detect_host == "127.0.0.1");
    CHECK(args.detect_port == 7125);
}

// Screen size parsing

TEST_CASE("parse_screen_size_string: presets and WxH", "[cli_args]") {
    struct Row {
        const char* text;
        int w, h; // 0: refused, and the outputs are left untouched
    };
    const Row rows[] = {
        {"micro", 480, 272},
        {"medium", 800, 480},
        {"large", 1024, 600},
        {"xlarge", 1280, 720},
        {"XLARGE", 1280, 720},
        {"MeDiUm", 800, 480},
        {"1920x1080", 1920, 1080},
        {"480x800", 480, 800},
        {"1920X1080", 1920, 1080},
        {"HUGE", 0, 0},
        {"not-a-size", 0, 0},
        {"800x", 0, 0},
        {"x480", 0, 0},
        {"0x480", 0, 0},
        {"800x0", 0, 0},
        {"-800x480", 0, 0},
        {"", 0, 0},
    };
    for (const auto& row : rows) {
        CAPTURE(row.text);
        int w = -7, h = -9;
        REQUIRE(parse_screen_size_string(row.text, w, h) == (row.w != 0));
        CHECK(w == (row.w ? row.w : -7));
        CHECK(h == (row.h ? row.h : -9));
    }
}

// Wizard suppression under --test
//
// Mock mode sets the active printer to "mock-printer", and the wizard gate
// reads printers.<active>.wizard_completed — a key no real settings.json
// carries. So a --test boot always landed on the first-run wizard, which
// swallowed every ctl navigate/click while each command still reported
// success. --test now implies --skip-wizard; -w/--wizard is the escape the
// screenshot pipeline uses to capture the wizard itself.

TEST_CASE("parse_cli_args: --test skips the wizard unless it is asked for", "[cli_args][wizard]") {
    struct Row {
        std::vector<const char*> argv;
        bool skip;
        bool force;
        int step; // -1: not given
    };
    // The implication is applied after the whole parse, so flag order does not matter.
    const Row rows[] = {
        {{"--test"}, true, false, -1},
        {{"--test", "--wizard"}, false, true, -1},
        {{"-w", "--test"}, false, true, -1},
        {{"--test", "--wizard-step", "3"}, false, true, 3},
        {{"--test", "--skip-wizard"}, true, false, -1},
        {{"--skip-wizard"}, true, false, -1},
        {{}, false, false, -1},
    };
    // --test and the --real-* flags it admits stay on the process-wide config.
    ScopedRuntimeConfig scoped_config;
    for (const auto& row : rows) {
        CAPTURE(row.argv);
        *get_runtime_config() = RuntimeConfig{}; // isolate from the previous row
        std::vector<const char*> argv = {"helix-screen"};
        argv.insert(argv.end(), row.argv.begin(), row.argv.end());
        CliArgs args;
        REQUIRE(parse(argv, args));
        CHECK(args.skip_wizard == row.skip);
        CHECK(args.force_wizard == row.force);
        if (row.step >= 0) {
            CHECK(args.wizard_step == row.step);
        }
    }
}

// The creator5_zmod persona is mock HARDWARE: MoonrakerClientMock publishes Z-Mod's objects for
// the production AmsBackendToolChanger to drive, which is what --real-ams selects. An explicit
// HELIX_MOCK_AMS names its own topology and wins over the persona. A real printer behind a mock
// AMS would see the mock's fabricated spool ids set active and PATCHed on its real Spoolman, so
// a real connection means the real AMS whatever HELIX_MOCK_AMS says.
TEST_CASE("parse_cli_args: environment and flags decide the real AMS backend",
          "[cli_args][mock][indx]") {
    struct Row {
        const char* mock_ams;     // nullptr: unset
        const char* mock_printer; // nullptr: unset
        bool real_moonraker;
        bool real_ams;
    };
    const Row rows[] = {
        {nullptr, "creator5_zmod", false, true}, {"none", "creator5_zmod", false, false},
        {"indx", nullptr, false, true},          {nullptr, nullptr, true, true},
        {"toolchanger", nullptr, true, true},
    };
    for (const auto& row : rows) {
        CAPTURE(row.mock_ams, row.mock_printer, row.real_moonraker);
        ScopedRuntimeConfig scoped_config;
        ScopedEnv ams{"HELIX_MOCK_AMS", row.mock_ams};
        ScopedEnv printer{"HELIX_MOCK_PRINTER", row.mock_printer};
        std::vector<const char*> argv = {"helix-screen", "--test"};
        if (row.real_moonraker) {
            argv.push_back("--real-moonraker");
        }
        CliArgs args;
        REQUIRE(parse(argv, args));
        CHECK(get_runtime_config()->use_real_ams == row.real_ams);
        if (row.real_ams) {
            CHECK_FALSE(get_runtime_config()->should_mock_ams());
        }
    }
}

TEST_CASE("parse_cli_args: a --real flag is refused without --test", "[cli_args][mock]") {
    ScopedRuntimeConfig scoped_config;
    const std::vector<const char*> argv = {"helix-screen", "--real-moonraker"};
    CliArgs args;
    CHECK_FALSE(parse(argv, args));
}

// --sim-speed

TEST_CASE("parse_cli_args: --sim-speed", "[cli_args][simclock]") {
    ScopedRuntimeConfig scoped_config;
    CliArgs args;
    int w = 0, h = 0;

    SECTION("accepted with --test") {
        const char* argv[] = {"helix-screen", "--test", "--sim-speed", "60"};
        REQUIRE(parse_cli_args(4, const_cast<char**>(argv), args, w, h));
        REQUIRE(get_runtime_config()->sim_speedup == Catch::Approx(60.0));
    }

    SECTION("rejected without --test") {
        // Outside a mock run the factor would fast-forward the pre-print clock
        // against a real printer.
        const char* argv[] = {"helix-screen", "--sim-speed", "60"};
        REQUIRE_FALSE(parse_cli_args(3, const_cast<char**>(argv), args, w, h));
    }

    SECTION("1.0 without --test is not a speedup, so it passes") {
        const char* argv[] = {"helix-screen", "--sim-speed", "1.0"};
        REQUIRE(parse_cli_args(3, const_cast<char**>(argv), args, w, h));
    }

    SECTION("out of range is rejected, not clamped") {
        const char* below[] = {"helix-screen", "--test", "--sim-speed", "0.5"};
        REQUIRE_FALSE(parse_cli_args(4, const_cast<char**>(below), args, w, h));

        const char* above[] = {"helix-screen", "--test", "--sim-speed", "1001"};
        REQUIRE_FALSE(parse_cli_args(4, const_cast<char**>(above), args, w, h));
    }
}

TEST_CASE("parse_cli_args: --wizard-step reaches every wizard step and no further",
          "[cli_args][wizard]") {
    const std::string last = std::to_string(helix::wizard::STEP_COUNT - 1);
    const std::string past = std::to_string(helix::wizard::STEP_COUNT);
    int w = 0, h = 0;
    {
        const char* argv[] = {"helix-screen", "--wizard-step", last.c_str()};
        CliArgs args;
        REQUIRE(parse_cli_args(3, const_cast<char**>(argv), args, w, h));
        CHECK(args.wizard_step == helix::wizard::STEP_COUNT - 1);
    }
    {
        const char* argv[] = {"helix-screen", "--wizard-step", past.c_str()};
        CliArgs args;
        CHECK_FALSE(parse_cli_args(3, const_cast<char**>(argv), args, w, h));
    }
}
