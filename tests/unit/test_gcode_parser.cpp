// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_parser.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
using Catch::Approx;

namespace {

/// extract_header_metadata() over a file holding @p content.
GCodeHeaderMetadata header_of(const std::string& content) {
    const std::string path = "/tmp/test_gcode_header_" + std::to_string(getpid()) + ".gcode";
    std::ofstream(path) << content;
    auto metadata = extract_header_metadata(path);
    std::remove(path.c_str());
    return metadata;
}

} // namespace

TEST_CASE("GCodeParser - Layer counting with LAYER_CHANGE markers", "[gcode][parser][layers]") {
    struct Row {
        const char* name;
        std::vector<const char*> lines;
        std::vector<float> heights;
    };
    const Row rows[] = {
        {"Z changes, no markers",
         {"G1 X0 Y0 Z0.2 E1", "G1 X10 Y10 E2", "G1 X0 Y0 Z0.4 E3", "G1 X20 Y20 E4"},
         {0.2f, 0.4f}},
        {"LAYER_CHANGE markers win over z-hops",
         {";LAYER_CHANGE", "G1 Z0.2", "G1 X10 Y10 E1", "G1 Z0.5", "G0 X30 Y30", "G1 Z0.2",
          "G1 X40 Y40 E3", ";LAYER_CHANGE", "G1 Z0.4", "G1 X10 Y10 E4", ";LAYER_CHANGE", "G1 Z0.6",
          "G1 X10 Y10 E5"},
         {0.2f, 0.4f, 0.6f}},
        {"LAYER:N markers",
         {";LAYER:0", "G1 Z0.2", "G1 X10 Y10 E1", ";LAYER:1", "G1 Z0.4", "G1 X20 Y20 E2"},
         {0.2f, 0.4f}},
        {"a layer total comment is not a marker",
         {"; total layer number = 100", ";LAYER_CHANGE", "G1 Z0.2 E1", ";LAYER_CHANGE",
          "G1 Z0.4 E2"},
         {0.2f, 0.4f}},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        GCodeParser parser;
        for (const char* line : r.lines) {
            parser.parse_line(line);
        }
        auto file = parser.finalize();

        REQUIRE(file.layers.size() == r.heights.size());
        for (size_t i = 0; i < r.heights.size(); ++i) {
            CHECK(file.layers[i].z_height == Approx(r.heights[i]));
        }
    }
}

TEST_CASE("GCodeParser - find_layer_at_z picks the closest layer", "[gcode][parser][layers]") {
    GCodeParser parser;
    parser.parse_line("G1 X0 Y0 Z0.2");
    parser.parse_line("G1 X0 Y0 Z0.4");
    parser.parse_line("G1 X0 Y0 Z0.6");
    auto file = parser.finalize();

    CHECK(file.find_layer_at_z(0.2f) == 0);
    CHECK(file.find_layer_at_z(0.4f) == 1);
    CHECK(file.find_layer_at_z(0.6f) == 2);
    CHECK(file.find_layer_at_z(0.3f) == 0);
}

TEST_CASE("GCodeParser - Coordinate extraction", "[gcode][parser]") {
    // A leading '+' is accepted as Klipper's float() does; a bare or doubled sign is
    // treated as no X at all.
    struct Row {
        const char* line;
        float x, y;
    };
    const Row rows[] = {
        {"G1 X10.5 Y-20.3 Z0.2", 10.5f, -20.3f},
        {"G1 X+10.5 Y20", 10.5f, 20.0f},
        {"G1 X+ Y1", 0.0f, 1.0f},
        {"G1 X++1 Y2", 0.0f, 2.0f},
        {"G1 X+-1 Y3", 0.0f, 3.0f},
    };
    for (const auto& r : rows) {
        INFO(r.line);
        GCodeParser parser;
        parser.parse_line(r.line);
        auto file = parser.finalize();

        REQUIRE(file.total_segments == 1);
        const auto& seg = file.layers[0].segments[0];
        CHECK(seg.start.x == Approx(0.0f));
        CHECK(seg.start.y == Approx(0.0f));
        CHECK(seg.end.x == Approx(r.x));
        CHECK(seg.end.y == Approx(r.y));
    }
}

TEST_CASE("parse_exclude_object_define reads DEFINE lines", "[gcode][parser][pre_start_exclude]") {
    struct Row {
        const char* line;
        const char* name; ///< nullptr: not a DEFINE line
        glm::vec2 center;
        size_t points;
        float first_y;
    };
    const std::string huge = "EXCLUDE_OBJECT_DEFINE NAME=huge CENTER=50,75 POLYGON=[[45,70],[" +
                             std::string(80, '9') + ",70],[55,80],[45,80]]";
    const Row rows[] = {
        {"EXCLUDE_OBJECT_DEFINE NAME=Cube_id_1_copy_0 CENTER=-36.362,6.5 "
         "POLYGON=[[-40,2],[-32,2],[-32,11],[-40,11]]",
         "Cube_id_1_copy_0",
         {-36.362f, 6.5f},
         4,
         2.0f},
        {"EXCLUDE_OBJECT_DEFINE NAME=plus CENTER=+50,75 POLYGON=[[+45,70],[55,+80]]",
         "plus",
         {50.0f, 75.0f},
         2,
         70.0f},
        // A coordinate too large for float ends the polygon instead of storing inf.
        {huge.c_str(), "huge", {50.0f, 75.0f}, 1, 70.0f},
        {"EXCLUDE_OBJECT_DEFINE NAME=\"Part 1\" CENTER=5,6", "Part 1", {5.0f, 6.0f}, 0, 0},
        {"EXCLUDE_OBJECT_DEFINE NAME='Part 2' CENTER=7,8", "Part 2", {7.0f, 8.0f}, 0, 0},
        {"EXCLUDE_OBJECT_START NAME=Cube", nullptr, {}, 0, 0},
        {"EXCLUDE_OBJECT_DEFINE CENTER=1,2", nullptr, {}, 0, 0},
        {"G1 X10 Y10", nullptr, {}, 0, 0},
    };
    for (const auto& r : rows) {
        INFO(r.line);
        const auto obj = helix::gcode::parse_exclude_object_define(r.line);
        REQUIRE(obj.has_value() == (r.name != nullptr));
        if (!obj) {
            continue;
        }
        CHECK(obj->name == r.name);
        CHECK(obj->center.x == Approx(r.center.x));
        CHECK(obj->center.y == Approx(r.center.y));
        REQUIRE(obj->polygon.size() == r.points);
        if (r.points > 0) {
            CHECK(obj->polygon[0].y == Approx(r.first_y));
        }
    }
}

TEST_CASE("GCodeParser tags the moves between START and END with their object",
          "[gcode][parser][pre_start_exclude]") {
    GCodeParser parser;
    parser.parse_line("EXCLUDE_OBJECT_DEFINE NAME='Part 1' CENTER=10,10");
    parser.parse_line("EXCLUDE_OBJECT_START NAME='Part 1'");
    parser.parse_line("G1 X10 Y10 Z0.2 E1");
    parser.parse_line("G1 X20 Y10 E2");
    parser.parse_line("EXCLUDE_OBJECT_END NAME='Part 1'");
    parser.parse_line("G1 X30 Y30 E3");
    auto file = parser.finalize();

    REQUIRE(file.objects.count("Part 1") == 1);
    REQUIRE(file.total_segments == 3);
    CHECK(file.get_object_name(file.layers[0].segments[0].object_name_index) == "Part 1");
    CHECK(file.get_object_name(file.layers[0].segments[1].object_name_index) == "Part 1");
    CHECK(file.layers[0].segments[2].object_name_index < 0);
}

