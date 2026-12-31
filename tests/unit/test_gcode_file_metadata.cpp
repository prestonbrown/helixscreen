// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_color_metadata.h"
#include "gcode_footer_summary.h"
#include "gcode_wait_line.h"
#include "moonraker_client_mock.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::gcode::kGcodeTailWindowDefault;
using helix::gcode::parse_gcode_footer_summary;

namespace {

// The shape a real Orca-family footer has, condensed: the two lines that
// matter sit ~5 KB apart in the file with config noise in between.
constexpr const char* kRealFooter = R"(; EXECUTABLE_BLOCK_END

; filament used [mm] = 0.00, 0.00, 0.00, 0.00, 11534.28
; filament used [cm3] = 0.00, 0.00, 0.00, 0.00, 27.71
; filament used [g] = 0.00, 0.00, 0.00, 0.00, 34.35
; total filament used [g] = 34.35
; filament_type = PLA;ASA-GF;ASA-GF;PLA;ASA
; filament_colour = #FFFFFF;#1A1A1A;#1A1A1A;#C12E1F;#1A1A1A
; nozzle_diameter = 0.4
)";

} // namespace

TEST_CASE("parse_gcode_footer_summary - tools, grams and colors from a footer",
          "[gcode][footer_summary]") {
    // grams_per_tool stays slot-aligned with the tool index and is empty, not zero-filled,
    // without a usage line: the pre-print check reads an absent vector as unknown.
    struct Row {
        std::string footer;
        bool usage_line;
        std::set<int> tools;
        std::vector<double> grams;
        std::vector<std::string> colors;
    };
    static constexpr char kNoise[] = "\x01\x00;\xff= junk\n; filament used [g] = 4.0\n";
    const Row rows[] = {
        {kRealFooter,
         true,
         {4},
         {0, 0, 0, 0, 34.35},
         {"#FFFFFF", "#1A1A1A", "#1A1A1A", "#C12E1F", "#1A1A1A"}},
        {"; filament used [g] = 3.2, 0.00, 1.5, 0\n", true, {0, 2}, {3.2, 0, 1.5, 0}, {}},
        {"; filament used [g] = 0, 0.00, 0.0000, 0e5, 7\n", true, {4}, {0, 0, 0, 0, 7}, {}},
        {"; filament used [g] = 1e-3, 0.00\n", true, {0}, {0.001, 0}, {}}, // a trace is used
        {"; filament used [g] = -1.0, 2.0\n", true, {1}, {-1.0, 2.0}, {}},
        {"; filament used [g] = 1.5, abc, 2.5\n", true, {0, 2}, {1.5, 0, 2.5}, {}},
        {"; filament used [g] = 0.00, 0.00\n", true, {}, {0, 0}, {}}, // full scan needed
        {";filament used [g]=\t0.00 ,\t 5.5 \n", true, {1}, {0, 5.5}, {}},
        {"; Filament Used [G] = 0.00, 9.0\n", true, {1}, {0, 9.0}, {}},
        {"; filament used [g] = \n", true, {}, {0}, {}},
        {"; filament used [g] = 0.00, 8.5\r\n; filament_colour = #AABBCC;#DDEEFF\r\n",
         true,
         {1},
         {0, 8.5},
         {"#AABBCC", "#DDEEFF"}},
        {"; filament used [g] = 0.00, 8.5", true, {1}, {0, 8.5}, {}},
        // A windowed read starts mid-line and may end mid-line.
        {"0.00, 0.00, 99.9\n; filament used [g] = 0.00, 8.5\n", true, {1}, {0, 8.5}, {}},
        {"; filament used [g] = 0.00, 8.5, 3", true, {1, 2}, {0, 8.5, 3}, {}},
        {std::string(kNoise, sizeof(kNoise) - 1), true, {0}, {4.0}, {}},
        // A scalar total is never a per-tool answer.
        {"; total filament used [g] = 34.35\n", false, {}, {}, {}},
        {"", false, {}, {}, {}},
        {"; filament used [g]\n; filament_colour\n", false, {}, {}, {}},
        {"; filament_colour = #AABBCC;#112233\n", false, {}, {}, {"#AABBCC", "#112233"}},
        {"; filament_colour = #AABBCC\n; extruder_colour = #001122\n", false, {}, {}, {"#001122"}},
        {"; extruder_colour = ;;;;\n; filament_colour = #AABBCC;#DDEEFF\n",
         false,
         {},
         {},
         {"#AABBCC", "#DDEEFF"}},
        {"; filament_colour = #AABBCC\n; default_filament_colour = #FFFFFF\n"
         "; filament_colour_change = #000000\n",
         false,
         {},
         {},
         {"#AABBCC"}},
        {"; filament_colour = #AABBCC\n; filament_colour = #123456;#654321\n",
         false,
         {},
         {},
         {"#123456", "#654321"}},
    };
    for (const auto& r : rows) {
        INFO(r.footer);
        const auto s = parse_gcode_footer_summary(r.footer);
        CHECK(s.has_usage_line == r.usage_line);
        CHECK(s.tools_used == r.tools);
        CHECK(s.usable() == !r.tools.empty());
        CHECK(s.grams_per_tool == r.grams);
        CHECK(s.colours == r.colors);
    }
}

