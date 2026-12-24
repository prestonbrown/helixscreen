// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_layer_index.h"
#include "gcode_pause_scan.h"
#include "gcode_streaming_controller.h"
#include "test_helpers/unique_temp_dir.h"

#include <algorithm>
#include <clocale>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

// GCodeLayerIndex built from the plugin's layer index sidecar.
//
// The sidecar fixture is what moonraker-plugin's analyzer writes for the
// G-code fixture beside it (pinned by test_helix_analysis.py), so the index
// built from it is compared with build_from_file() over the same G-code.

using Catch::Approx;
using helix::gcode::GCodeLayerIndex;

namespace {

constexpr const char* kGcode = "moonraker-plugin/tests/fixtures/analysis/orca_two_tool.gcode";
constexpr const char* kSidecar =
    "moonraker-plugin/tests/fixtures/analysis/orca_two_tool.layers.jsonl";

std::string slurp(const char* path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

uint64_t size_of(const std::string& text) {
    return static_cast<uint64_t>(text.size());
}

std::string hash() {
    return helix::gcode::layer_index_file_hash(kGcode);
}

} // namespace

TEST_CASE("an index built from the sidecar matches one built from the file",
          "[plugin_file_analysis][layer_index]") {
    const std::string gcode = slurp(kGcode);
    GCodeLayerIndex parsed;
    REQUIRE(parsed.build_from_file(kGcode));
    GCodeLayerIndex sidecar;
    REQUIRE(sidecar.build_from_sidecar(slurp(kSidecar), size_of(gcode), hash(), kGcode));

    REQUIRE(sidecar.get_layer_count() == parsed.get_layer_count());
    CHECK(sidecar.get_source_path() == kGcode);
    CHECK(sidecar.uses_layer_markers() == parsed.uses_layer_markers());
    for (size_t i = 0; i < parsed.get_layer_count(); ++i) {
        INFO("layer " << i);
        const auto p = parsed.get_entry(i);
        const auto s = sidecar.get_entry(i);
        REQUIRE(s.is_valid());
        CHECK(s.z_height == Approx(p.z_height));
        CHECK(s.start_x == Approx(p.start_x));
        CHECK(s.start_y == Approx(p.start_y));
        CHECK(s.start_z == Approx(p.start_z));
        CHECK(s.start_e == Approx(p.start_e).margin(1e-4));
        CHECK(s.flags == p.flags);
        CHECK(s.start_tool == p.start_tool);
        CHECK(s.start_feature_type == p.start_feature_type);
        // A sidecar layer opens at its marker, a few comment lines before the
        // first Z move the file scan opens it at, and both end where the next opens.
        CHECK(s.file_offset <= p.file_offset);
        CHECK(p.file_offset - s.file_offset < 80);
        const std::string between = gcode.substr(s.file_offset, p.file_offset - s.file_offset);
        CHECK(between.rfind(";LAYER_CHANGE", 0) == 0);
        CHECK(between.find("G1 X") == std::string::npos);
    }

    const auto& ps = parsed.get_stats();
    const auto& ss = sidecar.get_stats();
    CHECK(ss.total_bytes == ps.total_bytes);
    CHECK(ss.min_x == Approx(ps.min_x));
    CHECK(ss.max_x == Approx(ps.max_x));
    CHECK(ss.min_y == Approx(ps.min_y));
    CHECK(ss.max_y == Approx(ps.max_y));
    CHECK(ss.min_z == Approx(ps.min_z));
    CHECK(ss.max_z == Approx(ps.max_z));
    CHECK(ss.tools_used == ps.tools_used);
    CHECK(ss.initial_tool_index == ps.initial_tool_index);
    CHECK(ss.filament_palette == ps.filament_palette);
    CHECK(ss.filament_color == ps.filament_color);

    REQUIRE(ps.pause_scan);
    REQUIRE(ss.pause_scan);
    REQUIRE(ss.pause_scan->pauses.size() == 1);
    REQUIRE(ss.pause_scan->pauses.size() == ps.pause_scan->pauses.size());
    CHECK(ss.pause_scan->pauses[0].file_offset == ps.pause_scan->pauses[0].file_offset);
    CHECK(ss.pause_scan->pauses[0].layer_index == ps.pause_scan->pauses[0].layer_index);
    CHECK(ss.pause_scan->pauses[0].kind == ps.pause_scan->pauses[0].kind);
    CHECK(ss.pause_scan->pauses[0].slicer_fraction ==
          Approx(ps.pause_scan->pauses[0].slicer_fraction));
    CHECK(ss.pause_scan->axis == ps.pause_scan->axis);
    REQUIRE(ss.pause_scan->layer_marks.size() == ps.pause_scan->layer_marks.size());
    for (size_t i = 0; i < ps.pause_scan->layer_marks.size(); ++i) {
        CHECK(ss.pause_scan->layer_marks[i].layer == ps.pause_scan->layer_marks[i].layer);
        CHECK(ss.pause_scan->layer_marks[i].byte_fraction ==
              Approx(ps.pause_scan->layer_marks[i].byte_fraction));
    }
}

TEST_CASE("the file hash is the one the plugin records", "[plugin_file_analysis][layer_index]") {
    const std::string sidecar = slurp(kSidecar);
    const std::string recorded = "\"file_hash\":\"" + hash() + "\"";
    CHECK(hash().size() == 40);
    CHECK(sidecar.substr(0, sidecar.find('\n')).find(recorded) != std::string::npos);
    CHECK(helix::gcode::layer_index_file_hash("no/such/file.gcode").empty());
}

TEST_CASE("a sidecar that does not match or is not whole builds nothing",
          "[plugin_file_analysis][layer_index]") {
    const std::string good = slurp(kSidecar);
    const uint64_t size = size_of(slurp(kGcode));
    const auto last = good.rfind("{\"complete\"");
    REQUIRE(last != std::string::npos);
    struct Row {
        const char* name;
        std::string sidecar;
        uint64_t size;
        std::string hash;
    };
    const Row rows[] = {
        {"another file version", good, size + 1, hash()},
        {"other bytes of the same size", good, size, std::string(40, '0')},
        {"no hash", good, size, ""},
        {"unfinished", good.substr(0, last), size, hash()},
        {"empty", "", size, hash()},
        {"garbage", "not json\n{}\n", size, hash()},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        GCodeLayerIndex index;
        CHECK_FALSE(index.build_from_sidecar(r.sidecar, r.size, r.hash, kGcode));
        CHECK_FALSE(index.is_valid());
        CHECK(index.get_layer_count() == 0);
    }
}

TEST_CASE("a sidecar line cut short is skipped", "[plugin_file_analysis][layer_index]") {
    std::string sidecar = slurp(kSidecar);
    const uint64_t size = size_of(slurp(kGcode));
    const auto second = sidecar.find('\n') + 1;
    sidecar.insert(second, "{\"layer\": 9, \"off\n");
    GCodeLayerIndex index;
    REQUIRE(index.build_from_sidecar(sidecar, size, hash(), kGcode));
    CHECK(index.get_layer_count() == 3);
}

TEST_CASE("a streaming open takes its index from a matching sidecar",
          "[plugin_file_analysis][layer_index][streaming]") {
    helix::gcode::GCodeStreamingController controller;
    SECTION("matching: no pass over the file") {
        controller.set_layer_index_sidecar(slurp(kSidecar));
        REQUIRE(controller.open_file(kGcode));
        CHECK(controller.get_layer_count() == 3);
        CHECK(controller.get_index_stats().total_lines == 0);
    }
    SECTION("for another file: the pass runs") {
        std::string sidecar = slurp(kSidecar);
        const auto at = sidecar.find("\"file_size\":");
        REQUIRE(at != std::string::npos);
        sidecar.replace(at, 12, "\"file_size\":1");
        controller.set_layer_index_sidecar(sidecar);
        REQUIRE(controller.open_file(kGcode));
        CHECK(controller.get_layer_count() == 3);
        CHECK(controller.get_index_stats().total_lines > 0);
    }
    SECTION("an open consumes it") {
        controller.set_layer_index_sidecar(slurp(kSidecar));
        REQUIRE(controller.open_file(kGcode));
        REQUIRE(controller.open_file(kGcode));
        CHECK(controller.get_index_stats().total_lines > 0);
    }
}

using namespace helix::gcode;

// Helper to create a temporary G-code file
class TempGCodeFile {
  public:
    explicit TempGCodeFile(const std::string& content) {
        path_ = helix::test::unique_temp_file("test_layer_index", "gcode");
        std::ofstream file(path_);
        file << content;
        file.close();
    }