TEST_CASE("GCodeParser - Positioning modes", "[gcode][parser]") {
    struct Row {
        const char* mode;
        float end;
    };
    for (const Row& r : {Row{"G90", 5.0f}, Row{"G91", 15.0f}}) {
        INFO(r.mode);
        GCodeParser parser;
        parser.parse_line(r.mode);
        parser.parse_line("G1 X10 Y10 Z0.2");
        parser.parse_line("G1 X5 Y5");
        auto file = parser.finalize();

        CHECK(file.layers[0].segments[1].end.x == Approx(r.end));
        CHECK(file.layers[0].segments[1].end.y == Approx(r.end));
    }
}

TEST_CASE("GCodeParser - Move type differentiation", "[gcode][parser]") {
    // A move extrudes when E advances; G0, G1 without E and a retracting G1 travel.
    struct Row {
        const char* what;
        std::vector<const char*> lines;
        std::vector<bool> extrudes; ///< one per segment, in order
    };
    const Row rows[] = {
        {"G0 moves travel", {"G0 X10 Y10 Z0.2", "G0 X20 Y20"}, {false, false}},
        {"G1 without E travels", {"G1 X10 Y10 Z0.2", "G1 X20 Y20"}, {false, false}},
        {"G1 with E extrudes", {"G1 X10 Y10 Z0.2 E0.5", "G1 X20 Y20 E1.0"}, {true, true}},
        {"a G1 whose E falls retracts",
         {"M82", "G1 X10 Y10 Z0.2 E1.0", "G1 X15 Y15 E0.5", "G1 X20 Y20"},
         {true, false, false}},
        {"mixed G0 and G1",
         {"G1 X10 Y10 Z0.2 E1.0", "G0 X20 Y20", "G1 X30 Y30 E2.0", "G0 X0 Y0"},
         {true, false, true, false}},
    };
    for (const auto& r : rows) {
        DYNAMIC_SECTION(r.what) {
            GCodeParser parser;
            for (const char* line : r.lines) {
                parser.parse_line(line);
            }
            auto file = parser.finalize();

            const auto n = static_cast<long>(r.extrudes.size());
            const auto extruding = std::count(r.extrudes.begin(), r.extrudes.end(), true);
            REQUIRE(file.total_segments == static_cast<size_t>(n));
            CHECK(file.layers[0].segment_count_extrusion == static_cast<size_t>(extruding));
            CHECK(file.layers[0].segment_count_travel == static_cast<size_t>(n - extruding));
            for (size_t i = 0; i < r.extrudes.size(); ++i) {
                INFO("segment " << i);
                CHECK(file.layers[0].segments[i].is_extrusion == r.extrudes[i]);
            }
        }
    }
}

TEST_CASE("GCodeParser - Extrusion amount tracking", "[gcode][parser]") {
    // M82 reports the delta from the last absolute E; M83 takes E as the delta.
    struct Row {
        const char* what;
        std::vector<const char*> lines;
        std::vector<float> amounts;
    };
    const Row rows[] = {
        {"absolute (M82)", {"M82", "G1 X10 Y10 Z0.2 E1.0", "G1 X20 Y20 E3.0"}, {1.0f, 2.0f}},
        {"relative (M83)", {"M83", "G1 X10 Y10 Z0.2 E1.5", "G1 X20 Y20 E2.0"}, {1.5f, 2.0f}},
        {"a retraction is negative",
         {"M82", "G1 X10 Y10 Z0.2 E5.0", "G1 X15 Y15 E3.0"},
         {5.0f, -2.0f}},
    };
    for (const auto& r : rows) {
        DYNAMIC_SECTION(r.what) {
            GCodeParser parser;
            for (const char* line : r.lines) {
                parser.parse_line(line);
            }
            auto file = parser.finalize();
            REQUIRE(file.layers[0].segments.size() >= r.amounts.size());
            for (size_t i = 0; i < r.amounts.size(); ++i) {
                INFO("segment " << i);
                CHECK(file.layers[0].segments[i].extrusion_amount == Approx(r.amounts[i]));
            }
        }
    }
}

// Metadata Extraction Tests

TEST_CASE("extract_header_metadata reads each slicer's fields", "[gcode][metadata]") {
    // OrcaSlicer and PrusaSlicer put time and filament use in the footer, Cura in the header.
    struct Row {
        const char* content;
        const char* GCodeHeaderMetadata::*field;
        const char* text;
    };
    struct Num {
        const char* content;
        double GCodeHeaderMetadata::*field;
        double value;
    };
    const std::pair<const char*, const char*> types[] = {
        {"; filament_type = PLA\n", "PLA"},
        {"; filament_type = PETG;PLA;ABS\n", "PETG;PLA;ABS"}, // kept whole; consumers split
        {"; total layer number: 100\n", ""},
    };
    for (const auto& [header, expected] : types) {
        INFO(header);
        CHECK(header_of(std::string(header) + "G1 X10 Y10 Z0.2\n").filament_type == expected);
    }

    const Num numbers[] = {
        {"; estimated printing time (normal mode) = 36m 25s\n",
         &GCodeHeaderMetadata::estimated_time_seconds, 2185.0},
        {"; estimated printing time (normal mode) = 2h 30m 15s\n",
         &GCodeHeaderMetadata::estimated_time_seconds, 9015.0},
        {"; estimated printing time (normal mode) = 1d 2h 3m 4s\n",
         &GCodeHeaderMetadata::estimated_time_seconds, 93784.0},
        {";TIME:7036\n", &GCodeHeaderMetadata::estimated_time_seconds, 7036.0},
        {"; total filament used [g] = 25.73\n", &GCodeHeaderMetadata::filament_used_g, 25.73},
        {"; filament used [mm] = 8532.5\n", &GCodeHeaderMetadata::filament_used_mm, 8532.5},
        {";Filament used: 1.20047m\n", &GCodeHeaderMetadata::filament_used_mm, 1200.47},
        // Grams estimated as PLA (1.24 g/cm^3) through a 1.75mm cross-section.
        {";Filament used: 1.20047m\n", &GCodeHeaderMetadata::filament_used_g, 3.5805},
        {";Filament used: 2.5\n", &GCodeHeaderMetadata::filament_used_mm, 2500.0},
        {";Filament used: m\n", &GCodeHeaderMetadata::filament_used_mm, 0.0},
        {"; layer_height = 0.24\n", &GCodeHeaderMetadata::layer_height, 0.24},
        {";layer_height = 0.16\n", &GCodeHeaderMetadata::layer_height, 0.16},
        {";Layer height: 0.12\n", &GCodeHeaderMetadata::layer_height, 0.12},
        {"; first_layer_height = 0.300\n", &GCodeHeaderMetadata::first_layer_height, 0.300},
        {"; max_z_height: 52.62\n", &GCodeHeaderMetadata::object_height, 52.62},
    };
    for (const auto& r : numbers) {
        INFO(r.content);
        const auto meta = header_of(std::string(r.content) + "G1 X10 Y10 Z0.2\n");
        CHECK(meta.*r.field == Approx(r.value).margin(0.0005));
    }

    const auto cura = header_of(";Generated with Cura_SteamEngine 5.6.0\nG1 X10\n");
    CHECK(cura.slicer == "Cura_SteamEngine 5.6.0");

    // An empty color slot keeps later tools on their own index; ':' separates like '='.
    const auto slots =
        extract_header_metadata_from_content("; extruder_colour = #FF0000;;#0000FF\nG1 X10\n");
    CHECK(slots.tool_colors == std::vector<std::string>{"#FF0000", "", "#0000FF"});
    const auto colon =
        extract_header_metadata_from_content("; filament_colour: #FF0000;#00FF00\nG1 X10\n");
    CHECK(colon.tool_colors == std::vector<std::string>{"#FF0000", "#00FF00"});

    // Footer fields are found past a header scan that stopped at the first moves.
    std::string big = "; generated by: TestSlicer 1.0\n; total layer number: 50\n";
    for (int i = 0; i < 1000; i++) {
        big += "G1 X" + std::to_string(i % 100) + " Y1 E" + std::to_string(i) + "\n";
    }
    big += "; estimated printing time (normal mode) = 1h 5m 30s\n";
    big += "; total filament used [g] = 15.5\n";
    const auto meta = header_of(big);
    CHECK(meta.estimated_time_seconds == Approx(3930.0));
    CHECK(meta.filament_used_g == Approx(15.5));
    CHECK(meta.slicer == "TestSlicer 1.0");
    CHECK(meta.layer_count == 50);
}