TEST_CASE("parse_gcode_footer_summary - outer wall speed by slicer", "[gcode][footer_summary]") {
    auto speed = [](const char* tail) {
        return parse_gcode_footer_summary(tail).outer_wall_speed_mm_s;
    };
    CHECK(speed("; outer_wall_speed = 200\n") == 200.0f);
    CHECK(speed("; external_perimeter_speed = 25\n") == 25.0f);
    CHECK(speed("; external_perimeter_speed = 50%\n; perimeter_speed = 60\n") == 30.0f);
    CHECK(speed("; perimeter_speed = 60\n; external_perimeter_speed = 50%\n") == 30.0f);
    CHECK_FALSE(speed("; external_perimeter_speed = 50%\n").has_value());
    CHECK_FALSE(speed("; outer_wall_speed = 0\n").has_value());
    CHECK_FALSE(speed("; layer_height = 0.2\n").has_value());

    // An Orca file keeps the setting about 8 KB from its end, inside the default window.
    const std::string path = "assets/test_gcodes/vaso_voronoi_V2_abajo.gcode";
    const auto tail = helix::gcode::read_file_tail(path, kGcodeTailWindowDefault);
    REQUIRE_FALSE(tail.empty());
    CHECK(parse_gcode_footer_summary(tail).outer_wall_speed_mm_s == 200.0f);
}

TEST_CASE("parse_gcode_footer_summary - whether the file sets pressure advance",
          "[gcode][footer_summary]") {
    // false puts a saved K on the print, so only a whole config block that says so gives it.
    const std::string off = "; enable_pressure_advance = 0,0\n";
    auto block = [](const std::string& body) {
        return "; CONFIG_BLOCK_START\n" + body + "; CONFIG_BLOCK_END\n";
    };
    const std::optional<bool> yes = true, no = false, unknown;
    const std::pair<std::string, std::optional<bool>> rows[] = {
        {block(off), no},
        {block(off + "; filament_start_gcode = SET_PRESSURE_ADVANCE SMOOTH_TIME=0.008\n"), no},
        {block("; enable_pressure_advance = 0,1\n"), yes},
        {block(off + "; machine_start_gcode = G28\\nSET_PRESSURE_ADVANCE ADVANCE=[pa] ;\n"), yes},
        {block(off + "; change_filament_gcode = M900 K0.02\n"), yes},
        {"SET_PRESSURE_ADVANCE ADVANCE=0.04; Override\n" + block(off), yes},
        {block("; layer_height = 0.2\n"), unknown},
        {off + "; CONFIG_BLOCK_END\n", unknown}, // the window starts inside the block
        {"; CONFIG_BLOCK_START\n" + off, unknown},
        {"; prusaslicer_config = begin\n; prusaslicer_config = end\n", unknown},
    };
    for (const auto& [tail, sets] : rows) {
        INFO(tail);
        CHECK(parse_gcode_footer_summary(tail).sets_pressure_advance == sets);
    }
}