    ~TempGCodeFile() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

TEST_CASE("GCodeLayerIndex - Basic indexing", "[gcode][layer_index]") {
    TempGCodeFile file("G1 Z0.2 F1000\nG1 X10 Y10 E1\nG1 Z0.4 F1000\nG1 X30 Y30 E3\n"
                       "G1 Z0.6 F1000\nG1 X50 Y50 E5\nG1 Z0.8 E6\n");
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    REQUIRE(index.is_valid());
    REQUIRE(index.get_layer_count() == 4);
    CHECK(index.get_entry(1).is_valid());
    CHECK(index.get_entry(1).z_height == Approx(0.4f));
    CHECK_FALSE(index.get_entry(100).is_valid());

    const std::pair<float, int> nearest[] = {
        {0.2f, 0}, {0.8f, 3}, {0.25f, 0}, {0.35f, 1}, {0.5f, 1}};
    for (const auto& [z, layer] : nearest) {
        CAPTURE(z);
        CHECK(index.find_layer_at_z(z) == layer);
    }
}

TEST_CASE("GCodeLayerIndex - LAYER_CHANGE_HOOK is not a marker", "[gcode][layer_index]") {
    // Locks in the terminator check in is_layer_marker: a comment whose
    // name starts with LAYER_CHANGE but continues into a longer identifier
    // (e.g. a custom ;LAYER_CHANGE_HOOK macro) must not flip the indexer
    // into marker-based mode.
    //
    // Without a terminator check, ;LAYER_CHANGE_HOOK matches,
    // use_layer_markers becomes true, and subsequent Z-changes are ignored
    // because no real marker re-arms pending_layer_start. The whole file
    // collapses to a single layer.
    //
    // Required: ;LAYER_CHANGE_HOOK is rejected, the indexer stays
    // in Z-change mode, and we get one entry per Z transition (3 here).
    std::string gcode = R"(
;LAYER_CHANGE_HOOK
G1 Z0.2 F1000
G1 X10 Y10 E0.1
G1 Z0.4 F1000
G1 X20 Y20 E0.2
G1 Z0.6 F1000
G1 X30 Y30 E0.3
)";