TEST_CASE("extract_header_metadata - real slicer files", "[gcode][metadata][integration]") {
    struct Row {
        const char* path;
        const char* filament_type; ///< nullptr: not checked
        int layers;                ///< 0: not checked
        double seconds;            ///< 0: any positive time
        double layer_height;
        double object_height;
    };
    const Row rows[] = {
        {"assets/test_gcodes/3DBenchy.gcode", "PLA", 240, 2185.0, 0.2, 48.00},
        {"assets/test_gcodes/exclude_object_test.gcode", nullptr, 218, 0.0, 0.24, 52.62},
        {"assets/test_gcodes/Benchbin_MK4_MMU3.gcode", "PLA;PLA;PLA;PLA", 0, 0.0, 0.0, 0.0},
    };
    for (const auto& r : rows) {
        INFO(r.path);
        if (!std::ifstream(r.path).good()) {
            SKIP("Test G-code file not found: " << r.path);
        }
        const auto meta = extract_header_metadata(r.path);
        if (r.filament_type) {
            CHECK(meta.filament_type == r.filament_type);
        }
        if (r.layers > 0) {
            CHECK(meta.layer_count == r.layers);
            CHECK(meta.slicer.find("OrcaSlicer") != std::string::npos);
            CHECK(meta.estimated_time_seconds > 0);
            CHECK(meta.filament_used_mm + meta.filament_used_g > 0);
            CHECK(meta.layer_height == Approx(r.layer_height));
            CHECK(meta.object_height == Approx(r.object_height));
        }
        if (r.seconds > 0) {
            CHECK(meta.estimated_time_seconds == Approx(r.seconds));
        }
    }
}

// Filament Type Detection Tests

// Layer Counting Tests

// Thumbnail Extraction from Content Tests

TEST_CASE("get_best_thumbnail_from_content - Basic extraction", "[gcode][thumbnail]") {
    SECTION("Extract thumbnail from minimal valid gcode content") {
        // Create minimal gcode with a tiny base64-encoded PNG
        // This is a minimal 1x1 PNG (smallest valid PNG)
        // PNG magic: 89 50 4E 47 0D 0A 1A 0A, followed by minimal chunks
        std::string minimal_png_base64 =
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAA"
            "BJRU5ErkJggg==";

        std::stringstream gcode;
        gcode << "; generated by OrcaSlicer 2.3.1\n";
        gcode << "; thumbnail begin 1x1 " << minimal_png_base64.size() << "\n";
        // Split base64 into lines (like real gcode)
        gcode << "; " << minimal_png_base64 << "\n";
        gcode << "; thumbnail end\n";
        gcode << "G28 ; home\n";

        auto thumb = get_best_thumbnail_from_content(gcode.str());

        REQUIRE(thumb.width == 1);
        REQUIRE(thumb.height == 1);

        // Verify PNG magic bytes
        REQUIRE(thumb.png_data.size() >= 8);
        REQUIRE(thumb.png_data[0] == 0x89);
        REQUIRE(thumb.png_data[1] == 'P');
        REQUIRE(thumb.png_data[2] == 'N');
        REQUIRE(thumb.png_data[3] == 'G');
    }

    SECTION("Returns empty for gcode without thumbnails") {
        std::string gcode = "; generated by TestSlicer\n"
                            "G28 ; home\n"
                            "G1 X10 Y10 Z0.2\n"
                            "G1 X20 Y20 E1.0\n";

        REQUIRE(get_best_thumbnail_from_content(gcode).png_data.empty());
    }

    SECTION("Returns empty for empty content") {
        REQUIRE(get_best_thumbnail_from_content("").png_data.empty());
    }

    SECTION("Truncated thumbnail block emits nothing") {
        std::string gcode = "; generated by TestSlicer\n"
                            "; thumbnail begin 48x48 100\n"
                            "; iVBORw0KGgoAAAANSUhEU\n"
                            // Missing "thumbnail end" - the block never closes
                            "G28 ; home\n";

        // A block counts only once "thumbnail end" / "png end" closes it; real
        // gcode ends the header scan with the block still open. A truncated
        // block must NOT yield a half-decoded PNG that image decoding chokes on.
        REQUIRE(get_best_thumbnail_from_content(gcode).png_data.empty());
    }
}

TEST_CASE("get_best_thumbnail_from_content - an unusable JPEG yields to the PNG",
          "[gcode][thumbnail]") {
    const std::string png_block = "; thumbnail begin 1x1 96\n"
                                  "; "
                                  "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+"
                                  "M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==\n"
                                  "; thumbnail end\n";

    SECTION("a JPEG wider than the 4096px decode limit") {
        const std::string gcode =
            png_block +
            "; thumbnail_JPG begin 5000x8 1040\n"
            "; /9j/4AAQSkZJRgABAQAAAQABAAD/2wBDABALDA4MChAODQ4SERATGCgaGBYWGDEjJR0oOjM9PDkz\n"
            "; ODdASFxOQERXRTc4UG1RV19iZ2hnPk1xeXBkeFxlZ2P/2wBDARESEhgVGC8aGi9jQjhCY2NjY2Nj\n"
            "; Y2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2P/wAARCAAIE4gDASIA\n"
            "; AhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQA\n"
            "; AAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3\n"
            "; ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWm\n"
            "; p6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEA\n"
            "; AwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSEx\n"
            "; BhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElK\n"
            "; U1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3\n"
            "; uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwDHooor\n"
            "; kPLCiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooo\n"
            "; oAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiig\n"
            "; AooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigD//Z\n"
            "; thumbnail_JPG end\n"
            "G28\n";
        auto thumb = get_best_thumbnail_from_content(gcode);
        CHECK(thumb.width == 1);
        CHECK(thumb.height == 1);
        REQUIRE(thumb.png_data.size() >= 8);
        CHECK(thumb.png_data[0] == 0x89);
    }

    SECTION("a 600px-wide JPEG converts and wins on size") {
        const std::string gcode =
            png_block +
            "; thumbnail_JPG begin 600x8 1040\n"
            "; /9j/4AAQSkZJRgABAQAAAQABAAD/2wBDABALDA4MChAODQ4SERATGCgaGBYWGDEjJR0oOjM9PDkz\n"
            "; ODdASFxOQERXRTc4UG1RV19iZ2hnPk1xeXBkeFxlZ2P/2wBDARESEhgVGC8aGi9jQjhCY2NjY2Nj\n"
            "; Y2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2NjY2P/wAARCAAIAlgDASIA\n"
            "; AhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQA\n"
            "; AAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3\n"
            "; ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWm\n"
            "; p6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEA\n"
            "; AwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSEx\n"
            "; BhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElK\n"
            "; U1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3\n"
            "; uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwDHooor\n"
            "; kPLCiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooo\n"
            "; oAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiig\n"
            "; AooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigD//Z\n"
            "; thumbnail_JPG end\n"
            "G28\n";
        auto thumb = get_best_thumbnail_from_content(gcode);
        CHECK(thumb.width == 600);
        CHECK(thumb.height == 8);
        REQUIRE(thumb.png_data.size() >= 8);
        CHECK(thumb.png_data[0] == 0x89);
    }

    SECTION("a JPEG that does not decode") {
        const std::string gcode =
            png_block +
            "; thumbnail_JPG begin 300x300 96\n"
            "; /9j/4G5vdCBhIGpwZWcgYXQgYWxsbm90IGEganBlZyBhdCBhbGxub3QgYSBqcGVnIGF0IGFsbG5v\n"
            "; dCBhIGpwZWcgYXQgYWxs\n"
            "; thumbnail_JPG end\n"
            "G28\n";
        auto thumb = get_best_thumbnail_from_content(gcode);
        CHECK(thumb.width == 1);
        REQUIRE(thumb.png_data.size() >= 8);
        CHECK(thumb.png_data[0] == 0x89);
    }
}

