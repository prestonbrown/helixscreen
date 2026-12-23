// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/gcode_classify.h"
#include "gcode_camera.h"
#include "gcode_parser.h"

#include <cmath>
#include <glm/glm.hpp>
#include <string>

#include "../catch_amalgamated.hpp"

// The busy guard's G-code classifier: default-allow.
//
// Discretionary commands (fan, temp, non-homing moves, LED) are held while the printer
// runs a blocking op so they do not queue and time out. Everything else is sent.

using namespace helix;

TEST_CASE("G-code classifier: what is held while busy, what moves, what the toast names",
          "[gcode][classify][move][noun][1129]") {
    struct Row {
        const char* script;
        bool held;
        bool moves;
        const char* noun; ///< nullptr: not held, so never named
    };
    const Row rows[] = {
        {"M106", true, false, "fan change"},
        {"m106", true, false, "fan change"},
        {"M106 S255", true, false, "fan change"},
        {"M107", true, false, "fan change"},
        {"set_fan_speed FAN=fan0 SPEED=1.0", true, false, "fan change"},
        {"M104 S200", true, false, "temperature change"},
        {"m140 s60", true, false, "temperature change"},
        {"M109 S200", true, false, "temperature change"},
        {"M190 S60", true, false, "temperature change"},
        {"M141 S50", true, false, "temperature change"},
        {"SET_HEATER_TEMPERATURE HEATER=extruder TARGET=200", true, false, "temperature change"},
        {"SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=chamber TARGET=40", true, false,
         "temperature change"},
        {"G0 X10", true, true, nullptr},
        {"g1 x10 y10 f3000", true, true, nullptr},
        // move_axis wraps a relative jog in G91 / G90; all three lines must be held.
        {"G91\nG0 X10 F3000\nG90", true, true, nullptr},
        {"G90", true, false, "change"},
        {"g91", true, false, "change"},
        {"set_led LED=my_led RED=1", true, false, "LED change"},
        {"SET_LED_EFFECT EFFECT=rainbow STOP=1", true, false, "LED change"},
        // SET_PIN also drives output_pin fans, so it is not named as an LED.
        {"SET_PIN PIN=case_light VALUE=1.0000", true, false, "change"},
        {"M220 S100", true, false, "speed change"},
        {"M221 S95", true, false, "flow change"},
        {"M117 Hello", true, false, "display message"},
        // Comments and blank lines; the first meaningful line names the toast.
        {"M106 S128 ; cool", true, false, "fan change"},
        {"M106 S255\n\n  \n; a note\nM104 S200", true, false, "fan change"},
        {"G91\nM106 S255", true, false, "fan change"},
        {"G1 X10\nM106 S128", true, true, nullptr},
        {"M106 S255\nG0 X10", true, true, nullptr},
        // Recovery, probe control, calibration and macros are always sent.
        {"G28", false, false, nullptr},
        {"g28", false, false, nullptr},
        {"M112", false, false, nullptr},
        {"EMERGENCY_STOP", false, false, nullptr},
        {"M84", false, false, nullptr},
        {"M18", false, false, nullptr},
        {"PAUSE", false, false, nullptr},
        {"RESUME", false, false, nullptr},
        {"CANCEL_PRINT", false, false, nullptr},
        {"FIRMWARE_RESTART", false, false, nullptr},
        {"RESTART", false, false, nullptr},
        {"TESTZ", false, false, nullptr},
        {"ACCEPT", false, false, nullptr},
        {"ABORT", false, false, nullptr},
        // z-offset calibration sends these mid-probe.
        {"SET_GCODE_OFFSET Z=0.100", false, false, nullptr},
        {"SET_GCODE_OFFSET Z_ADJUST=-0.010", false, false, nullptr},
        {"BED_MESH_CALIBRATE", false, false, nullptr},
        {"QUAD_GANTRY_LEVEL", false, false, nullptr},
        {"PROBE_ACCURACY", false, false, nullptr},
        {"MY_CUSTOM_MACRO", false, false, nullptr},
        {"START_PRINT", false, false, nullptr},
        // Whole tokens only.
        {"M1090", false, false, nullptr},
        {"M1060", false, false, nullptr},
        {"G10", false, false, nullptr},
        {"G100 X1", false, false, nullptr},
        {"M10", false, false, nullptr},
        {"M2200 S1", false, false, nullptr},
        {"M1170", false, false, nullptr},
        {"SET_FAN_SPEED_EXTRA FAN=x", false, false, nullptr},
        {"SET_LEDX R=1", false, false, nullptr},
        {"SET_PIN_EXTRA PIN=x", false, false, nullptr},
        {"", false, false, "change"},
        {"   \n  \t ", false, false, nullptr},
        {"; only a comment", false, false, nullptr},
        // One sent line lets the whole script through.
        {"M106 S255\nG28", false, false, nullptr},
        {"G28 ; home first\nM106 S255", false, false, nullptr},
        {"M104 S200\nTESTZ\nM106 S128", false, false, nullptr},
    };
    for (const auto& r : rows) {
        INFO("'" << r.script << "'");
        CHECK(is_discretionary_gcode(r.script) == r.held);
        CHECK(gcode_contains_move(r.script) == r.moves);
        if (r.noun) {
            CHECK(discretionary_gcode_noun(r.script) == std::string(r.noun));
        }
    }
}