    TempGCodeFile file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    REQUIRE(index.get_layer_count() == 3);
}

TEST_CASE("GCodeLayerIndex - Filament color metadata", "[gcode][layer_index]") {
    // OrcaSlicer writes its config at the end of the file, past the header scan.
    std::string footer_only = "G1 Z0.2 F1000\n";
    for (int i = 0; i < 1100; ++i) {
        footer_only += "G1 X" + std::to_string(i) + " Y0 E0.1\n";
    }
    footer_only += "; extruder_colour = #AABBCC;#112233\n";

    struct Row {
        std::string gcode;
        std::vector<std::string> palette;
        int initial_tool; ///< -2: not checked
    };
    const Row rows[] = {
        {"; filament_colour = #26A69A\nG1 Z0.2\nG1 X10 Y10 E1\n", {"#26A69A"}, -2},
        {"; extruder_colour = #000000;#F3FDFD\nT1\nG1 Z0.2\nG1 X10 Y10 E1\n",
         {"#000000", "#F3FDFD"},
         1},
        {footer_only, {"#AABBCC", "#112233"}, -2},
    };
    for (const auto& r : rows) {
        CAPTURE(r.palette);
        TempGCodeFile file(r.gcode);
        GCodeLayerIndex index;
        REQUIRE(index.build_from_file(file.path()));
        const auto& s = index.get_stats();
        CHECK(s.filament_palette == r.palette);
        CHECK(s.filament_color == r.palette.front()); // the single color is palette[0]
        if (r.initial_tool != -2) {
            CHECK(s.initial_tool_index == r.initial_tool);
        }
    }
}

// GCodeLayerIndex's line framing over the block-buffered read.
//
// Entries are file offsets the renderer seeks to, advanced by (line length + 1) per line, so
// the block reader must frame lines as getline does: a mistake corrupts the render silently.

namespace {

/// Writes bytes verbatim (binary — no newline translation) and cleans up.
struct TempGcode {
    std::filesystem::path path;
    explicit TempGcode(const std::string& bytes, const std::string& tag) {
        path = std::filesystem::temp_directory_path() /
               ("helix_lineframe_" + tag + "_" + std::to_string(::getpid()) + ".gcode");
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    ~TempGcode() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

/// A minimal body the indexer accepts: marker-based layers with Z moves, so
/// build_from_file() returns true (it reports false when no layer was found).
std::string layered_body() {
    std::string out = "; generated by test\n";
    for (int i = 0; i < 3; ++i) {
        out += ";LAYER_CHANGE\n";
        out += "G1 Z" + std::to_string(i + 1) + ".0 F600\n";
        out += "G1 X10 Y10 E1.5\n";
    }
    return out;
}

} // namespace

TEST_CASE("layer index: every line is framed once", "[gcode][layer_index][framing]") {
    // The file is opened binary, so a CR stays on its line. The reader pulls 1 MB at a time.
    std::string crlf;
    for (char c : layered_body()) {
        if (c == '\n') {
            crlf += '\r';
        }
        crlf += c;
    }
    std::string straddle = "; header\n";
    const std::string filler = "; " + std::string(200, 'x') + "\n";
    while (straddle.size() + filler.size() < 1024 * 1024 - 20) {
        straddle += filler;
    }
    const size_t before = static_cast<size_t>(std::count(straddle.begin(), straddle.end(), '\n'));
    straddle += "; " + std::string(120, 'y') + "\n" + layered_body();

    struct Row {
        const char* name;
        std::string body;
        size_t lines;
    };
    const Row rows[] = {
        {"ends in a newline", layered_body(), 10},
        {"no final newline", layered_body() + "G1 X20 Y20 E2.5", 11},
        {"empty lines count", layered_body() + "\n\n\n", 13},
        {"CRLF", crlf, 10},
        {"a line across the read block", straddle, before + 1 + 10},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        TempGcode f(r.body, "frame");
        GCodeLayerIndex index;
        REQUIRE(index.build_from_file(f.path.string()));
        CHECK(index.get_stats().total_lines == r.lines);
        CHECK(index.get_stats().total_bytes == r.body.size());
    }
}

TEST_CASE("layer index: axis values agree with strtof across realistic forms",
          "[gcode][layer_index][framing][parse]") {
    // Bounds come from X/Y on extruding moves, so a mis-parsed coordinate moves them. The
    // scan has a fast decimal path and falls back to strtof for exponents and long mantissas.
    struct Row {
        const char* moves;
        float min_x, max_x, min_y, max_y;
    };
    const Row rows[] = {
        {"G1 X5.3 Y5.3 E1\nG1 X344.8 Y344.8 E2\nG1 X100 Y200 E3\nG1 X.5 Y.25 E4\n"
         "G1 X+12.5 Y+13.5 E5\nG1 X170.123456 Y170.654321 E6\nG1 X1e2 Y2e1 E7\n"
         "G1 X50 Y50 E8 ; X999 Y999 travel\n",
         0.5f, 344.8f, 0.25f, 344.8f},
        {"G1 X-12.75 Y-3.5 E1\nG1 X123.4567890123456789 Y99.9 E2\n", -12.75f, 123.456789f, -3.5f,
         99.9f},
    };
    for (const auto& r : rows) {
        INFO(r.moves);
        TempGcode f(std::string("M82\n;LAYER_CHANGE\nG1 Z0.30 F600\n") + r.moves, "parse");
        GCodeLayerIndex index;
        REQUIRE(index.build_from_file(f.path.string()));
        const auto& st = index.get_stats();
        REQUIRE(st.has_xy_bounds());
        CHECK(st.min_x == Catch::Approx(r.min_x).margin(0.001));
        CHECK(st.max_x == Catch::Approx(r.max_x).margin(0.001));
        CHECK(st.min_y == Catch::Approx(r.min_y).margin(0.001));
        CHECK(st.max_y == Catch::Approx(r.max_y).margin(0.001));
    }
}

class TempPauseScanGCode {
  public:
    explicit TempPauseScanGCode(const std::string& content) {
        path_ = helix::test::unique_temp_file("test_pause_scan", "gcode");
        std::ofstream file(path_);
        file << content;
        file.close();
    }

