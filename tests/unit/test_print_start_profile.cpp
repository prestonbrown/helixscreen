// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_start_profile.cpp
 * @brief Unit tests for PrintStartProfile JSON-driven pattern matching
 *
 * Tests the profile loading, signal format matching, regex response patterns,
 * and progress calculation. No LVGL or Moonraker required - pure logic tests.
 */

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/print_start_profile_test_access.h"
#include "print_start_profile.h"

#include <cmath>
#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
// The Generic profile, from default.json.

static std::shared_ptr<PrintStartProfile> get_default_profile() {
    return PrintStartProfile::load_default();
}

// The default profile's response patterns are pinned row by row in test_print_start_collector.cpp
// ("default profile reads each phase from real and generic lines").

namespace {
/// A line and the step it opens; IDLE is a line that opens none.
struct LineRow {
    const char* line;
    PrintStartPhase phase;
    const char* message = nullptr;
};
constexpr auto kNoStep = PrintStartPhase::IDLE;

/// The shipped profile @p name, never the Generic fallback a missing file yields.
std::shared_ptr<PrintStartProfile> shipped_profile(const char* name) {
    auto profile = PrintStartProfile::load(name);
    REQUIRE(profile != nullptr);
    REQUIRE_FALSE(profile->is_default());
    return profile;
}

template <size_t N> void check_lines(const PrintStartProfile& profile, const LineRow (&rows)[N]) {
    for (const auto& row : rows) {
        CAPTURE(row.line);
        PrintStartProfile::MatchResult r;
        const bool matched =
            profile.try_match_signal(row.line, r) || profile.try_match_pattern(row.line, r);
        REQUIRE(matched == (row.phase != kNoStep));
        if (matched) {
            CHECK(r.phase == row.phase);
            if (row.message) {
                CHECK(r.message == row.message);
            }
        }
    }
}
} // namespace

TEST_CASE("PrintStartProfile: forge_x signal formats", "[profile][print][signal]") {
    auto profile = shipped_profile("forge_x");
    struct Signal {
        const char* line;
        PrintStartPhase phase;
        int progress;
    };
    // clang-format off
    const Signal signals[] = {
        {"// State: PREPARING...",            PrintStartPhase::INITIALIZING,    3},
        {"// State: MD5 CHECK",               PrintStartPhase::INITIALIZING,    5},
        {"// State: HOMING...",               PrintStartPhase::HOMING,         10},
        {"// State: PREPARE CLEANING...",     PrintStartPhase::CLEANING,       15},
        {"// State: HEATING...",              PrintStartPhase::HEATING_BED,    25},
        {"// State: CLEANING START SOON",     PrintStartPhase::CLEANING,       30},
        {"// State: CLEANING...",             PrintStartPhase::CLEANING,       38},
        {"// State: COOLING DOWN...",         PrintStartPhase::CLEANING,       45},
        {"// State: FINISHING CLEANING...",   PrintStartPhase::CLEANING,       55},
        {"// State: DONE!",                   PrintStartPhase::CLEANING,       57},
        {"// State: KAMP LEVELING...",        PrintStartPhase::BED_MESH,       60},
        {"// State: WAIT FOR TEMPERATURE...", PrintStartPhase::HEATING_NOZZLE, 82},
        {"// State: KAMP PRIMING...",         PrintStartPhase::PURGING,        90},
        {"// State: PRINTING...",             PrintStartPhase::COMPLETE,      100},
    };
    // clang-format on
    for (const auto& s : signals) {
        CAPTURE(s.line);
        PrintStartProfile::MatchResult r;
        REQUIRE(profile->try_match_signal(s.line, r));
        CHECK(r.phase == s.phase);
        CHECK(r.progress == s.progress);
    }
    // An unknown or empty value, or no prefix, is not a signal.
    for (const char* line : {"// State: UNKNOWN_STATE", "// State: ", "State: HOMING..."}) {
        CAPTURE(line);
        PrintStartProfile::MatchResult r;
        CHECK_FALSE(profile->try_match_signal(line, r));
    }
}

TEST_CASE("PrintStartProfile: forge_x response patterns match temperature wait lines",
          "[profile][print][pattern]") {
    auto profile = shipped_profile("forge_x");
    REQUIRE(profile != nullptr);

    REQUIRE_FALSE(profile->is_default());

    PrintStartProfile::MatchResult result;

    SECTION("Bed temperature wait line with capture group") {
        REQUIRE(profile->try_match_pattern("// Wait bed temperature to reach 60", result));
        REQUIRE(result.phase == PrintStartPhase::HEATING_BED);
        // $1 should be substituted with "60"
        REQUIRE(result.message.find("60") != std::string::npos);
    }

    SECTION("The extruder wait line names no phase") {
        // The same line announces the heat to print temperature and the
        // cool-down to 120C for probing; the phase object tells them apart.
        REQUIRE_FALSE(profile->try_match_pattern(
            "// Wait extruder temperature to reach 120 C\u00ba", result));
        REQUIRE_FALSE(
            profile->try_match_pattern("// Wait extruder temperature to reach 265", result));
    }

    SECTION("Different temperature values") {
        REQUIRE(profile->try_match_pattern("// Wait bed temperature to reach 110", result));
        REQUIRE(result.message.find("110") != std::string::npos);
    }

    SECTION("Non-matching lines") {
        REQUIRE_FALSE(profile->try_match_pattern("Wait for temperature", result));
        REQUIRE_FALSE(profile->try_match_pattern("// Set bed temperature to 60", result));
    }
}

TEST_CASE("PrintStartProfile: progress mode detection", "[profile][print]") {
    CHECK(get_default_profile()->progress_mode() == PrintStartProfile::ProgressMode::WEIGHTED);
    auto artillery = PrintStartProfile::load("artillery_m1");
    REQUIRE(artillery->name() == "Artillery M1 Pro");
    CHECK(artillery->progress_mode() == PrintStartProfile::ProgressMode::SEQUENTIAL);
}

TEST_CASE("PrintStartProfile: a profile's chamber step is chamber heating, not a soak",
          "[profile][print][chamber]") {
    for (const auto& [name, line] :
         {std::pair{"qidi", "M191 S45"}, std::pair{"artillery_m1", "[AM1P] State: HEAT_CHAMBER"}}) {
        CAPTURE(name, line);
        auto profile = PrintStartProfile::load(name);
        PrintStartProfile::MatchResult r;
        REQUIRE((profile->try_match_signal(line, r) || profile->try_match_pattern(line, r)));
        CHECK(r.phase == PrintStartPhase::HEATING_CHAMBER);
    }
}