TEST_CASE("get_best_thumbnail_from_content - thumbnail after setup commands",
          "[gcode][thumbnail]") {
    const std::string png =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAA"
        "BJRU5ErkJggg==";
    const std::string block = "; thumbnail begin 1x1 " + std::to_string(png.size()) + "\n; " + png +
                              "\n; thumbnail end\n";

    SECTION("M73 / temperature / mode commands before the block do not hide it") {
        std::string gcode =
            "; generated by Cura\nM73 P0 R42\nM82\nM140 S60\nM104 S200\nG21\n" + block + "G28\n";
        auto thumb = get_best_thumbnail_from_content(gcode);
        REQUIRE(thumb.width == 1);
        REQUIRE_FALSE(thumb.png_data.empty());
    }

    SECTION("a block after the first extrusion move is outside the header") {
        std::string gcode = "; generated by Cura\nG28\nG1 X10 Y10 E1\n" + block;
        REQUIRE(get_best_thumbnail_from_content(gcode).png_data.empty());
    }
}

TEST_CASE("GCodeParser and the tools-used scan count a T with parameters or in lower case",
          "[gcode][parser][1848]") {
    // Same rule as tool_index_for_line(), so the full parse and the streaming
    // index agree on the tool set: what Klipper runs as Tn.
    const std::string content = "T0 PURGE_LENGTH=121.399 NEW_EXTRUDER_TEMP=222\n"
                                "T1 X5\nt2\nT3X1\nN10 T4\nT5.5\nG1 X10 Y10 E1\n"
                                "T6 PURGE_LENGTH=0 ; change";
    const std::set<int> tools{0, 1, 2, 3, 4, 6};
    CHECK(scan_tools_used_from_content(content) == tools);

    GCodeParser parser;
    std::istringstream in(content);
    std::string line;
    while (std::getline(in, line)) {
        parser.parse_line(line);
    }
    CHECK(parser.finalize().tools_used_indices == tools);
}

TEST_CASE("tool_index_for_line - a tool change may carry Klipper macro parameters",
          "[gcode][parser][1848]") {
    // AFC's Orca Change Filament G-code: the T macro takes KEY=VALUE words.
    CHECK(tool_index_for_line("T3") == 3);
    CHECK(tool_index_for_line("T0 PURGE_LENGTH=121.4 NEW_EXTRUDER_TEMP=222") == 0);
    CHECK(tool_index_for_line("T3 PURGE_LENGTH=0 ; change") == 3);
    CHECK(tool_index_for_line("  T12\tpurge_length=5\r") == 12);

    // Klipper runs Tn whatever parameters follow, in either case.
    CHECK(tool_index_for_line("T0 X1") == 0);
    CHECK(tool_index_for_line("T0 PURGE_LENGTH=1 X1") == 0);
    CHECK(tool_index_for_line("t1") == 1);
    CHECK(tool_index_for_line("t0 PURGE_LENGTH=1") == 0);

    // Klipper splits the line at letters and skips a line number.
    CHECK(tool_index_for_line("T0X1") == 0);
    CHECK(tool_index_for_line("N10 T1") == 1);

    // A number that does not end at a letter or blank is another command; a
    // comment is not a command.
    CHECK(tool_index_for_line("T0.5") == -1);
    CHECK(tool_index_for_line("TURN_OFF_HEATERS") == -1);
    CHECK(tool_index_for_line("; T0 PURGE_LENGTH=1") == -1);

    // The digit span covers the tool number alone.
    std::pair<size_t, size_t> digits;
    const std::string line = "  T10 PURGE_LENGTH=121.399 NEW_EXTRUDER_TEMP=222";
    REQUIRE(tool_index_for_line(line, &digits) == 10);
    CHECK(digits == std::pair<size_t, size_t>{3, 5});
}

TEST_CASE("get_best_thumbnail - real file picks the largest block", "[gcode][thumbnail]") {
    // 3DBenchy embeds a 48x48 and a 300x300 thumbnail, in that order
    const std::string test_file = "assets/test_gcodes/3DBenchy.gcode";
    if (!std::ifstream(test_file).good()) {
        SKIP("Test G-code file not found: " << test_file);
    }
    auto thumb = get_best_thumbnail(test_file);
    REQUIRE(thumb.width == 300);
    REQUIRE(thumb.height == 300);
    REQUIRE(thumb.png_data.size() > 1000);
    REQUIRE(thumb.png_data[0] == 0x89);
    REQUIRE(thumb.png_data[1] == 'P');
}

TEST_CASE("get_cached_thumbnail - a cache entry that is not a PNG is regenerated",
          "[gcode][thumbnail]") {
    const std::string test_file = "assets/test_gcodes/3DBenchy.gcode";
    if (!std::ifstream(test_file).good()) {
        SKIP("Test G-code file not found: " << test_file);
    }
    char dir_tmpl[] = "/tmp/helix_thumb_cache_XXXXXX";
    REQUIRE(mkdtemp(dir_tmpl) != nullptr);
    const std::string cache_dir = dir_tmpl;
    const std::string cache_file = cache_dir + "/3DBenchy.png";

    // JPEG bytes under a .png name, newer than the G-code.
    {
        std::ofstream out(cache_file, std::ios::binary);
        out << "\xff\xd8\xff\xe0\x00\x10JFIF-not-a-png";
    }

    REQUIRE(get_cached_thumbnail(test_file, cache_dir) == cache_file);

    std::ifstream in(cache_file, std::ios::binary);
    char head[4] = {};
    in.read(head, 4);
    CHECK(std::memcmp(head, "\x89PNG", 4) == 0);

    std::remove(cache_file.c_str());
    rmdir(cache_dir.c_str());
}

