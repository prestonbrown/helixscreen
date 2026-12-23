// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_layer_index.h"
#include "gcode_pause_scan.h"
#include "test_helpers/unique_temp_dir.h"

#include <clocale>
#include <fstream>
#include <optional>
#include <unistd.h>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
using Catch::Approx;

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