TEST_CASE("PrintStartProfile: adaptive_meshing flag parses correctly", "[profile][print][mesh]") {
    for (const auto& [name, adaptive] :
         {std::pair{"snapmaker_u1", true}, std::pair{"default", false}, std::pair{"forge_x", false},
          std::pair{"creality_k2", true}}) {
        CAPTURE(name);
        auto profile = PrintStartProfile::load(name);
        REQUIRE(profile != nullptr);
        CHECK(profile->adaptive_meshing() == adaptive);
    }
}

TEST_CASE("PrintStartProfile: a missing or hostile profile name yields the default",
          "[profile][print]") {
    for (const char* name : {"nonexistent_profile_xyz", "", "../../../etc/passwd"}) {
        CAPTURE(name);
        auto profile = PrintStartProfile::load(name);
        REQUIRE(profile != nullptr);
        CHECK(profile->name() == "Generic");
        CHECK(profile->is_default());
        PrintStartProfile::MatchResult r;
        REQUIRE(profile->try_match_pattern("G28", r));
        CHECK(r.phase == PrintStartPhase::HOMING);
    }
}

TEST_CASE("PrintStartProfile: an unparseable default.json yields an empty Generic profile",
          "[profile][print]") {
    // A user copy of default.json outranks the shipped one, so a broken edit is
    // the realistic way to lose the generic profile.
    helix::ConfigDirGuard config_dir("print_start_profile_default");
    std::filesystem::create_directories(config_dir.dir / "print_start_profiles");
    std::ofstream(config_dir.dir / "print_start_profiles" / "default.json")
        << R"({"name": "Generic", "response_patterns": [)";

    helix::LogCapture log;
    auto profile = PrintStartProfile::load_default();
    REQUIRE(profile != nullptr);
    CHECK(log.has_line_with({"error", "No readable default.json"}));
    CHECK(profile->name() == "Generic");
    CHECK(profile->is_default());
    PrintStartProfile::MatchResult result;
    CHECK_FALSE(profile->try_match_pattern("G28", result));
    CHECK_FALSE(profile->has_phase_object());

    // A named profile that is missing falls back to the same empty profile.
    CHECK(PrintStartProfile::load("nonexistent_profile_xyz")->name() == "Generic");
}

TEST_CASE("PrintStartProfile: the generic profile reads commands, narration and display text",
          "[profile][print][pattern][phase_object]") {
    auto profile = get_default_profile();
    REQUIRE(profile->name() == "Generic");

    // Klipper does not echo commands issued inside a gcode_macro, so a macro-driven
    // PRINT_START reaches the screen only through display_status.message.
    REQUIRE(profile->has_phase_object());
    CHECK(profile->phase_object_name() == "display_status");
    CHECK(profile->phase_object_field() == "message");
    CHECK(profile->phase_object_context_field().empty());

    const LineRow rows[] = {
        {"Homing...", PrintStartPhase::HOMING},
        {"Cleaning Nozzle", PrintStartPhase::CLEANING},
        {"Cleaning nozzle...", PrintStartPhase::CLEANING},
        {"Bed mesh", PrintStartPhase::BED_MESH},
        {"Bed Mesh", PrintStartPhase::BED_MESH},
        {"Heating chamber: 45c", PrintStartPhase::HEATING_CHAMBER},
        {"Waiting for chamber temp", PrintStartPhase::HEATING_CHAMBER},
        {"Bed soak - 2 minutes remaining", PrintStartPhase::SOAKING},
        {"Bed soak finished", PrintStartPhase::SOAKING},
        // The soak entry sits after the bed-heating one, so each keeps its own label.
        {"Heat soak", PrintStartPhase::SOAKING, "Heat Soaking..."},
        {"Heating Bed: 100c", PrintStartPhase::HEATING_BED, "Heating Bed..."},
        {"Layer 12/240", kNoStep},
        {"ok", kNoStep},
        {"// Klipper state: Ready", kNoStep},
        {"T:210.5 /210.0 B:60.2 /60.0", kNoStep},
        {"echo: Command completed", kNoStep},
        {"TOOLHEAD_PARK_MACRO", kNoStep},
        {"SET_LED LED=nozzle RED=1", kNoStep},
        {"M141 S45", kNoStep}, // chamber temp, not bed or nozzle
        {"AFC_PARK", kNoStep},
        {"SMART_PARK", kNoStep},
        {"TOOLCHANGE TOOL=0", kNoStep},
        {"BED_MESH_CLEAR", kNoStep},
        {"SET_AFC_TOOLCHANGES TOOLCHANGES=0", kNoStep},
    };
    check_lines(*profile, rows);

    // No state patterns declared: the response patterns serve the display feed too.
    PrintStartProfile::MatchResult r;
    REQUIRE(profile->try_match_state("Cleaning Nozzle", r));
    CHECK(r.phase == PrintStartPhase::CLEANING);
    CHECK_FALSE(profile->try_match_state("Layer 12/240", r));
}

TEST_CASE("PrintStartProfile: creality_k1 reads captured K1C responses", "[profile][print][k1]") {
    const LineRow rows[] = {
        {"// not prepare.", PrintStartPhase::INITIALIZING},
        {"// x_axes: xyz", PrintStartPhase::HOMING},
        {"// [CLEAR_NOZZLE_QUICK] src_pos[2]:3.28", PrintStartPhase::CLEANING},
        {"CX_PRINT_LEVELING_CALIBRATION", PrintStartPhase::BED_MESH},
        {"// probe at 50.000,50.000 is z=1.23", PrintStartPhase::BED_MESH},
        {"// can_break_flag = 0", PrintStartPhase::HEATING_NOZZLE},
        {"// can_break_flag = 3", PrintStartPhase::PURGING},
        {"// can_break_flag is 3", PrintStartPhase::PURGING},
        {"// print prepared", PrintStartPhase::COMPLETE},
        {"// wait temp end", kNoStep},
        {"// wait temp start", kNoStep},
        {"// x_park = -104.5", kNoStep},
        {"// y_park = 104.5", kNoStep},
        {"// Run Current: 0.56A Hold Current: 0.56A", kNoStep},
        {"B:56.8 /55.0 T0:175.3 /220.0", kNoStep},
        {"File opened:Cube_PLA_25m49s.gcode Size:224837", kNoStep},
        {"File selected", kNoStep},
        {"Done printing file", kNoStep},
    };
    check_lines(*shipped_profile("creality_k1"), rows);
}