TEST_CASE("GCodeParser - Real 3DBenchy layer count", "[gcode][parser][layers][integration]") {
    // Integration test with real test file
    std::string test_file = "assets/test_gcodes/3DBenchy.gcode";

    std::ifstream check(test_file);
    if (!check.good()) {
        SKIP("Test G-code file not found: " << test_file);
    }
    check.close();

    // Parse the entire file line by line
    GCodeParser parser;
    std::ifstream file_stream(test_file);
    std::string line;
    while (std::getline(file_stream, line)) {
        parser.parse_line(line);
    }
    auto file = parser.finalize();

    SECTION("Layer count matches slicer metadata") {
        // 3DBenchy has 240 LAYER_CHANGE markers (confirmed via grep)
        // The parser should count 240 layers, not 2912
        INFO("Actual layer count: " << file.layers.size());
        INFO("Expected: ~240 (from slicer metadata, not 2912 from Z movements)");

        // Allow some tolerance for first layer/intro differences
        REQUIRE(file.layers.size() >= 230);
        REQUIRE(file.layers.size() <= 250);
    }
}

// Extrusion width metadata parsing

namespace {
std::vector<float> extrusion_widths(const ParsedGCodeFile& file) {
    std::vector<float> widths;
    for (const auto& layer : file.layers) {
        for (const auto& seg : layer.segments) {
            if (seg.is_extrusion) {
                widths.push_back(seg.width);
            }
        }
    }
    return widths;
}
} // namespace

// Moves from an OrcaSlicer file: its first-layer bottom surface declares a
// 0.506 mm bead whose E works out to about 0.44 mm by volume, and the lines
// sit 0.463 mm apart, so the volume width leaves the plate showing between them.
TEST_CASE("GCodeParser - a move takes the width its ;WIDTH: comment declares",
          "[gcode][parser][width]") {
    GCodeParser parser;
    parser.parse_line("; layer_height = 0.2");
    parser.parse_line("M83");
    parser.parse_line("G1 Z.2 F21000");
    parser.parse_line("G1 X38.168 Y58.209 F30000");
    parser.parse_line(";TYPE:Bottom surface");
    parser.parse_line(";WIDTH:0.505937");
    parser.parse_line("G1 X39.348 Y59.389 E.05478");
    parser.parse_line(";LAYER_CHANGE");
    parser.parse_line("G1 Z.4 F21000");
    parser.parse_line(";TYPE:Top surface");
    parser.parse_line(";WIDTH:0.400484");
    parser.parse_line("G1 X38.168 Y58.209 E.05478");
    auto widths = extrusion_widths(parser.finalize());

    REQUIRE(widths.size() == 2);
    CHECK(widths[0] == Approx(0.505937f));
    CHECK(widths[1] == Approx(0.400484f));
}

TEST_CASE("GCodeParser - a move with no declared width takes its width from E",
          "[gcode][parser][width]") {
    GCodeParser parser;
    parser.parse_line("; layer_height = 0.2");
    parser.parse_line("M83");
    parser.parse_line("G1 X38.168 Y58.209 Z.2 F30000");
    parser.parse_line("G1 X39.348 Y59.389 E.05478");
    auto widths = extrusion_widths(parser.finalize());

    REQUIRE(widths.size() == 1);
    CHECK(widths[0] == Approx(0.437f).margin(0.005f));
}

TEST_CASE("GCodeParser - a reset parser carries nothing over from the last file",
          "[gcode][parser]") {
    GCodeParser parser;
    parser.parse_line("; layer_height = 0.2");
    parser.parse_line("M83");
    parser.parse_line("G1 X38.168 Y58.209 Z.2 F30000");
    parser.parse_line(";WIDTH:0.9");
    parser.parse_line("G1 X39.348 Y59.389 E.05478");
    parser.parse_line("; WIPE_TOWER_START");
    parser.parse_line("G1 X20 Y20 E2");
    parser.parse_line("; WIPE_TOWER_END");
    parser.parse_line(";TYPE:Wipe tower");
    parser.parse_line("G1 X300 Y300 E0.3");
    auto first = parser.finalize();
    REQUIRE(extrusion_widths(first).front() == Approx(0.9f));
    REQUIRE(first.drawable_segments < first.total_segments);

    parser.reset();

    // A shorter file: the object takes name index 0, so the wipe tower must be
    // interned afresh.
    parser.parse_line("; layer_height = 0.2");
    parser.parse_line("M83");
    // The feature type outlives reset(), so the file names its own.
    parser.parse_line(";TYPE:Outer wall");
    parser.parse_line("G1 X38.168 Y58.209 Z.2 F30000");
    parser.parse_line("EXCLUDE_OBJECT_START NAME=part1");
    parser.parse_line("G1 X39.348 Y59.389 E.05478");
    parser.parse_line("EXCLUDE_OBJECT_END NAME=part1");
    parser.parse_line("; WIPE_TOWER_START");
    parser.parse_line("G1 X30 Y30 E2");
    parser.parse_line("; WIPE_TOWER_END");
    auto second = parser.finalize();

    const auto widths = extrusion_widths(second);
    REQUIRE(widths.size() == 2);
    CHECK(widths[0] == Approx(0.437f).margin(0.005f));
    const auto& segs = second.layers.at(0).segments;
    CHECK(second.get_object_name(segs.at(1).object_name_index) == "part1");
    CHECK(second.get_object_name(segs.back().object_name_index) == "__WIPE_TOWER__");
    CHECK(second.drawable_segments == second.total_segments);
}

TEST_CASE("GCodeParser - Extrusion width metadata parsing", "[gcode][parser][metadata][width]") {
    // Percentages and widths over 3 mm are not mm values and leave the width alone.
    struct Row {
        std::vector<const char*> lines;
        float general, perimeter, infill, first_layer;
    };
    const Row rows[] = {
        {{"; perimeters extrusion width = 0.45mm", "; infill extrusion width = 0.50mm",
          "; first layer extrusion width = 0.42mm"},
         0.0f,
         0.45f,
         0.50f,
         0.42f},
        {{"; perimeters extrusion width = 0.40"}, 0.0f, 0.40f, 0.0f, 0.0f},
        {{"; line_width = 0.4"}, 0.4f, 0.0f, 0.0f, 0.0f},
        {{"; perimeters extrusion width = 0.40mm", "; line_width = 100%",
          "; inner_wall_line_width = 100%", "; sparse_infill_line_width = 112.5%",
          "; initial_layer_line_width = 100%", "; outer_wall_line_width = 100%"},
         0.0f,
         0.40f,
         0.0f,
         0.0f},
        {{"; line_width = 100%"}, 0.0f, 0.0f, 0.0f, 0.0f},
        {{"; line_width = 5.0"}, 0.0f, 0.0f, 0.0f, 0.0f},
    };
    for (const auto& r : rows) {
        INFO(r.lines.back());
        GCodeParser parser;
        for (const char* line : r.lines) {
            parser.parse_line(line);
        }
        parser.parse_line("G1 X10 Y10 Z0.2 E1");
        auto file = parser.finalize();

        CHECK(file.extrusion_width_mm == Approx(r.general));
        CHECK(file.perimeter_extrusion_width_mm == Approx(r.perimeter));
        CHECK(file.infill_extrusion_width_mm == Approx(r.infill));
        CHECK(file.first_layer_extrusion_width_mm == Approx(r.first_layer));
    }
}