using helix::gcode::classify_file_colors;
using helix::gcode::clean_color_hex;
using helix::gcode::parse_filament_color_palette;
using Palette = std::vector<std::string>;

TEST_CASE("parse_filament_color_palette - header line to tool colors", "[gcode][color_metadata]") {
    // An invalid or empty entry keeps its slot, so a tool number indexes the palette.
    struct Row {
        const char* line;
        Palette colors; ///< empty: rejected
    };
    const Row rows[] = {
        {"; extruder_colour = #FF0000", {"#FF0000"}},
        {";extruder_color=#00FF00", {"#00FF00"}},
        {"; filament_color = #ABCDEF", {"#ABCDEF"}},
        {"; EXTRUDER_COLOUR = #112233", {"#112233"}},
        {"; extruder_colour = #ED1C24;#00C1AE;#F4E2C1;#000000",
         {"#ED1C24", "#00C1AE", "#F4E2C1", "#000000"}},
        {"; extruder_colour = #FF0000;;#00FF00", {"#FF0000", "", "#00FF00"}},
        {"; extruder_colour = #FF0000,,#00FF00", {"#FF0000", "", "#00FF00"}},
        {"; extruder_colour = #FF0000;#XYZ;#00FF00", {"#FF0000", "", "#00FF00"}},
        {"; extruder_colour = #800080;#63A5BB,#000000;#FFFFFF",
         {"#800080", "#63A5BB", "#000000", "#FFFFFF"}},
        {"; extruder_colour = #FF0000\r\n", {"#FF0000"}},
        {"; extruder_colour = #FF0000 ; # not a color", {"#FF0000", ""}},
        {"; filament_colour = \"#FF0000\"", {"#FF0000"}},
        {";extruder_colour=#AA0000 ; #00BB00 ;#0000CC", {"#AA0000", "#00BB00", "#0000CC"}},
        {"; extruder_colour = #11223344", {"#11223344"}},
        {"; bed_colour = #FF0000", {}},
    };
    for (const auto& r : rows) {
        INFO(r.line);
        Palette palette{"#STALE"}; // cleared on every call
        CHECK(parse_filament_color_palette(r.line, palette) == !r.colors.empty());
        CHECK(palette == r.colors);
    }
}

TEST_CASE("classify_file_colors - what a file offers", "[gcode][color_metadata]") {
    // Streaming (an initial tool is passed) answers one way or the other: a 1-entry
    // palette collapses to a single color. Full load offers both, the palette first.
    struct Row {
        Palette colors;
        const char* filament_color;
        std::optional<int> initial_tool; ///< unset: full load
        Palette palette;
        const char* single;
    };
    const Row rows[] = {
        {{"#800080", "#63A5BB"}, "#800080", 0, {"#800080", "#63A5BB"}, ""},
        {{"#FF0000"}, "#FF0000", 0, {}, "#FF0000"},
        {{"#00FF00"}, "#800080", 0, {}, "#00FF00"}, // the initial tool's own entry wins
        {{}, "#800080", -1, {}, "#800080"},
        {{}, "", -1, {}, ""}, // neither: the renderer keeps its theme default
        {{"#800080", "#63A5BB"}, "#800080", std::nullopt, {"#800080", "#63A5BB"}, "#800080"},
        {{"#FF0000"}, "#FF0000", std::nullopt, {"#FF0000"}, "#FF0000"},
        {{}, "#", std::nullopt, {}, ""}, // must not become black via strtol
    };
    for (const auto& r : rows) {
        CAPTURE(r.colors, r.filament_color, r.initial_tool.value_or(-99));
        const auto d = r.initial_tool
                           ? classify_file_colors(r.colors, r.filament_color, *r.initial_tool)
                           : classify_file_colors(r.colors, r.filament_color);
        CHECK(d.palette == r.palette);
        CHECK(d.has_palette() == !r.palette.empty());
        CHECK(d.has_single_color() == !std::string(r.single).empty());
        if (d.has_single_color()) {
            CHECK(d.single_color == r.single);
        }
        if (r.initial_tool) {
            CHECK(d.initial_tool == *r.initial_tool);
        }
    }
}

