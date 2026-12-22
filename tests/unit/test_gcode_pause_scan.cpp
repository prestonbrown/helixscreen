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

TEST_CASE("PauseScan - command classification", "[gcode][pause_scan]") {
    SECTION("filament change M600") {
        REQUIRE(classify_pause_command("M600") == PauseKind::FilamentChange);
        REQUIRE(classify_pause_command("M600 P1 T0") == PauseKind::FilamentChange);
        REQUIRE(classify_pause_command("  m600") == PauseKind::FilamentChange);
    }
    SECTION("macro pause spellings") {
        REQUIRE(classify_pause_command("PAUSE") == PauseKind::Macro);
        REQUIRE(classify_pause_command("M601") == PauseKind::Macro);
        REQUIRE(classify_pause_command("pause  ; user asked to pause") == PauseKind::Macro);
        REQUIRE(classify_pause_command(" M601 ") == PauseKind::Macro);
    }
    SECTION("stop spelling M0") {
        REQUIRE(classify_pause_command("M0") == PauseKind::Stop);
        REQUIRE(classify_pause_command("M0 hot end cooling") == PauseKind::Stop);
    }
    SECTION("comments are not commands") {
        REQUIRE_FALSE(classify_pause_command("; M600"));
        REQUIRE_FALSE(classify_pause_command(";M600 filament change"));
        REQUIRE_FALSE(classify_pause_command("G1 X10 E5 ; PAUSE"));
    }
    SECTION("word boundary rejects longer tokens") {
        REQUIRE_FALSE(classify_pause_command("M6000"));
        REQUIRE_FALSE(classify_pause_command("PAUSED"));
        REQUIRE_FALSE(classify_pause_command("PAUSE_NODE"));
        REQUIRE_FALSE(classify_pause_command("M6011"));
        // A trailing '\r' (CRLF read in binary mode) terminates the word.
        REQUIRE(classify_pause_command("M600\r") == PauseKind::FilamentChange);
    }
    SECTION("other commands are not pauses") {
        REQUIRE_FALSE(classify_pause_command("G1 X10 Y10 E1"));
        REQUIRE_FALSE(classify_pause_command("M73 P50 R12"));
        REQUIRE_FALSE(classify_pause_command("M117 PAUSE NOW"));
        REQUIRE_FALSE(classify_pause_command("T0"));
        REQUIRE_FALSE(classify_pause_command(""));
        REQUIRE_FALSE(classify_pause_command("   "));
    }
}

TEST_CASE("PauseScan - M73 progress extraction", "[gcode][pause_scan]") {
    // The number grammar is std::from_chars<float>'s digits and '.', whatever the locale:
    // no '+', no exponent, trailing junk ends the number. The result clamps to 0..100.
    struct Row {
        std::string line;
        std::optional<float> percent;
    };
    const Row rows[] = {
        {"M73 P50 R12", 50.0f},
        {"M73 P0", 0.0f},
        {"M73 P42.5", 42.5f},
        {"m73 p7", 7.0f},
        {"M73 P30 Q31 R55", 30.0f}, // Bambu's fine bar does not shadow P
        {"M73 R12", std::nullopt},
        {"M117 M73 P50", std::nullopt},
        {"M73 XP50", std::nullopt},
        {"; M73 P50", std::nullopt},
        {"M73 P", std::nullopt},
        {"M73 P R10", std::nullopt},
        {"M73 Pxyz", std::nullopt},
        {"M73 P-", std::nullopt},
        {"M73 P+", std::nullopt},
        {"M73 P+42", std::nullopt},
        {"M73 P" + std::string(400, '9'), std::nullopt}, // too large for float
        {"M73 P1e2", 1.0f},
        {"M73 P45xyz", 45.0f},
        {"M73 P42,5", 42.0f},
        {"M73 P-10", 0.0f},
        {"M73 P150", 100.0f},
        {"M73 P45.", 45.0f},
    };
    for (const auto& r : rows) {
        CAPTURE(r.line);
        const auto got = m73_progress_percent(r.line);
        REQUIRE(got.has_value() == r.percent.has_value());
        if (r.percent) {
            CHECK(*got == Approx(*r.percent));
        }
    }

    const std::string saved = std::setlocale(LC_NUMERIC, nullptr);
    if (std::setlocale(LC_NUMERIC, "de_DE.UTF-8") == nullptr) {
        WARN("de_DE.UTF-8 locale not installed; skipping locale-independence check");
    } else {
        CHECK(m73_progress_percent("M73 P42.5") == Approx(42.5f));
    }
    std::setlocale(LC_NUMERIC, saved.c_str());
}

TEST_CASE("PauseScan - collects pauses with both axis fractions", "[gcode][pause_scan]") {
    // Each line's offset counted by hand, newline included.
    PauseScan scan;
    const size_t total = 69;
    scan.begin(total);
    const std::pair<const char*, uint64_t> lines[] = {
        {"M73 P0 R60", 0}, {"G1 X10 E1", 11}, {"M73 P25 R45", 21}, {"M600", 33},
        {"G1 X20 E2", 38}, {"PAUSE", 48},     {"M73 P75 R15", 54}, {"M0", 66},
    };
    for (const auto& [line, offset] : lines) {
        scan.feed_line(line, offset, 0);
    }

    REQUIRE(scan.has_m73());
    CHECK(scan.axis() == ProgressAxis::SlicerTime);
    // The slicer fraction is the last M73 at or before the pause.
    struct Want {
        PauseKind kind;
        uint64_t offset;
        float slicer;
    };
    const Want want[] = {{PauseKind::FilamentChange, 33, 0.25f},
                         {PauseKind::Macro, 48, 0.25f},
                         {PauseKind::Stop, 66, 0.75f}};
    REQUIRE(scan.pauses().size() == 3);
    for (size_t i = 0; i < 3; ++i) {
        CAPTURE(i);
        const ScheduledPause& p = scan.pauses()[i];
        CHECK(p.kind == want[i].kind);
        CHECK(p.file_offset == want[i].offset);
        CHECK(p.byte_fraction == Approx(static_cast<float>(want[i].offset) / total));
        CHECK(p.slicer_fraction == Approx(want[i].slicer));
        CHECK(display_fraction(p, ProgressAxis::SlicerTime) == Approx(p.slicer_fraction));
        CHECK(display_fraction(p, ProgressAxis::BytePosition) == Approx(p.byte_fraction));
    }
}