TEST_CASE("GCodeParser - FeatureType tagging", "[gcode][parser][feature_type]") {
    GCodeParser parser;

    // OrcaSlicer/PrusaSlicer dialect: space-separated names after `;TYPE:`
    parser.parse_line(";TYPE:Custom");
    parser.parse_line("G1 X10 Y10 Z0.2 F600");
    parser.parse_line("G1 X200 Y10 E5"); // purge line (extrusion)
    parser.parse_line(";TYPE:Brim");
    parser.parse_line("G1 X50 Y50 E0.1");
    parser.parse_line(";TYPE:Outer wall");
    parser.parse_line("G1 X60 Y60 E0.2");
    parser.parse_line(";TYPE:Wipe tower");
    parser.parse_line("G1 X300 Y300 E0.3");

    auto file = parser.finalize();
    REQUIRE(file.total_segments == 5);
    // THREE of the five are auxiliary - both ;TYPE:Custom segments (the travel
    // into position and the purge line) plus the wipe tower - leaving Brim and
    // Outer wall as the only two the geometry builder will build. The 3D memory
    // budget sizes itself on this count: charging it for the tower could
    // downgrade the tube tier, or refuse 3D entirely, over segments never built.
    REQUIRE(file.drawable_segments == 2);
    auto& segs = file.layers[0].segments;

    // First two segments emitted under ;TYPE:Custom (travel into position +
    // purge extrusion line).
    REQUIRE(segs[0].feature_type == FeatureType::Custom);
    REQUIRE(segs[1].feature_type == FeatureType::Custom);
    REQUIRE(segs[2].feature_type == FeatureType::Brim);
    REQUIRE(segs[3].feature_type == FeatureType::OuterWall);
    REQUIRE(segs[4].feature_type == FeatureType::WipeTower);
}

TEST_CASE("GCodeParser - the prime tower and its travels stay out of every bounds",
          "[gcode][parser][feature_type]") {
    GCodeParser parser;
    parser.parse_line(";TYPE:Outer wall");
    parser.parse_line("G1 X10 Y10 Z0.2 F600");
    parser.parse_line("G1 X100 Y100 E5");   // the part
    parser.parse_line(";TYPE:Prime tower"); // OrcaSlicer's spelling
    parser.parse_line("G0 X250 Y250");      // approach travel: ends at the tower
    parser.parse_line("G1 X260 Y260 E6");   // the tower
    parser.parse_line(";TYPE:Inner wall");
    parser.parse_line("G0 X100 Y100"); // departure travel: starts at the tower
    parser.parse_line("G1 X101 Y101 E7");

    auto file = parser.finalize();
    REQUIRE(file.layers[0].segments[3].feature_type == FeatureType::WipeTower);
    CHECK(file.global_bounding_box.max.x < 150.0f);
    CHECK(file.global_bounding_box.max.y < 150.0f);
    CHECK(file.layers[0].bounding_box.max.x < 150.0f);
    CHECK(file.layers[0].bounding_box.max.y < 150.0f);
}

TEST_CASE("GCodeParser - stationary toolchange prime mints no segment",
          "[gcode][parser][feature_type]") {
    // Orca's toolchange prime is an E-only move parked at the tower, emitted
    // under the PREVIOUS part section's type (the tower's ;TYPE: marker has
    // not started yet). A stationary extrusion has no spatial extent - the
    // parser must not mint a segment for it, so the tower's parked
    // coordinates cannot reach any bounds from here.
    GCodeParser parser;
    parser.parse_line(";TYPE:Outer wall");
    parser.parse_line("G1 X10 Y10 Z0.2 F600");
    parser.parse_line("G1 X100 Y100 E5");
    parser.parse_line(";TYPE:Prime tower");
    parser.parse_line("G1 X250 Y250 E6"); // the tower's extrusion (auxiliary)
    parser.parse_line(";TYPE:Inner wall");
    parser.parse_line("G1 E7 F2700"); // stationary prime at (250,250), part type

    auto file = parser.finalize();
    // Travel, part, tower - and NO segment for the stationary prime.
    REQUIRE(file.layers[0].segments.size() == 3);
    REQUIRE(file.layers[0].segments[2].feature_type == FeatureType::WipeTower);
    REQUIRE(file.layers[0].segments[2].end.x == Approx(250.0f)); // setup reached the spot
    REQUIRE(file.global_bounding_box.max.x < 150.0f);
    REQUIRE(file.global_bounding_box.max.y < 150.0f);
}

TEST_CASE("GCodeParser - auxiliary-only whole file promotes its extrusion to the print",
          "[gcode][parser][feature_type]") {
    // OrcaSlicer calibration files tag their whole body ;TYPE:Custom. With the
    // whole file parsed and no other extrusion in it, that geometry is the print.
    GCodeParser parser;
    parser.parse_line("M83");
    parser.parse_line("G1 X10 Y10 Z0.2 F600"); // travel into position, before any ;TYPE:
    parser.parse_line(";TYPE:Custom");
    parser.parse_line("G1 X100 Y10 E0.5");
    parser.parse_line("G1 X100 Y100 E0.6");

    SECTION("the whole file is parsed") {
        auto file = parser.finalize(/*whole_file=*/true);

        REQUIRE(file.total_segments == 3);
        for (const auto& seg : file.layers[0].segments) {
            REQUIRE_FALSE(is_auxiliary_geometry(seg.feature_type));
            CHECK(segment_drawable(seg, /*is_support=*/false, /*show_support=*/false,
                                   /*show_extrusion=*/true,
                                   /*show_travel=*/false) == seg.is_extrusion);
        }
        // Bounds and the drawable count are rebuilt to include the promoted moves.
        REQUIRE_FALSE(file.global_bounding_box.is_empty());
        CHECK(file.global_bounding_box.min.x == Approx(10.0f));
        CHECK(file.global_bounding_box.max.x == Approx(100.0f));
        CHECK(file.global_bounding_box.max.y == Approx(100.0f));
        REQUIRE_FALSE(file.layers[0].bounding_box.is_empty());
        CHECK(file.drawable_segments == file.total_segments);
    }

    SECTION("a per-layer chunk parse never promotes: it cannot see the rest of the file") {
        // Streaming parses one layer at a time, and a tower-only layer of a
        // normal multi-color print looks auxiliary-only at that size.
        auto file = parser.finalize();

        REQUIRE(file.layers[0].segments[1].feature_type == FeatureType::Custom);
        CHECK(file.global_bounding_box.is_empty());
        CHECK(file.drawable_segments == 1); // the pre-marker travel only
    }
}

TEST_CASE("GCodeParser - whole file with real extrusion keeps its purge auxiliary",
          "[gcode][parser][feature_type]") {
    // Promotion fires only when not one non-auxiliary extrusion exists
    // anywhere in the file. A normal print's purge line stays hidden and out
    // of every bounds even though finalize() was told it has the whole file.
    GCodeParser parser;
    parser.parse_line("M83");
    parser.parse_line(";TYPE:Custom");
    parser.parse_line("G1 X200 Y10 Z0.2 E5"); // purge line, out at the bed's edge
    parser.parse_line(";TYPE:Outer wall");
    parser.parse_line("G0 X10 Y10");      // travel from the purge to the part
    parser.parse_line("G1 X50 Y50 E0.2"); // the part

    auto file = parser.finalize(/*whole_file=*/true);
    REQUIRE(file.total_segments == 3);
    // The setup reached the branch's other side: real extrusion exists.
    REQUIRE(file.layers[0].segments[2].is_extrusion);

    REQUIRE(file.layers[0].segments[0].feature_type == FeatureType::Custom);
    CHECK_FALSE(segment_drawable(file.layers[0].segments[0], /*is_support=*/false,
                                 /*show_support=*/false, /*show_extrusion=*/true,
                                 /*show_travel=*/true));
    CHECK(file.global_bounding_box.max.x == Approx(50.0f));
    CHECK(file.layers[0].bounding_box.max.x == Approx(50.0f));
    // The purge extrusion is not drawable; the travel and the wall are.
    CHECK(file.drawable_segments == 2);
}