// Captured from a live U1, whose PRINT_START macro is empty: SET_ACTION_CODE echoes carry the
// pre-print, in two verb forms. PRINT_BED_DETECTING arrives only through the second.
TEST_CASE("PrintStartProfile: snapmaker_u1 reads captured U1 signals and lines",
          "[profile][print][snapmaker][signal]") {
#define SET_CODE(code) "// Success: Set action code " code
#define CHANGED(code) "// Success: Changed main state to PRINTING with action " code
    const auto init = PrintStartPhase::INITIALIZING;
    const auto mesh = PrintStartPhase::BED_MESH;
    const auto soak = PrintStartPhase::SOAKING;
    const auto home = PrintStartPhase::HOMING;
    const LineRow rows[] = {
        {SET_CODE("PRINT_SWITCH_CHECKING"), init, "Checking extruders..."},
        {SET_CODE("PRINT_AUTO_FEEDING"), init, "Loading filament..."},
        {SET_CODE("PRINT_REPLENISHING"), init, "Replenishing filament..."},
        {SET_CODE("DETECT_PLATE"), mesh, "Detecting plate..."},
        {SET_CODE("PRINT_PREEXTRUDING"), PrintStartPhase::PURGING, "Priming..."},
        {SET_CODE("BED_PREHEATING"), soak, "Heat Soaking..."},
        {SET_CODE("BED_PRESCANNING"), mesh, "Validating bed mesh..."},
        {SET_CODE("BED_LEVELING"), mesh, "Bed mesh..."},
        {CHANGED("PRINT_BED_DETECTING"), mesh, "Inspecting bed..."},
        {CHANGED("PRINT_SWITCH_CHECKING"), init, "Checking extruders..."},
        {CHANGED("DETECT_PLATE"), mesh, "Detecting plate..."},
        {CHANGED("BED_PREHEATING"), soak, "Heat Soaking..."},
        {CHANGED("BED_PRESCANNING"), mesh, "Validating bed mesh..."},
        {CHANGED("BED_LEVELING"), mesh, "Bed mesh..."},
        // IDLE brackets every real phase and must not steer the screen.
        {SET_CODE("IDLE"), kNoStep},
        {CHANGED("IDLE"), kNoStep},
        {SET_CODE("FOO_UNKNOWN"), kNoStep},
        {SET_CODE("DETECT_PLATE") "\r", mesh},
        // One per axis trigger during G28.
        {"// trigger_mcu_pos: {'stepper_y': 7794, 'stepper_x': -97442}", home, "Homing axes..."},
        {"// trigger_mcu_pos: {'stepper_x': -97378, 'stepper_y': 4660}", home},
        {"// probe_start_x: 5.41250, probe_start_y: 4.79219", kNoStep},
        // Opens every G28 Z, so it is no mesh point; z_mesh_complete ends that same G28 Z.
        {"// z offset: -0.05", home, "Probing Z..."},
        {"// z_mesh_complete: 0.2980673660155705", kNoStep},
        // Klippy-internal commands never reach Moonraker's gcode_store.
        {"G28 X Y", kNoStep},
        {"M109 S250", kNoStep},
        {"BED_MESH_CALIBRATE", kNoStep},
        {"VORON_PURGE", kNoStep},
        {"CLEAN_NOZZLE", kNoStep},
        {"// [feed] FEED_AUTO MODULE=left CHANNEL=1 LOAD=1 PRINTING=1 EXTRUDER=0", kNoStep},
    };
#undef SET_CODE
#undef CHANGED
    check_lines(*shipped_profile("snapmaker_u1"), rows);
}

// Every line is verbatim from K2 Plus klippy.log captures; see PRINT_START_PROFILES.md.
TEST_CASE("PrintStartProfile: creality_k2 reads captured K2 Plus lines", "[profile][print][k2]") {
    auto profile = shipped_profile("creality_k2");
    const LineRow rows[] = {
        {"// [DEBUG]_handle_home_rails_begin", PrintStartPhase::HOMING},
        {"[DEBUG]_handle_home_rails_begin", PrintStartPhase::HOMING},
        {"// x_park = 175.0 ", PrintStartPhase::HOMING},
        {"// send query_z_align cur_retries:0 oid=4", PrintStartPhase::Z_TILT},
        {"// [NOZZLE_CLEAR] START NOZZLE_CLEAR COUNT:0", PrintStartPhase::CLEANING},
        {"[NOZZLE_CLEAR] FINISH NOZZLE_CLEAR", PrintStartPhase::CLEANING},
        {"// [GCODE]BOX_NOZZLE_CLEAN", PrintStartPhase::CLEANING},
        {"// exist_points[81], config_points[81]", PrintStartPhase::BED_MESH},
        // The box's move to the extrude position marks the flush stretch.
        {"[GCODE]BOX_GO_TO_EXTRUDE_POS", PrintStartPhase::PURGING},
        {"// flush_temp: 220", PrintStartPhase::PURGING},
        {"// flush_len: 101.250000", PrintStartPhase::PURGING},
        // M104 + TEMPERATURE_WAIT is the wipe heat; the M109 echoes come after the wiper, and
        // are the only route into a heating phase for the heater correction to work from.
        {"[GCODE]TEMPERATURE_WAIT SENSOR=extruder MINIMUM=175 MAXIMUM=185",
         PrintStartPhase::HEATING_NOZZLE},
        {"// [GCODE]M109 S170", PrintStartPhase::HEATING_NOZZLE},
        {"[GCODE]M190 S60", PrintStartPhase::HEATING_BED},
        {"[GCODE]BED_MESH_CALIBRATE", PrintStartPhase::BED_MESH},
        {"[GCODE]BED_MESH_CALIBRATE PROFILE=adaptive ADAPTIVE=1", PrintStartPhase::BED_MESH},
        // Emitted three times per start and again at the end of the print.
        {"[GCODE]BED_MESH_CLEAR", kNoStep},
        // Our own pre-start command echoed back; a match would consume the real phase.
        {"[GCODE]BED_MESH_CALIBRATE_START_PRINT GCODE_FILE='bench.gcode' BED_TEMP=60 "
         "EXTRUDER_TEMP=220",
         kNoStep},
        // The Z re-verify 3.5 minutes past the real G28.
        {"// [G28_RE_CHECK]", kNoStep},
        {"// cmd: GET_BOX_STATE", kNoStep},
        {"// [DISTUURB_CTL]SET_FANS=0.60 bak_fans=1.00", kNoStep},
        {"// z1 Photoelectric switch triggered", kNoStep},
        {"// [GCODE]G1 X175.00 Y175.00 Z5.00 F6000.00", kNoStep},
        {"// [WHY_DEBUG]get_z_now_comp now_comp:0.017 target_temp:140.00 G28_temp:139.21", kNoStep},
        {"// temp_pos:0.29644158299197443", kNoStep},
    };
    check_lines(*profile, rows);

    // NOZZLE_CLEAR pushes filament before it wipes, so it owns that purge. The finish line and
    // BOX_NOZZLE_CLEAN own nothing: the purge around the latter is the real one.
    PrintStartProfile::MatchResult r;
    REQUIRE(profile->try_match_pattern("[NOZZLE_CLEAR] START NOZZLE_CLEAR COUNT:0", r));
    CHECK(r.owns == std::vector<PrintStartPhase>{PrintStartPhase::PURGING});
    REQUIRE(profile->try_match_pattern("[NOZZLE_CLEAR] FINISH NOZZLE_CLEAR", r));
    CHECK(r.owns.empty());
    REQUIRE(profile->try_match_pattern("[GCODE]BOX_NOZZLE_CLEAN", r));
    CHECK(r.owns.empty());
    // A start with echo off narrates nothing; the position classifier covers it.
    CHECK(profile->position_signals());
}