using helix::gcode::arc_segment_count;
using helix::gcode::GCodeParser;
using helix::gcode::kArcChordTolerance2DMm;
using helix::gcode::kArcChordTolerance3DMm;

namespace {
constexpr double kPi = 3.14159265358979323846;

} // namespace

// The parser splits arcs at the tolerance it was made with, and says which.
TEST_CASE("a parser made for the 2D preview splits arcs at the 2D tolerance",
          "[gcode][parser][arc]") {
    auto parse_circle = [](GCodeParser parser) {
        parser.parse_line("G90");
        parser.parse_line("M82");
        parser.parse_line("G1 Z0.2");
        parser.parse_line("G1 X0 Y0 E1");
        parser.parse_line("G2 X0 Y0 I10 J0 E2"); // full circle, radius 10
        return parser.finalize();
    };
    const auto coarse = parse_circle(GCodeParser(kArcChordTolerance2DMm));
    const auto fine = parse_circle(GCodeParser());
    REQUIRE(coarse.layers.size() == 1);
    REQUIRE(fine.layers.size() == 1);
    CHECK(coarse.layers[0].segments.size() == 32);
    CHECK(fine.layers[0].segments.size() == 50);
    CHECK(coarse.arc_chord_tolerance_mm == kArcChordTolerance2DMm);
    CHECK(fine.arc_chord_tolerance_mm == kArcChordTolerance3DMm);
}

TEST_CASE("a G3 arc parses into arc_segment_count chords that end on its endpoint",
          "[gcode][parser][arc]") {
    // Quarter circle of radius 10 around (10,0): from (0,0) to (10,10).
    GCodeParser parser;
    parser.parse_line("G90");
    parser.parse_line("M82");
    parser.parse_line("G1 Z0.2");
    parser.parse_line("G1 X0 Y0 E1");
    parser.parse_line("G2 X10 Y10 I10 J0 E2");
    auto result = parser.finalize();
    REQUIRE(result.layers.size() == 1);
    const auto& segs = result.layers[0].segments;

    const int expected =
        arc_segment_count(10.0f, static_cast<float>(kPi / 2), kArcChordTolerance3DMm);
    REQUIRE(static_cast<int>(segs.size()) == expected);
    CHECK(segs.back().end.x == Catch::Approx(10.0f).margin(1e-4));
    CHECK(segs.back().end.y == Catch::Approx(10.0f).margin(1e-4));
    for (const auto& s : segs) {
        CHECK(s.is_extrusion);
        const float rs = std::hypot(s.end.x - 10.0f, s.end.y);
        CHECK(rs == Catch::Approx(10.0f).margin(1e-3));
    }
}

using namespace helix::gcode;
using Catch::Approx;

namespace {
// NDC -> pixel mapping with Y flipped, as the renderers use.
glm::vec2 to_screen(const GCodeCamera& cam, glm::vec3 p) {
    glm::vec4 clip = cam.get_view_projection_matrix() * glm::vec4(p, 1.0f);
    glm::vec3 ndc = glm::vec3(clip) / clip.w;
    return {(ndc.x + 1.0f) * 0.5f * cam.get_viewport_width(),
            (1.0f - ndc.y) * 0.5f * cam.get_viewport_height()};
}

GCodeCamera make_camera(float zoom) {
    GCodeCamera cam;
    cam.set_viewport_size(800, 480);
    cam.set_zoom_level(zoom);
    return cam;
}
} // namespace

TEST_CASE("GCodeCamera::pan_pixels moves content exactly with the finger", "[gcode][camera]") {
    for (float zoom : {1.4f, 6.0f}) {
        auto cam = make_camera(zoom);
        const glm::vec3 p{12.0f, -7.0f, 3.0f};
        const glm::vec2 before = to_screen(cam, p);
        cam.pan_pixels(37.0f, -21.0f);
        const glm::vec2 after = to_screen(cam, p);
        CHECK(after.x - before.x == Approx(37.0f).margin(0.5));
        CHECK(after.y - before.y == Approx(-21.0f).margin(0.5));
    }
}

TEST_CASE("GCodeCamera::zoom_at keeps the world point under the anchor fixed", "[gcode][camera]") {
    auto cam = make_camera(1.4f);
    const glm::vec3 p{20.0f, 15.0f, 0.0f};
    const glm::vec2 anchor = to_screen(cam, p);
    cam.zoom_at(1.5f, anchor.x, anchor.y);
    cam.zoom_at(1.3f, anchor.x, anchor.y);
    const glm::vec2 after = to_screen(cam, p);
    CHECK(after.x == Approx(anchor.x).margin(0.5));
    CHECK(after.y == Approx(anchor.y).margin(0.5));
    CHECK(cam.get_zoom_level() == Approx(1.4f * 1.5f * 1.3f));
}