TEST_CASE("clean_color_hex - standalone value validation", "[gcode][color_metadata]") {
    const std::pair<const char*, const char*> rows[] = {
        {"#FF0000", "#FF0000"},
        {"  #00FF00  ", "#00FF00"},
        {"\"#0000FF\"", "#0000FF"},
        {"#11223344", "#11223344"},
        {"", ""},
        {"FF0000", ""},
        {"#FF00", ""},
        {"#GGGGGG", ""},
        {"#800080,#63A5BB", ""}, // a list, not one token
    };
    for (const auto& [value, cleaned] : rows) {
        INFO(value);
        CHECK(clean_color_hex(value) == cleaned);
    }
}

using helix::classify_wait_line;
using helix::first_line_at_position;
using helix::kWaitLineWindow;
using helix::WaitKind;
using helix::WaitLine;

namespace {

/// The bytes around the waiting line in a Snapmaker U1 print file, and the
/// virtual_sdcard.file_position Klipper reports while that line runs: the
/// start of the line, since the position advances only once it returns.
const std::string kU1File = "G28\nM106 S0\n"
                            "TEMPERATURE_WAIT SENSOR=\"heater_generic dragonbreath\" MINIMUM=35 "
                            "; comment\n"
                            "G90\n";

/// What a reader at @p pos sees: the window at pos, classified.
WaitLine classify_window_at(const std::string& file, size_t pos, size_t window = kWaitLineWindow) {
    const std::string bytes = pos < file.size() ? file.substr(pos, window) : std::string();
    const auto line = first_line_at_position(bytes, window);
    return line ? classify_wait_line(*line) : WaitLine{};
}

} // namespace

TEST_CASE("the first line at the position ends at its newline, or at the file's end",
          "[wait_line]") {
    CHECK(first_line_at_position("M190 S100\nG28\n", 256) == "M190 S100");
    CHECK(first_line_at_position("M190 S100\r\nG28\n", 256) == "M190 S100\r");
    // Fewer bytes than asked: the file ended, so its last line is whole.
    CHECK(first_line_at_position("M109 S200", 256) == "M109 S200");
    // No bytes: the position is at or past the end.
    CHECK_FALSE(first_line_at_position("", 256));
    CHECK(classify_window_at(kU1File, kU1File.size()).kind == WaitKind::Other);
    // A blank line at the position is a line, and no wait.
    CHECK(first_line_at_position("\nM190 S100\n", 256) == "");
}

TEST_CASE("a line longer than the window is read only when its command is whole", "[wait_line]") {
    const std::string sensor = "SENSOR=\"heater_generic " + std::string(300, 'x') + "\"";
    const std::string long_line = "TEMPERATURE_WAIT " + sensor + " MINIMUM=35\nG90\n";
    // The window filled before the newline: the command may be cut short.
    CHECK_FALSE(first_line_at_position(long_line.substr(0, 256), 256));
    CHECK(classify_window_at(long_line, 0).kind == WaitKind::Other);
    // A comment started inside the window: everything before it is the command.
    const std::string commented = "M191 S60 ;" + std::string(400, 'c') + "\n";
    const WaitLine m191 = classify_window_at(commented, 0);
    CHECK(m191.kind == WaitKind::M191);
    CHECK(m191.target.value_or(0) == Catch::Approx(60));
}