TEST_CASE("PrintStartProfile: what a shipped profile must not carry",
          "[profile][print][phase_object][status_signals]") {
    // The U1 idles ~90s in state=printing with heater targets cleared, so a temps-ready timer
    // would announce priming before it has homed.
    CHECK(shipped_profile("snapmaker_u1")->silent_progression().empty());
    // An AD5M's bed runs -110..110: a both-axes-negative rule fires on the mesh's first point.
    CHECK(shipped_profile("forge_x")->status_signals().empty());

    const auto k2 = shipped_profile("creality_k2");
    CHECK_FALSE(k2->has_phase_object());
    CHECK(k2->phase_object_name().empty());
    CHECK(k2->phase_object_field().empty());
    CHECK(k2->status_signals().empty());
    CHECK(k2->required_status_objects().empty());
}

/**
 * Every line below is a verbatim gcode_response captured from a K2 Plus
 * pre-print on 2026-08-16 (klippy.log 12:18:50-12:29:02, print
 * quattrobox_bottom_cover_ASA-GF). The profile matches what the firmware
 * actually echoes, not the macro *names* in gcode_macro.cfg, which never appear
 * in a real print's output.
 */

TEST_CASE("PrintStartProfile: forge_x names steps from state strings and positive console lines",
          "[profile][print][phase_object][pattern]") {
    auto profile = shipped_profile("forge_x");
    REQUIRE(profile->has_phase_object());
    CHECK(profile->phase_object_name() == "operation_context");
    CHECK(profile->phase_object_field() == "current_state");
    CHECK(profile->phase_object_context_field() == "context_types");
    CHECK(profile->required_status_objects() == std::vector<std::string>{"operation_context"});

    // "<innermost context type>/<current_state>": the whole Forge-X 1.4.2 START_PRINT
    // vocabulary that names a phase.
    // clang-format off
    const LineRow states[] = {
        {"print/CHECKING FILE",             PrintStartPhase::INITIALIZING,   "Verifying file..."},
        {"print/HOMING",                    PrintStartPhase::HOMING,         "Homing..."},
        {"nozzle_clean/HOMING",             PrintStartPhase::HOMING,         "Homing..."},
        {"nozzle_clean/HEATING",            PrintStartPhase::HEATING_BED,    "Heating..."},
        {"kamp/HEATING",                    PrintStartPhase::HEATING_BED,    "Heating..."},
        {"bed_level/HEATING",               PrintStartPhase::HEATING_BED,    "Heating..."},
        {"nozzle_clean/HEATING BED",        PrintStartPhase::HEATING_BED,    "Heating Bed..."},
        {"print/HEATING BED",               PrintStartPhase::HEATING_BED,    "Heating Bed..."},
        {"nozzle_clean/HEATING NOZZLE",     PrintStartPhase::HEATING_NOZZLE, "Heating Nozzle..."},
        {"print/HEATING NOZZLE",            PrintStartPhase::HEATING_NOZZLE, "Heating Nozzle..."},
        {"nozzle_clean/PREPARING TO CLEAN", PrintStartPhase::CLEANING,       "Preparing to clean..."},
        {"nozzle_clean/CLEANING",           PrintStartPhase::CLEANING,       "Cleaning nozzle..."},
        {"nozzle_clean/COOLING NOZZLE",     PrintStartPhase::CLEANING,       "Cooling for probing..."},
        {"nozzle_clean/FINISHING",          PrintStartPhase::CLEANING,       "Finishing clean..."},
        {"kamp/COOLING NOZZLE",             PrintStartPhase::HEATING_NOZZLE, "Cooling for probing..."},
        {"kamp/LEVELING",                   PrintStartPhase::BED_MESH,       "Creating bed mesh..."},
        {"bed_level/LEVELING",              PrintStartPhase::BED_MESH,       "Creating bed mesh..."},
        {"mesh_validation/CHECKING MESH",   PrintStartPhase::BED_MESH,       "Validating bed mesh..."},
        {"print/PARKING",                   PrintStartPhase::HEATING_NOZZLE, "Preparing..."},
        {"print/RESUMING HEAT",             PrintStartPhase::HEATING_NOZZLE, "Reheating..."},
        {"print/PRIMING",                   PrintStartPhase::PURGING,        "Priming nozzle..."},
        {"print/PRINTING",                  PrintStartPhase::COMPLETE,       "Starting print..."},
    };
    // clang-format on
    for (const auto& row : states) {
        CAPTURE(row.line);
        PrintStartProfile::MatchResult r;
        REQUIRE(profile->try_match_state(row.line, r));
        CHECK(r.phase == row.phase);
        CHECK(r.message == row.message);
    }

    // FINISHING ends a nested step, the print context's LEVELING only picks how to level, the
    // profile states mean no mesh runs, a state needs its context, and a console line is not one.
    for (const char* state :
         {"bed_level/FINISHING", "auto_bed_level/FINISHING", "print/LEVELING",
          "print/LOADING PROFILE", "print/USING LOADED PROFILE", "print/SKIPPING LEVELING",
          "print/COOLING NOZZLE", "nozzle_clean/COOLING BED", "FINISHING", "PRINTING", "LEVELING",
          "HOMING", "/PRINTING", "kamp/PRINTING", "nozzle_clean/FINISHING CLEAN",
          "info Cleaning nozzle with a priming line", ""}) {
        CAPTURE(state);
        PrintStartProfile::MatchResult r;
        CHECK_FALSE(profile->try_match_state(state, r));
    }

    // Console lines from the 1.4.2 capture. KAMP announces itself minutes before its mesh.
    const LineRow console[] = {
        {"info Cleaning nozzle with a priming line", PrintStartPhase::PURGING},
        {"// Clean to X: -10, Z: -2.0158333331508258", PrintStartPhase::CLEANING},
        {"// Initiating KAMP bed leveling", kNoStep},
        {"info Started stock nozzle cleaning 265.0/105.0", kNoStep},
        {"info Cleaning Z-Offsets:", kNoStep},
        {"// Temperature waiting done.", kNoStep},
        {"!! Detected bed pressure. Please ensure the bed is clean!", kNoStep},
        {"// Starting Smart Park...", kNoStep},
        {"// Smart Park location: 110.0,100.0,10.0.", kNoStep},
        {"// Mesh Bed Leveling Complete", kNoStep},
        {"info Algorithm: LINE_PURGE", kNoStep},
        {"HOMING", kNoStep},
        {"print/HOMING", kNoStep}, // a state key is not a console line
    };
    check_lines(*profile, console);
}