TEST_CASE("GCodeParser - FeatureType normalization across slicer dialects",
          "[gcode][parser][feature_type]") {
    SECTION("OrcaSlicer / PrusaSlicer / Bambu dialect (space-separated)") {
        REQUIRE(GCodeParser::parse_feature_type_value("Custom") == FeatureType::Custom);
        REQUIRE(GCodeParser::parse_feature_type_value("Skirt") == FeatureType::Skirt);
        REQUIRE(GCodeParser::parse_feature_type_value("Brim") == FeatureType::Brim);
        REQUIRE(GCodeParser::parse_feature_type_value("Outer wall") == FeatureType::OuterWall);
        REQUIRE(GCodeParser::parse_feature_type_value("Inner wall") == FeatureType::InnerWall);
        REQUIRE(GCodeParser::parse_feature_type_value("Sparse infill") ==
                FeatureType::SparseInfill);
        REQUIRE(GCodeParser::parse_feature_type_value("Solid infill") == FeatureType::SolidInfill);
        REQUIRE(GCodeParser::parse_feature_type_value("Top surface") == FeatureType::TopSurface);
        REQUIRE(GCodeParser::parse_feature_type_value("Top solid infill") ==
                FeatureType::TopSurface);
        REQUIRE(GCodeParser::parse_feature_type_value("Bottom surface") ==
                FeatureType::BottomSurface);
        REQUIRE(GCodeParser::parse_feature_type_value("Bridge") == FeatureType::Bridge);
        REQUIRE(GCodeParser::parse_feature_type_value("Wipe tower") == FeatureType::WipeTower);
        REQUIRE(GCodeParser::parse_feature_type_value("Support material") == FeatureType::Support);
        REQUIRE(GCodeParser::parse_feature_type_value("Overhang wall") ==
                FeatureType::OverhangWall);
        REQUIRE(GCodeParser::parse_feature_type_value("Gap infill") == FeatureType::GapInfill);
    }

    SECTION("Cura dialect (hyphenated UPPERCASE)") {
        REQUIRE(GCodeParser::parse_feature_type_value("WALL-OUTER") == FeatureType::OuterWall);
        REQUIRE(GCodeParser::parse_feature_type_value("WALL-INNER") == FeatureType::InnerWall);
        REQUIRE(GCodeParser::parse_feature_type_value("SKIRT") == FeatureType::Skirt);
        REQUIRE(GCodeParser::parse_feature_type_value("FILL") == FeatureType::SparseInfill);
        REQUIRE(GCodeParser::parse_feature_type_value("SKIN") == FeatureType::SolidInfill);
        REQUIRE(GCodeParser::parse_feature_type_value("SUPPORT") == FeatureType::Support);
        REQUIRE(GCodeParser::parse_feature_type_value("PRIME-TOWER") == FeatureType::WipeTower);
    }

    SECTION("Unknown values map to Unknown, not crash") {
        REQUIRE(GCodeParser::parse_feature_type_value("Squiggle") == FeatureType::Unknown);
        REQUIRE(GCodeParser::parse_feature_type_value("") == FeatureType::Unknown);
    }
}

TEST_CASE("GCodeParser - extract_type_marker handles formatting variants",
          "[gcode][parser][feature_type]") {
    // Shared helper used by both the full-file parser and the streaming
    // indexer. Both must classify identically.
    auto extract = [](const char* s) {
        return GCodeParser::extract_type_marker(s, std::strlen(s));
    };

    REQUIRE(extract(";TYPE:Custom").value() == FeatureType::Custom);
    REQUIRE(extract("; TYPE:Custom").value() == FeatureType::Custom);
    REQUIRE(extract(";  TYPE:Outer wall").value() == FeatureType::OuterWall);
    REQUIRE(extract(";TYPE:Outer wall\r\n").value() == FeatureType::OuterWall);
    REQUIRE(extract(";TYPE:Outer wall   ").value() == FeatureType::OuterWall);

    // Inline (after G-code) — slicers don't emit this, but the helper should
    // still classify it so the parser and indexer don't diverge if a hand-
    // edited file does.
    REQUIRE(extract("G1 X10 Y10 ;TYPE:Brim").value() == FeatureType::Brim);

    // No marker
    REQUIRE_FALSE(extract("G1 X10 Y10").has_value());
    REQUIRE_FALSE(extract(";").has_value());
    REQUIRE_FALSE(extract(";comment without type").has_value());
    REQUIRE_FALSE(extract(";FEATURE_TYPE:Outer wall").has_value());
}

TEST_CASE("segment_drawable - auxiliary short-circuits every later branch",
          "[gcode][parser][feature_type]") {
    // The branch ORDER is the contract: auxiliary geometry is decided before
    // support visibility and before the travel/extrusion toggles, so no
    // toggle combination can resurrect it. A tower inside a support-named
    // object, or tower travel moves with travels shown, stay hidden.
    ToolpathSegment tower_extrusion;
    tower_extrusion.is_extrusion = true;
    tower_extrusion.feature_type = FeatureType::WipeTower;
    CHECK_FALSE(segment_drawable(tower_extrusion, /*is_support=*/true,
                                 /*show_support=*/true, /*show_extrusion=*/true,
                                 /*show_travel=*/true));

    ToolpathSegment tower_travel;
    tower_travel.is_extrusion = false;
    tower_travel.feature_type = FeatureType::WipeTower;
    CHECK_FALSE(segment_drawable(tower_travel, /*is_support=*/false, true, true, true));

    ToolpathSegment purge;
    purge.is_extrusion = true;
    purge.feature_type = FeatureType::Custom;
    CHECK_FALSE(segment_drawable(purge, false, true, true, true));

    // And the branches still answer for real geometry.
    ToolpathSegment wall;
    wall.is_extrusion = true;
    wall.feature_type = FeatureType::OuterWall;
    CHECK(segment_drawable(wall, false, false, true, false));
    CHECK_FALSE(segment_drawable(wall, false, false, false, false));
}

