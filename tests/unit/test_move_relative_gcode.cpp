// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../include/moonraker_client.h"
#include "../../include/moonraker_motion_api.h"
#include "../../include/printer_state.h"
#include "../ui_test_utils.h"

#include <limits>
#include <optional>

#include "../catch_amalgamated.hpp"

using helix::AxisTarget;

constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

TEST_CASE("relative move script per set of deltas", "[motion][gcode]") {
    const struct {
        double dx, dy, dz, xy_feed;
        const char* script; // "" = nothing to send
    } rows[] = {
        {4, -2, 0, 6000, "G91\nG0 X4 Y-2 F6000\nG90"},
        {0, 0, 0.5, 6000, "G91\nG0 Z0.5 F600\nG90"},
        {1, 0, -0.5, 6000, "G91\nG0 X1 F6000\nG0 Z-0.5 F600\nG90"},
        {0, 0, 0, 6000, ""},
        {kNan, 0, 0, 6000, ""},
        {0, kInf, 0, 6000, ""},
        // Float cancellation residue on one axis is no move on that axis
        {1e-17, 2, 0, 6000, "G91\nG0 Y2 F6000\nG90"},
        {2, 1e-17, 0, 6000, "G91\nG0 X2 F6000\nG90"},
        {2, 0, -1e-17, 6000, "G91\nG0 X2 F6000\nG90"},
        {1e-17, -1e-17, 5e-7, 6000, ""},
        // Plain decimals, never exponent form, trailing zeros trimmed
        {2e-6, 0, 0, 6000, "G91\nG0 X0.000002 F6000\nG90"},
        {1e-5, 0, 0, 6000, "G91\nG0 X0.00001 F6000\nG90"},
        {0.1234567, 0, 0, 6000, "G91\nG0 X0.123457 F6000\nG90"},
        {99.99999, 0, 0, 6000, "G91\nG0 X99.99999 F6000\nG90"},
        {1234567, 0, 0, 6000, "G91\nG0 X1234567 F6000\nG90"},
        {0, 0, 1234.5, 6000, "G91\nG0 Z1234.5 F600\nG90"},
        {0.1, 0, 0, 6000, "G91\nG0 X0.1 F6000\nG90"},
        {-10, 0, 0, 3000, "G91\nG0 X-10 F3000\nG90"},
        {0, 0, 0.05, 6000, "G91\nG0 Z0.05 F600\nG90"},
    };
    for (const auto& r : rows) {
        CAPTURE(r.dx, r.dy, r.dz);
        CHECK(MoonrakerMotionAPI::generate_relative_move_gcode(r.dx, r.dy, r.dz, r.xy_feed,
                                                               600.0) == r.script);
    }
}

TEST_CASE("absolute move script per target and current Z", "[motion][gcode]") {
    constexpr auto no = std::nullopt;
    const struct {
        const char* name;
        std::optional<double> x, y, z, current_z;
        double xy_feed, z_feed;
        const char* script; // "" = nothing to send
    } rows[] = {
        {"Z before XY", 100, 50, 10, no, 6000, 600, "G90\nG0 Z10 F600\nG0 X100 Y50 F6000"},
        {"descent travels XY first", 100, 50, 5, 10, 6000, 600,
         "G90\nG0 X100 Y50 F6000\nG0 Z5 F600"},
        {"ascent", 100, no, 15, 10, 6000, 600, "G90\nG0 Z15 F600\nG0 X100 F6000"},
        {"equal Z is no descent", 100, no, 15, 15, 6000, 600, "G90\nG0 Z15 F600\nG0 X100 F6000"},
        {"unknown current Z", 100, no, 15, no, 6000, 600, "G90\nG0 Z15 F600\nG0 X100 F6000"},
        {"Z only, descending", no, no, 5, 10, 6000, 600, "G90\nG0 Z5 F600"},
        {"Z only", no, no, 12.5, no, 6000, 600, "G90\nG0 Z12.5 F600"},
        {"XY only", 100, 50, no, 10, 6000, 600, "G90\nG0 X100 Y50 F6000"},
        {"X only", -5, no, no, no, 6000, 600, "G90\nG0 X-5 F6000"},
        {"empty target", no, no, no, no, 6000, 600, ""},
        {"NaN axis", kNan, no, no, no, 6000, 600, ""},
        {"infinite Z", no, no, kInf, no, 6000, 600, ""},
        {"NaN feedrate", 10, no, no, no, kNan, 600, ""},
        {"zero feedrates are omitted", 100, no, 10, no, 0, 0, "G90\nG0 Z10\nG0 X100"},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        AxisTarget t;
        t.x = r.x;
        t.y = r.y;
        t.z = r.z;
        CHECK(MoonrakerMotionAPI::generate_absolute_move_gcode(t, r.xy_feed, r.z_feed,
                                                               r.current_z) == r.script);
    }
}