TEST_CASE("PrintStartProfile: declared state patterns win over response patterns",
          "[profile][print][phase_object]") {
    // The response-pattern fallback applies only to a profile that declares no
    // state patterns of its own: a profile carrying both keeps the two feeds
    // separate, so console-only vocabulary never leaks into the state feed.
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"({"name":"t7",)"
        R"("response_patterns":[)"
        R"({"pattern":"G28","phase":"HOMING","message":"Homing...","weight":10}],)"
        R"("state_patterns":[)"
        R"({"pattern":"CLEANING","phase":"CLEANING","message":"Cleaning Nozzle...","weight":5}]})"));
    REQUIRE(profile != nullptr);

    PrintStartProfile::MatchResult result;
    REQUIRE(profile->try_match_state("CLEANING", result));
    CHECK(result.phase == PrintStartPhase::CLEANING);
    REQUIRE_FALSE(profile->try_match_state("G28", result));

    // The console feed is untouched by the fallback either way.
    REQUIRE(profile->try_match_pattern("G28", result));
    CHECK(result.phase == PrintStartPhase::HOMING);
}

TEST_CASE("PrintStartProfile: a pattern's hold, probe flag and owned phases",
          "[profile][print][pattern][hold][owns]") {
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"({"name":"attrs",)"
        R"("response_patterns":[)"
        R"({"pattern":"Soak: ([0-9.]+)m","phase":"SOAKING","hold_minutes_group":1},)"
        R"({"pattern":"Wait: ([0-9.]+)m","phase":"SOAKING","hold_minutes_group":2},)"
        R"({"pattern":"G28","phase":"HOMING"},)"
        R"({"pattern":"^clear$","phase":"CLEANING","owns":["PURGING","purging"]},)"
        R"({"pattern":"^wipe$","phase":"CLEANING"},)"
        R"({"pattern":"^odd$","phase":"CLEANING","owns":"PURGING"},)"
        R"({"pattern":"^bad$","phase":"CLEANING","owns":["NOT_A_PHASE",3,"CLEANING","IDLE"]}],)"
        R"("state_patterns":[)"
        R"({"pattern":"Dwell ([0-9]+) min","phase":"SOAKING","hold_minutes_group":1},)"
        R"({"pattern":"^check$","phase":"BED_MESH","counts_probes":false},)"
        R"({"pattern":"^mesh$","phase":"BED_MESH"},)"
        R"({"pattern":"^string$","phase":"BED_MESH","counts_probes":"no"}]})"));
    REQUIRE(profile != nullptr);
    PrintStartProfile::MatchResult r;

    REQUIRE(profile->try_match_pattern("// Soak: 2.5m", r));
    CHECK(r.hold_seconds == 150);
    REQUIRE(profile->try_match_pattern("G28", r));
    CHECK(r.hold_seconds == 0); // a match without a hold clears the last one
    REQUIRE(profile->try_match_pattern("// Wait: 3m", r));
    CHECK(r.hold_seconds == 0); // no such capture group
    REQUIRE(profile->try_match_state("Dwell 4 min", r));
    CHECK(r.hold_seconds == 240);

    REQUIRE(profile->try_match_state("check", r));
    CHECK_FALSE(r.counts_probes);
    for (const char* state : {"mesh", "string"}) {
        CAPTURE(state);
        REQUIRE(profile->try_match_state(state, r));
        CHECK(r.counts_probes);
    }
    REQUIRE(shipped_profile("forge_x")->try_match_state("mesh_validation/CHECKING MESH", r));
    CHECK_FALSE(r.counts_probes);
    REQUIRE(shipped_profile("forge_x")->try_match_state("kamp/LEVELING", r));
    CHECK(r.counts_probes);

    REQUIRE(profile->try_match_pattern("clear", r));
    CHECK(r.owns == std::vector<PrintStartPhase>{PrintStartPhase::PURGING});
    // Nothing declared, not an array, or only names that cannot be owned.
    for (const char* line : {"wipe", "odd", "bad"}) {
        CAPTURE(line);
        REQUIRE(profile->try_match_pattern(line, r));
        CHECK(r.owns.empty());
    }
}

