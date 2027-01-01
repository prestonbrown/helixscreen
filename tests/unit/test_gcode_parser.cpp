// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_parser.h"

#include <cstdio>
#include <cstring>
#include <fstream>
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
    CHECK(second.get_object_name(segs[1].object_name_index) == "part1");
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

TEST_CASE("a stored move reads back as the move the file held", "[gcode][parser]") {
    ToolpathSegment seg;
    seg.start = {123.456f, -0.001f, 0.0f};
    seg.end = {-7.05f, 1234.567f, 300.2f};
    seg.width = 0.42f;
    seg.object_name_index = 300;
    seg.tool_index = 15;
    seg.is_extrusion = GENERATE(true, false);
    seg.feature_type = GENERATE(FeatureType::Unknown, FeatureType::Custom, FeatureType::WipeTower);
    const ToolpathList list(std::vector{seg});

    const ToolpathSegment back = list[0];
    REQUIRE(back.start == seg.start);
    REQUIRE(back.end == seg.end);
    REQUIRE(back.width == seg.width);
    REQUIRE(back.object_name_index == seg.object_name_index);
    REQUIRE(back.tool_index == seg.tool_index);
    REQUIRE(back.is_extrusion == seg.is_extrusion);
    REQUIRE(back.feature_type == seg.feature_type);
}