TEST_CASE("PauseScan - no M73 means byte-position axis", "[gcode][pause_scan]") {
    PauseScan scan;
    scan.begin(100);
    scan.feed_line("G1 X10 E1", 0, 0);
    scan.feed_line("M601", 50, 3);
    scan.feed_line("G1 X20 E2", 54, 3);

    REQUIRE_FALSE(scan.has_m73());
    REQUIRE(scan.axis() == ProgressAxis::BytePosition);
    REQUIRE(scan.pauses().size() == 1);
    REQUIRE(scan.pauses()[0].byte_fraction == Approx(0.5f));
    // Before any M73, the slicer coordinate of a pause is the start of the job.
    REQUIRE(scan.pauses()[0].slicer_fraction == Approx(0.0f));
}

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

TEST_CASE("PauseScan - reported layer extraction", "[gcode][pause_scan][layer_pause]") {
    CHECK(reported_current_layer("SET_PRINT_STATS_INFO CURRENT_LAYER=12") == 12);
    CHECK(reported_current_layer("set_print_stats_info current_layer=3 ; c") == 3);
    CHECK(reported_current_layer("SET_PRINT_STATS_INFO TOTAL_LAYER=240 CURRENT_LAYER=0") == 0);
    CHECK(reported_current_layer("  SET_PRINT_STATS_INFO CURRENT_LAYER=7\r") == 7);
    // No CURRENT_LAYER, a commented one, a malformed value, another command.
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFO TOTAL_LAYER=240").has_value());
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFO ; CURRENT_LAYER=4").has_value());
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFO CURRENT_LAYER=").has_value());
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFO CURRENT_LAYER=4x").has_value());
    CHECK_FALSE(reported_current_layer("SET_PRINT_STATS_INFOX CURRENT_LAYER=4").has_value());
    CHECK_FALSE(reported_current_layer("; SET_PRINT_STATS_INFO CURRENT_LAYER=4").has_value());
    CHECK_FALSE(reported_current_layer("M117 SET_PRINT_STATS_INFO CURRENT_LAYER=4").has_value());
}

TEST_CASE("PauseScan - layer marks carry both axis fractions", "[gcode][pause_scan][layer_pause]") {
    PauseScan scan;
    scan.begin(1000);
    scan.feed_line("SET_PRINT_STATS_INFO TOTAL_LAYER=3 CURRENT_LAYER=0", 0, -1);
    scan.feed_line("SET_PRINT_STATS_INFO CURRENT_LAYER=1", 100, 0);
    scan.feed_line("M73 P40 R10", 200, 0);
    scan.feed_line("SET_PRINT_STATS_INFO CURRENT_LAYER=2", 400, 1);
    // A repeat of the same layer keeps the first mark only.
    scan.feed_line("SET_PRINT_STATS_INFO CURRENT_LAYER=2", 450, 1);
    scan.feed_line("SET_PRINT_STATS_INFO CURRENT_LAYER=3", 800, 2);

    const auto result = scan.result();
    REQUIRE(result.layer_marks.size() == 4);
    CHECK(result.axis == ProgressAxis::SlicerTime);
    CHECK(result.pauses.empty());

    const LayerMark* two = find_layer_mark(result, 2);
    REQUIRE(two != nullptr);
    CHECK(two->byte_fraction == Approx(0.40f));
    CHECK(two->slicer_fraction == Approx(0.40f));
    const LayerMark* one = find_layer_mark(result, 1);
    REQUIRE(one != nullptr);
    CHECK(one->byte_fraction == Approx(0.10f));
    CHECK(one->slicer_fraction == Approx(0.0f));
    CHECK(display_fraction(*one, ProgressAxis::BytePosition) == Approx(0.10f));
    CHECK(display_fraction(*one, ProgressAxis::SlicerTime) == Approx(0.0f));
    CHECK(find_layer_mark(result, 9) == nullptr);

    // A new pass starts empty.
    scan.begin(10);
    CHECK(scan.layer_marks().empty());
}

TEST_CASE("GCodeLayerIndex - layer marks ride the layer scan", "[gcode][pause_scan][layer_pause]") {
    std::string gcode = R"(SET_PRINT_STATS_INFO TOTAL_LAYER=2
;LAYER_CHANGE
SET_PRINT_STATS_INFO CURRENT_LAYER=1
G1 Z0.2 F1000
G1 X10 Y10 E1
;LAYER_CHANGE
SET_PRINT_STATS_INFO CURRENT_LAYER=2
G1 Z0.4 F1000
G1 X20 Y20 E2
)";

    TempPauseScanGCode file(gcode);
    GCodeLayerIndex index;
    REQUIRE(index.build_from_file(file.path()));
    REQUIRE(index.get_stats().pause_scan != nullptr);
    const auto& scan = *index.get_stats().pause_scan;
    REQUIRE(scan.layer_marks.size() == 2);
    CHECK(scan.layer_marks[0].layer == 1);
    CHECK(scan.layer_marks[1].layer == 2);
    CHECK(scan.layer_marks[1].byte_fraction > scan.layer_marks[0].byte_fraction);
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