TEST_CASE("GCodeParser - Real Cura file FeatureType distribution",
          "[gcode][parser][feature_type][integration]") {
    // Regression guard for #942. The Cura `;TYPE:` dialect (hyphenated
    // UPPERCASE: WALL-OUTER, WALL-INNER, SKIRT, FILL, SKIN, …) was normalized
    // from spec only, with no real Cura file in the repo to confirm the strings
    // match. This parses an actual Cura 5.3.1 file end-to-end and asserts its
    // markers resolve to real FeatureType values instead of silently falling
    // back to Unknown (which would re-include purge/skirt in the auto-fit bbox).
    std::string test_file = "assets/test_gcodes/SimpleCuraTest.gcode";

    std::ifstream check(test_file);
    if (!check.good()) {
        SKIP("Test G-code file not found: " << test_file);
    }
    check.close();

    // Sanity: the standalone metadata extractor should recognize this as Cura.
    auto metadata = extract_header_metadata(test_file);
    REQUIRE(metadata.slicer.find("Cura") != std::string::npos);

    GCodeParser parser;
    std::ifstream file_stream(test_file);
    std::string line;
    while (std::getline(file_stream, line)) {
        parser.parse_line(line);
    }
    auto file = parser.finalize();

    // Tally feature types across every segment in every layer.
    std::map<FeatureType, size_t> counts;
    for (const auto& layer : file.layers) {
        for (const auto& seg : layer.segments) {
            counts[seg.feature_type]++;
        }
    }

    INFO("OuterWall=" << counts[FeatureType::OuterWall] << " InnerWall="
                      << counts[FeatureType::InnerWall] << " Skirt=" << counts[FeatureType::Skirt]
                      << " SparseInfill=" << counts[FeatureType::SparseInfill]
                      << " SolidInfill=" << counts[FeatureType::SolidInfill] << " Unknown="
                      << counts[FeatureType::Unknown] << " total=" << file.total_segments);

    // Every ;TYPE: value present in this file must have normalized to a real
    // enum. If Cura's emitted strings diverged from the table they would land
    // in Unknown and these counts would be zero.
    REQUIRE(counts[FeatureType::OuterWall] > 0);    // WALL-OUTER
    REQUIRE(counts[FeatureType::InnerWall] > 0);    // WALL-INNER
    REQUIRE(counts[FeatureType::Skirt] > 0);        // SKIRT
    REQUIRE(counts[FeatureType::SparseInfill] > 0); // FILL
    REQUIRE(counts[FeatureType::SolidInfill] > 0);  // SKIN

    // Recognized physical-feature segments should dominate — a regression that
    // broke Cura normalization would push the bulk of extrusions into Unknown.
    size_t recognized = counts[FeatureType::OuterWall] + counts[FeatureType::InnerWall] +
                        counts[FeatureType::Skirt] + counts[FeatureType::SparseInfill] +
                        counts[FeatureType::SolidInfill];
    REQUIRE(recognized > counts[FeatureType::Unknown]);
}

TEST_CASE("collect_exclude_object_defines keeps file order and ignores a cut final line",
          "[gcode][parser][pre_start_exclude]") {
    const std::string content = "; header\n"
                                "EXCLUDE_OBJECT_DEFINE NAME=Zed CENTER=30,30\n"
                                "EXCLUDE_OBJECT_DEFINE NAME=Alpha CENTER=90,30 ; slicer note\n"
                                "G28\n"
                                "EXCLUDE_OBJECT_DEFINE NAME=Mid CENTER=150,30\n"
                                "EXCLUDE_OBJECT_DEFINE NAME=Cut_of"; // the read stopped here
    const auto objs = helix::gcode::collect_exclude_object_defines(content);
    REQUIRE(objs.size() == 3);
    CHECK(objs[0].name == "Zed");
    CHECK(objs[1].name == "Alpha");
    CHECK(objs[2].name == "Mid");
    CHECK(helix::gcode::collect_exclude_object_defines("G28\nG1 X1\n").empty());
}

TEST_CASE("collect_exclude_object_defines: a redefinition replaces the object in place",
          "[gcode][parser][pre_start_exclude]") {
    const auto objs =
        helix::gcode::collect_exclude_object_defines("EXCLUDE_OBJECT_DEFINE NAME=Zed CENTER=1,1\n"
                                                     "EXCLUDE_OBJECT_DEFINE NAME=Alpha CENTER=5,5\n"
                                                     "EXCLUDE_OBJECT_DEFINE NAME=Zed CENTER=2,2\n");
    REQUIRE(objs.size() == 2);
    CHECK(objs[0].name == "Zed");
    CHECK(objs[0].center == glm::vec2(2.0f, 2.0f));
    CHECK(objs[1].name == "Alpha");
}

TEST_CASE("GCodeParser - an object's box grows from the extrusions inside it", "[gcode][parser]") {
    GCodeParser parser;
    SECTION("defined before it starts") {
        parser.parse_line("EXCLUDE_OBJECT_DEFINE NAME=part1 CENTER=15,10");
        parser.parse_line("EXCLUDE_OBJECT_START NAME=part1");
    }
    SECTION("defined after it starts") {
        parser.parse_line("EXCLUDE_OBJECT_START NAME=part1");
        parser.parse_line("EXCLUDE_OBJECT_DEFINE NAME=part1 CENTER=15,10");
    }
    parser.parse_line("G1 X10 Y10 Z0.2 E1");
    parser.parse_line("G1 X20 Y12 E2");
    parser.parse_line("EXCLUDE_OBJECT_END NAME=part1");
    parser.parse_line("G1 X90 Y90 E3"); // outside the object: must not reach its box

    auto file = parser.finalize();
    REQUIRE(file.objects.count("part1") == 1);
    const auto& box = file.objects["part1"].bounding_box;
    CHECK(box.max.x == Approx(20.0f));
    CHECK(box.max.y == Approx(12.0f));
    CHECK(box.max.x < 90.0f);
}

TEST_CASE("GCodeParser - parsing after finalize() leaves the returned file alone",
          "[gcode][parser]") {
    GCodeParser parser;
    parser.parse_line("EXCLUDE_OBJECT_DEFINE NAME=part1 CENTER=15,10");
    parser.parse_line("EXCLUDE_OBJECT_START NAME=part1");
    parser.parse_line("G1 X10 Y10 Z0.2 E1");
    parser.parse_line("G1 X20 Y10 E2");
    auto file = parser.finalize();
    REQUIRE(file.objects.count("part1") == 1);
    const float max_x = file.objects["part1"].bounding_box.max.x;

    // Still inside part1 as far as the parser knows; the file it handed out
    // owns that object's box now.
    parser.parse_line("G1 X150 Y150 E3");
    CHECK(file.objects["part1"].bounding_box.max.x == max_x);
}

TEST_CASE("thumbnail header dimensions read like scanf's \"%dx%d\"", "[gcode][thumbnail]") {
    const std::string png_base64 =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAA"
        "BJRU5ErkJggg==";
    const auto thumb_for = [&](const std::string& header) {
        return get_best_thumbnail_from_content(header + "\n; " + png_base64 +
                                               "\n; thumbnail end\n");
    };

    CHECK(thumb_for("; thumbnail begin 48x32 100").width == 48);
    CHECK(thumb_for("; thumbnail begin 48x32 100").height == 32);
    // The byte count after the size is optional.
    CHECK(thumb_for("; thumbnail begin 48x32").width == 48);
    // A missing, malformed or wrongly separated size is no thumbnail.
    CHECK(thumb_for("; thumbnail begin 48 100").png_data.empty());
    CHECK(thumb_for("; thumbnail begin axb 100").png_data.empty());
    CHECK(thumb_for("; thumbnail begin 48*32 100").png_data.empty());
    CHECK(thumb_for("; thumbnail begin x32 100").png_data.empty());

    // The "png begin" header separates the size with '*' and needs both
    // sides positive.
    const auto creality = [&](const std::string& dims) {
        return get_best_thumbnail_from_content("; png begin " + dims + "\n; " + png_base64 +
                                               "\n; png end\n");
    };
    CHECK(creality("48*32 100").width == 48);
    CHECK(creality("48*32 100").height == 32);
    CHECK(creality("48x32 100").png_data.empty());
    CHECK(creality("0*32 100").png_data.empty());
    CHECK(creality("48*-3 100").png_data.empty());
}