TEST_CASE("single-axis absolute move script", "[motion][gcode]") {
    const struct {
        char axis;
        double position, feed;
        const char* script;
    } rows[] = {
        {'Z', 10, 600, "G90\nG0 Z10 F600"},
        {'X', 100.5, 3000, "G90\nG0 X100.5 F3000"},
        {'E', 5, 0, "G90\nG0 E5"},
        {'Y', -2.25, 120, "G90\nG0 Y-2.25 F120"},
        {'y', -0.5, 1500.5, "G90\nG0 Y-0.5 F1500.5"},
    };
    for (const auto& r : rows) {
        CAPTURE(r.axis, r.position);
        CHECK(MoonrakerMotionAPI::generate_absolute_move_gcode(r.axis, r.position, r.feed) ==
              r.script);
    }
}

namespace {

/// Local fixtures for the move_to instance-path validation tests: validation
/// fires before any network I/O, so a disconnected client is sufficient.
struct MoveToTestFixture {
    MoveToTestFixture() {
        lv_init_safe();
        state.init_subjects(false);
    }
    helix::PrinterState state;
    helix::MoonrakerClient client;
    SafetyLimits limits{};
};

} // namespace

TEST_CASE_METHOD(MoveToTestFixture, "move_to rejects an out-of-range axis value",
                 "[motion][gcode]") {
    bool errored = false;
    MoonrakerMotionAPI motion(client, state, limits);

    AxisTarget t;
    t.x = 2000.0; // over the 1000mm default ceiling
    t.y = 50.0;
    motion.move_to(t, 6000.0, 600.0, nullptr, [&errored](const MoonrakerError& err) {
        errored = true;
        CHECK(err.type == MoonrakerErrorType::VALIDATION_ERROR);
    });
    CHECK(errored);
}

TEST_CASE_METHOD(MoveToTestFixture, "move_to: empty target succeeds without an RPC",
                 "[motion][gcode]") {
    bool succeeded = false;
    MoonrakerMotionAPI motion(client, state, limits);
    motion.move_to(AxisTarget{}, 6000.0, 600.0, [&succeeded]() { succeeded = true; }, nullptr);
    CHECK(succeeded);
}

TEST_CASE_METHOD(MoveToTestFixture,
                 "move_to: an unused feedrate is not validated: XY-only ignores z_feedrate",
                 "[motion][gcode]") {
    bool validation_error = false;
    MoonrakerMotionAPI motion(client, state, limits);
    AxisTarget t;
    t.x = 100.0; // no z: the z_feedrate is never spent
    motion.move_to(t, 6000.0, limits.max_feedrate_mm_min * 10.0, nullptr,
                   [&validation_error](const MoonrakerError& err) {
                       if (err.type == MoonrakerErrorType::VALIDATION_ERROR) {
                           validation_error = true;
                       }
                   });
    CHECK_FALSE(validation_error);
}

TEST_CASE_METHOD(MoveToTestFixture, "move_to: a used feedrate is validated, both bounds",
                 "[motion][gcode]") {
    limits.min_feedrate_mm_min = 60.0;
    MoonrakerMotionAPI motion(client, state, limits);
    AxisTarget t;
    t.x = 100.0;

    bool too_fast = false;
    motion.move_to(t, limits.max_feedrate_mm_min * 10.0, 600.0, nullptr,
                   [&too_fast](const MoonrakerError& err) {
                       too_fast = true;
                       CHECK(err.type == MoonrakerErrorType::VALIDATION_ERROR);
                   });
    CHECK(too_fast);

    bool too_slow = false;
    motion.move_to(t, 30.0, 600.0, nullptr, [&too_slow](const MoonrakerError& err) {
        too_slow = true;
        CHECK(err.type == MoonrakerErrorType::VALIDATION_ERROR);
    });
    CHECK(too_slow);
}