    ~TempPauseScanGCode() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

TEST_CASE("GCodeLayerIndex - scheduled pauses ride the layer scan",
          "[gcode][pause_scan][layer_index]") {
    std::string gcode = R"(M601
M73 P10 R90
G1 Z0.2 F1000
G1 X10 Y10 E1
M600
G1 Z0.4 F1000
G1 X20 Y20 E2
M73 P60 R40
PAUSE
G1 X30 Y30 E3
)";

    TempPauseScanGCode file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));

    const auto& stats = index.get_stats();
    REQUIRE(stats.pause_scan->pauses.size() == 3);
    REQUIRE(stats.pause_scan->axis == ProgressAxis::SlicerTime);
    CHECK(stats.pause_scan->pauses[0].layer_index == -1); // before the first layer

    const ScheduledPause& first = stats.pause_scan->pauses[1];
    CHECK(first.kind == PauseKind::FilamentChange);
    CHECK(first.slicer_fraction == Approx(0.10f));
    CHECK(first.byte_fraction ==
          Approx(static_cast<float>(first.file_offset) / static_cast<float>(stats.total_bytes)));
    CHECK(first.file_offset > 0);

    const ScheduledPause& second = stats.pause_scan->pauses[2];
    CHECK(second.kind == PauseKind::Macro);
    CHECK(second.slicer_fraction == Approx(0.60f));
    CHECK(second.layer_index > first.layer_index);
}

TEST_CASE("PauseScan - a carriage return ends the layer scan",
          "[gcode][pause_scan][layer_pause][1703]") {
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFO TOTAL_LAYER=50\r").has_value());
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFO TOTAL_LAYER=50\r\n").has_value());
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFO\r").has_value());
    CHECK(reported_current_layer("SET_PRINT_STATS_INFO CURRENT_LAYER=3\r") == 3);
    CHECK(reported_current_layer("SET_PRINT_STATS_INFO CURRENT_LAYER=3\r\n") == 3);
    CHECK(reported_current_layer("SET_PRINT_STATS_INFO TOTAL_LAYER=50\r CURRENT_LAYER=4") == 4);

    PauseScan scan;
    scan.begin(200);
    scan.feed_line("SET_PRINT_STATS_INFO TOTAL_LAYER=2\r", 0, -1);
    scan.feed_line("SET_PRINT_STATS_INFO CURRENT_LAYER=1\r", 40, 0);
    scan.feed_line("M600\r", 80, 0);
    scan.feed_line("SET_PRINT_STATS_INFO CURRENT_LAYER=2\r", 100, 1);
    REQUIRE(scan.layer_marks().size() == 2);
    CHECK(scan.layer_marks()[0].layer == 1);
    CHECK(scan.layer_marks()[1].layer == 2);
    CHECK(scan.pauses().size() == 1);
}