TEST_CASE("PrintStartProfile: phase_object declarations, well formed and not",
          "[profile][print][phase_object]") {
    using nlohmann::json;
    CHECK(PrintStartProfile::innermost_context(json::array({"print", "kamp", "nozzle_clean"})) ==
          "nozzle_clean");
    CHECK(PrintStartProfile::innermost_context(json::array({"print"})) == "print");
    CHECK(PrintStartProfile::innermost_context(json("kamp")) == "kamp");
    for (const auto& none : {json::array(), json(nullptr), json(3), json::array({"print", 7})}) {
        CAPTURE(none.dump());
        CHECK(PrintStartProfile::innermost_context(none).empty());
    }
    CHECK(PrintStartProfile::qualify_state("kamp", "LEVELING") == "kamp/LEVELING");
    CHECK(PrintStartProfile::qualify_state("", "LEVELING") == "/LEVELING");

#define OBJECT R"("object":"operation_context")"
#define FIELD R"("field":"current_state")"
    struct Row {
        std::string phase_object;
        bool kept;
        const char* context_field;
    };
    const Row rows[] = {
        {"{" OBJECT "," FIELD R"(,"context_field":"context_types"})", true, "context_types"},
        {"{" OBJECT "," FIELD "}", true, ""},
        {"{" OBJECT "," FIELD R"(,"context_field":""})", false, ""},
        {"{" OBJECT "," FIELD R"(,"context_field":3})", false, ""},
        {"{" OBJECT "," FIELD R"(,"context_field":null})", false, ""},
        {"{" OBJECT "," FIELD R"(,"context_field":["context_types"]})", false, ""},
        {"{" OBJECT R"(,"context_field":"x"})", false, ""},
        {"{" OBJECT "}", false, ""},
        {R"("operation_context")", false, ""},
        {R"({"object":"",)" FIELD "}", false, ""},
    };
#undef OBJECT
#undef FIELD
    for (const auto& row : rows) {
        CAPTURE(row.phase_object);
        auto profile = PrintStartProfileTestAccess::parse(
            json::parse(R"({"name":"po","phase_object":)" + row.phase_object + "}"));
        REQUIRE(profile != nullptr);
        CHECK(profile->has_phase_object() == row.kept);
        CHECK(profile->phase_object_context_field() == row.context_field);
        // The context rides in the same object, so nothing more is subscribed.
        CHECK(profile->required_status_objects() ==
              (row.kept ? std::vector<std::string>{"operation_context"}
                        : std::vector<std::string>{}));
    }
}

TEST_CASE("PrintStartProfile: malformed state_patterns entries are skipped",
          "[profile][print][phase_object]") {
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"({"name":"t5","phase_object":{"bogus":1},"state_patterns":[)"
        R"({"pattern":"HOMING","phase":"HOMING","message":"Homing...","weight":5},)"
        R"({"pattern":"NO_PHASE"},)"
        R"({"pattern":"[UNCLOSED","phase":"CLEANING"},)"
        R"({"phase":"PURGING"},)"
        R"("not-an-object",)"
        R"({"pattern":"PURGING","phase":"PURGING","message":"Purging...","weight":10}]})"));
    REQUIRE(profile != nullptr);

    PrintStartProfile::MatchResult result;

    // The two well-formed entries survive.
    REQUIRE(profile->try_match_state("HOMING", result));
    CHECK(result.phase == PrintStartPhase::HOMING);
    CHECK(result.message == "Homing...");
    CHECK(result.progress == 5);

    REQUIRE(profile->try_match_state("PURGING", result));
    CHECK(result.phase == PrintStartPhase::PURGING);
    CHECK(result.progress == 10);

    // Every malformed entry is dropped, not half-applied: the entry missing
    // its phase must never fire, and the invalid regex must not abort the
    // parse of the entries after it.
    REQUIRE_FALSE(profile->try_match_state("NO_PHASE", result));
    REQUIRE_FALSE(profile->try_match_state("CLEANING", result));
    REQUIRE(profile->has_phase_object() == false);
    REQUIRE(profile->required_status_objects().empty());
}

TEST_CASE("PrintStartProfile: the default rules read heating and extrusion from status frames",
          "[profile][print][status_signals]") {
    auto profile = get_default_profile();
    REQUIRE(profile->name() == "Generic");
    const auto& rules = profile->status_signals();
    REQUIRE(rules.size() == 3); // no position guesses: ambiguous without narration
    CHECK(rules[0].object == "heater_bed");
    CHECK(rules[1].object == "extruder");
    CHECK(rules[2].object == "motion_report");

    struct Row {
        size_t rule;
        const char* reading;
        bool held;
    };
    // Extrusion with the head still is a load push or a stationary purge, which the
    // collector's purge-shape check judges.
    const Row rows[] = {
        {0, R"({"target":60,"temperature":25})", true},
        {0, R"({"target":60,"temperature":59})", false},
        {0, R"({"target":0,"temperature":25})", false},
        {1, R"({"target":220,"temperature":100})", true},
        {1, R"({"target":220,"temperature":219})", false},
        {1, R"({"target":0,"temperature":25})", false},
        {2, R"({"live_extruder_velocity":2,"live_velocity":50})", true},
        {2, R"({"live_extruder_velocity":2,"live_velocity":0})", false},
        {2, R"({"live_extruder_velocity":0,"live_velocity":50})", false},
        {2, R"({"live_extruder_velocity":-1,"live_velocity":50})", false},
    };
    const PrintStartPhase phases[] = {PrintStartPhase::HEATING_BED, PrintStartPhase::HEATING_NOZZLE,
                                      PrintStartPhase::PURGING};
    for (const auto& row : rows) {
        CAPTURE(row.rule, row.reading);
        PrintStartProfile::MatchResult r;
        const bool held =
            profile->evaluate_status_signal(nlohmann::json::parse(row.reading), rules[row.rule], r);
        CHECK(held == row.held);
        if (held) {
            CHECK(r.phase == phases[row.rule]);
        }
    }
    CHECK(rules[2].after_heat);
    CHECK_FALSE(rules[1].after_heat);

    // A display label naming a target sets the phase without narrating.
    PrintStartProfile::MatchResult r;
    for (const char* label : {"Bed: 90c", "Hotend: 270c"}) {
        REQUIRE(profile->try_match_pattern(label, r));
        CHECK_FALSE(r.narrates);
    }
    REQUIRE(profile->try_match_pattern("M190 S90", r));
    CHECK(r.narrates);

    // The phase object leads, then the rule objects in file order.
    CHECK(profile->required_status_objects() ==
          std::vector<std::string>{"display_status", "heater_bed", "extruder", "motion_report"});
}