TEST_CASE("a line is classified with its tool, target, sensor and bounds", "[wait_line]") {
    const std::optional<double> no = std::nullopt;
    const std::optional<int> active = std::nullopt;
    const struct {
        const char* line;
        WaitKind kind;
        std::optional<int> tool;
        std::optional<double> target;
        const char* sensor;
        std::optional<double> minimum, maximum;
    } rows[] = {
        {"M109 T1 S250", WaitKind::M109, 1, 250, "", no, no},
        {"M109 S200", WaitKind::M109, active, 200, "", no, no},
        // Klipper waits on S alone.
        {"M109 R215 T0", WaitKind::M109, 0, no, "", no, no},
        {"M190 S100", WaitKind::M190, active, 100, "", no, no},
        {"M190", WaitKind::M190, active, no, "", no, no},
        {"M191 S60", WaitKind::M191, active, 60, "", no, no},
        {"  \tm191 s45 ; chamber T3\r", WaitKind::M191, active, 45, "", no, no},
        {"TEMPERATURE_WAIT SENSOR=\"heater_generic DragonBreath\" MINIMUM=35",
         WaitKind::TemperatureWait, active, no, "heater_generic dragonbreath", 35, no},
        {"TEMPERATURE_WAIT SENSOR=chamber MAXIMUM=80", WaitKind::TemperatureWait, active, no,
         "chamber", no, 80},
        {"temperature_wait sensor=temperature_sensor minimum=30 maximum=50",
         WaitKind::TemperatureWait, active, no, "temperature_sensor", 30, 50},
        {"TEMPERATURE_WAIT SENSOR=extruder MINIMUM=200", WaitKind::TemperatureWait, 0, no,
         "extruder", 200, no},
        {"TEMPERATURE_WAIT SENSOR=\"extruder_stepper x\" MINIMUM=60", WaitKind::TemperatureWait,
         active, no, "extruder_stepper x", 60, no},
        {"", WaitKind::Other, active, no, "", no, no},
        {"PRINT_START BED=100 CHAMBER=60", WaitKind::Other, active, no, "", no, no},
        {"M1910 S5", WaitKind::Other, active, no, "", no, no},
        {"M104 S200", WaitKind::Other, active, no, "", no, no},
        {"TEMPERATURE_WAITX SENSOR=a MINIMUM=1", WaitKind::Other, active, no, "", no, no},
    };
    for (const auto& row : rows) {
        INFO("line=" << row.line);
        const WaitLine l = classify_wait_line(row.line);
        CHECK(l.kind == row.kind);
        CHECK(l.tool == row.tool);
        CHECK(l.target == row.target);
        CHECK(l.sensor == row.sensor);
        CHECK(l.minimum == row.minimum);
        CHECK(l.maximum == row.maximum);
    }
}

TEST_CASE("a heater target line names its heater and target, waiting or not",
          "[wait_line][plugin_fitcheck]") {
    using helix::heater_target_line;
    CHECK(heater_target_line("M104 S215").heater == "extruder");
    CHECK(heater_target_line("m109 s230 ; wait").target == std::optional<double>(230.0));
    CHECK(heater_target_line("M104 T1 S200").heater == "extruder1");
    CHECK(heater_target_line("M140 S60").heater == "heater_bed");
    CHECK(heater_target_line("M190 S65").target == std::optional<double>(65.0));
    const auto bed = heater_target_line("SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=70");
    CHECK(bed.heater == "heater_bed");
    CHECK(bed.target == std::optional<double>(70.0));
    const auto quoted = heater_target_line("SET_HEATER_TEMPERATURE HEATER=\"Extruder\" TARGET=240");
    CHECK(quoted.heater == "extruder");
    CHECK(quoted.target == std::optional<double>(240.0));
    CHECK_FALSE(heater_target_line("M104").target.has_value());
    CHECK(heater_target_line("G1 X10 S500").heater.empty());
    CHECK(heater_target_line("; M104 S999").heater.empty());
}