TEST_CASE("PrintStartProfile: malformed status_signals entries are skipped",
          "[profile][print][status_signals]") {
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"({"name":"t7","status_signals":[)"
        R"({"name":"good","object":"toolhead","when":[{"field":"position","index":0,"op":"lt","value":0}],"phase":"PURGING","message":"m","weight":7},)"
        R"("not-an-object",)"
        R"({"object":"toolhead","when":[{"field":"x","op":"lt","value":0}],"phase":"PURGING"},)"
        R"({"name":"no_object","when":[{"field":"x","op":"lt","value":0}],"phase":"PURGING"},)"
        R"({"name":"no_when","object":"toolhead","phase":"PURGING"},)"
        R"({"name":"empty_when","object":"toolhead","when":[],"phase":"PURGING"},)"
        R"({"name":"bad_op","object":"toolhead","when":[{"field":"x","op":"between","value":0}],"phase":"PURGING"},)"
        R"({"name":"bad_second","object":"toolhead","when":[{"field":"x","op":"lt","value":0},{"field":"y","op":"between","value":0}],"phase":"PURGING"},)"
        R"({"name":"no_op","object":"toolhead","when":[{"field":"x","value":0}],"phase":"PURGING"},)"
        R"({"name":"no_tolerance","object":"toolhead","when":[{"field":"x","op":"near","value":5}],"phase":"PURGING"},)"
        R"({"name":"zero_tolerance","object":"toolhead","when":[{"field":"x","op":"near","value":5,"tolerance":0}],"phase":"PURGING"},)"
        R"({"name":"no_rhs","object":"toolhead","when":[{"field":"x","op":"lt"}],"phase":"PURGING"},)"
        R"({"name":"ambiguous_rhs","object":"toolhead","when":[{"field":"x","op":"lt","value":1,"ref_field":"y"}],"phase":"PURGING"},)"
        R"({"name":"bad_index","object":"toolhead","when":[{"field":"x","index":-1,"op":"lt","value":0}],"phase":"PURGING"},)"
        R"({"name":"fractional_index","object":"toolhead","when":[{"field":"x","index":1.5,"op":"lt","value":0}],"phase":"PURGING"},)"
        R"({"name":"no_phase","object":"toolhead","when":[{"field":"x","op":"lt","value":0}]},)"
        R"({"name":"idle_phase","object":"toolhead","when":[{"field":"x","op":"lt","value":0}],"phase":"IDLE"},)"
        R"({"name":"good","object":"toolhead","when":[{"field":"x","op":"lt","value":0}],"phase":"HOMING"},)"
        R"({"name":"late_good","object":"motion_report","when":[{"field":"live_extruder_velocity","op":"gt","value":0}],"phase":"HOMING","message":"m2","weight":9}]})"));
    REQUIRE(profile != nullptr);

    // Every malformed entry is dropped whole - a rule with one bad predicate
    // is not a narrower AND-list. The well-formed first entry survives with
    // its own phase (a duplicate name never overwrites it), and parsing
    // continues past every failure to reach the last entry.
    const auto& rules = profile->status_signals();
    REQUIRE(rules.size() == 2);
    REQUIRE(rules[0].name == "good");
    REQUIRE(rules[0].phase == PrintStartPhase::PURGING);
    REQUIRE(rules[0].weight == 7);
    REQUIRE(rules[1].name == "late_good");
    REQUIRE(rules[1].object == "motion_report");
    REQUIRE(rules[1].when[0].op == PrintStartProfile::StatusPredicate::Op::GT);

    // No declaration, or one that is not an array, is no rules and no subscription.
    for (const char* text :
         {R"({"name":"t6"})", R"({"name":"t6b","status_signals":{"name":"x"}})"}) {
        CAPTURE(text);
        auto none = PrintStartProfileTestAccess::parse(nlohmann::json::parse(text));
        REQUIRE(none != nullptr);
        CHECK(none->status_signals().empty());
        CHECK(none->required_status_objects().empty());
    }
}

TEST_CASE("PrintStartProfile: status-signal predicate ops table",
          "[profile][print][status_signals]") {
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"({"name":"t8","status_signals":[)"
        R"({"name":"eq","object":"o","when":[{"field":"scalar","op":"eq","value":9.5}],"phase":"HOMING","message":"eq holds","weight":1},)"
        R"({"name":"ne","object":"o","when":[{"field":"scalar","op":"ne","value":9}],"phase":"HOMING","weight":2},)"
        R"({"name":"gt","object":"o","when":[{"field":"target","op":"gt","value":50}],"phase":"HOMING","weight":3},)"
        R"({"name":"lt_index","object":"o","when":[{"field":"a.list","index":1,"op":"lt","value":14.5}],"phase":"HOMING","weight":4},)"
        R"({"name":"near_in","object":"o","when":[{"field":"scalar","op":"near","value":10,"tolerance":0.6}],"phase":"HOMING","weight":5},)"
        R"({"name":"near_out","object":"o","when":[{"field":"scalar","op":"near","value":10,"tolerance":0.4}],"phase":"HOMING","weight":6},)"
        R"({"name":"and_list","object":"o","when":[{"field":"target","op":"gt","value":0},{"field":"temperature","op":"lt","ref_field":"target","offset":-2}],"phase":"HEATING_BED","message":"and holds","weight":7},)"
        R"({"name":"and_second_fails","object":"o","when":[{"field":"target","op":"gt","value":0},{"field":"temperature","op":"gt","ref_field":"target"}],"phase":"HOMING","weight":8},)"
        R"({"name":"offset_literal","object":"o","when":[{"field":"scalar","op":"gt","value":5,"offset":3}],"phase":"HOMING","weight":9},)"
        R"({"name":"missing_field","object":"o","when":[{"field":"absent","op":"gt","value":0}],"phase":"HOMING","weight":10},)"
        R"({"name":"non_numeric","object":"o","when":[{"field":"text","op":"eq","value":1}],"phase":"HOMING","weight":11},)"
        R"({"name":"index_range","object":"o","when":[{"field":"a.list","index":7,"op":"gt","value":0}],"phase":"HOMING","weight":12},)"
        R"({"name":"ref_missing","object":"o","when":[{"field":"scalar","op":"lt","ref_field":"absent"}],"phase":"HOMING","weight":13}]})"));
    REQUIRE(profile != nullptr);

    const nlohmann::json status = nlohmann::json::parse(
        R"({"scalar":9.5,"target":60,"temperature":25,"text":"abc","a":{"list":[3,14,15]}})");

    const auto& rules = profile->status_signals();
    REQUIRE(rules.size() == 13);

    struct Row {
        size_t rule;
        bool expected;
    };
    const Row rows[] = {
        {0, true},   // eq: 9.5 == 9.5
        {1, true},   // ne: 9.5 != 9
        {2, true},   // gt: 60 > 50
        {3, true},   // lt with array index: list[1] = 14 < 14.5
        {4, true},   // near: |9.5 - 10| = 0.5 < 0.6
        {5, false},  // near: 0.5 !< 0.4
        {6, true},   // AND of both, second against ref field: 25 < 60 - 2
        {7, false},  // AND fails on the second predicate: 25 > 60 is false
        {8, true},   // offset applies to a literal too: 9.5 > 5 + 3
        {9, false},  // field the frame does not carry
        {10, false}, // non-numeric field never satisfies a numeric op
        {11, false}, // array index out of range
        {12, false}, // ref field the frame does not carry
    };

    for (const auto& row : rows) {
        CAPTURE(rules[row.rule].name);
        PrintStartProfile::MatchResult result;
        const bool held = profile->evaluate_status_signal(status, rules[row.rule], result);
        CHECK(held == row.expected);
    }

    // A holding rule produces the same match shape a pattern match does.
    PrintStartProfile::MatchResult result;
    REQUIRE(profile->evaluate_status_signal(status, rules[0], result));
    CHECK(result.phase == PrintStartPhase::HOMING);
    CHECK(result.message == "eq holds");
    CHECK(result.progress == 1);

    REQUIRE(profile->evaluate_status_signal(status, rules[6], result));
    CHECK(result.phase == PrintStartPhase::HEATING_BED);
    CHECK(result.message == "and holds");
    CHECK(result.progress == 7);
}

TEST_CASE("PrintStartProfile: tag patterns, their progress and case sensitivity",
          "[profile][print][tag][pattern]") {
    auto profile = PrintStartProfileTestAccess::parse(nlohmann::json::parse(
        R"j({"name":"tags","tag_patterns":[)j"
        R"j({"pattern":"LOAD_UNIT","phase":"INITIALIZING","message":"Loading"},)j"
        R"j({"pattern":"flush ([0-9.]+)","phase":"PURGING","progress_group":1},)j"
        R"j({"pattern":"wipe ([0-9.]+)","phase":"CLEANING","progress_group":2}],)j"
        R"j("response_patterns":[)j"
        R"j({"pattern":"BOX_LOAD","phase":"INITIALIZING","case_sensitive":true},)j"
        R"j({"pattern":"g28","phase":"HOMING","case_sensitive":"yes"}]})j"));
    REQUIRE(profile != nullptr);
    PrintStartProfile::MatchResult r;

    REQUIRE(profile->try_match_tag("// LOAD_UNIT 2", r));
    CHECK(r.phase == PrintStartPhase::INITIALIZING);
    CHECK(r.message == "Loading");
    CHECK(r.reported_percent == -1);
    // The tag list and the response list are separate.
    CHECK_FALSE(profile->try_match_tag("G28", r));
    CHECK_FALSE(profile->try_match_pattern("// LOAD_UNIT 2", r));

    // Up to 1.5 is a fraction, above it a percent; both clamp. A match without progress, or a
    // group the pattern does not have, reports nothing.
    const std::pair<const char*, int> tags[] = {
        {"flush 0.42", 42}, {"flush 1.5", 100}, {"flush 75", 75},
        {"flush 250", 100}, {"LOAD_UNIT", -1},  {"wipe 0.5", -1},
    };
    for (const auto& tag : tags) {
        CAPTURE(tag.first);
        REQUIRE(profile->try_match_tag(tag.first, r));
        CHECK(r.reported_percent == tag.second);
    }
    const std::pair<double, int> reports[] = {
        {0.0, 0},    {0.005, 1}, {1.0, 100}, {2.0, 2},
        {99.6, 100}, {1e9, 100}, {-0.5, -1}, {std::nan(""), -1},
    };
    for (const auto& report : reports) {
        CAPTURE(report.first);
        CHECK(PrintStartProfile::percent_from_report(report.first) == report.second);
    }

    CHECK(profile->try_match_pattern("BOX_LOAD", r));
    CHECK_FALSE(profile->try_match_pattern("box_load", r));
    // A non-boolean value is ignored: the pattern stays case-insensitive.
    CHECK(profile->try_match_pattern("G28", r));
}

TEST_CASE("PrintStartProfile: the K2 profiles' tag patterns read the K2 tag stream",
          "[profile][print][tag][k2]") {
    struct Row {
        const char* line;
        PrintStartPhase phase;
        int percent;
    };
    const auto none = PrintStartPhase::IDLE;
    const auto purge = PrintStartPhase::PURGING;
    const auto load = PrintStartPhase::INITIALIZING;
    const Row rows[] = {
        {"// num: 0, velocity: 575.000000, percent 0.500000", purge, 50},
        {"// num: 0, velocity: 23.0, percent: 75", purge, 75},
        {"// velocity: 23.0 percent 1.000000", purge, 100},
        // "percent" alone, or with no number after it, is not the purge tag.
        {"// percent 0.5", none, 0},
        {"// num: 3, percent done", none, 0},
        {"// [box] cut sensor detected", load, -1},
        {"// [box] cut to return", load, -1},
        {"BOX_LOAD_MATERIAL", load, -1},
        {"box_load_material", none, 0},
        {"// probe at 190.000,8.000 is z=-0.580000", none, 0},
    };
    for (const char* name : {"creality_k2", "k2_improvements"}) {
        auto profile = shipped_profile(name);
        for (const auto& row : rows) {
            CAPTURE(name, row.line);
            PrintStartProfile::MatchResult r;
            REQUIRE(profile->try_match_tag(row.line, r) == (row.phase != none));
            if (row.phase != none) {
                CHECK(r.phase == row.phase);
                CHECK(r.reported_percent == row.percent);
                if (row.phase == load) {
                    CHECK(r.message == "Loading Filament...");
                }
            }
        }
    }
}
