// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_ring_print.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Catch::Approx;

namespace {

const std::string kHeader = "; helix-skew-ring size=92 nozzle=0.4 first_layer=0.2 layer=0.2 "
                            "line_width=0.4 height=7 layers=35 seconds=90 filament_mm=12.5\n";
constexpr const char* kRingStart = "; ring starts";

skew_ring::PrintJob job_on(float x_min, float x_max, float y_min, float y_max) {
    skew_ring::PrintJob job;
    job.bed = {x_min, x_max, y_min, y_max};
    return job;
}

std::vector<std::string> assemble(const std::string& moves, const skew_ring::PrintJob& job) {
    const std::string text = kHeader + kRingStart + "\n" + moves;
    std::vector<std::string> out;
    REQUIRE(skew_ring::assemble(skew_ring::lines_of_text(text), job,
                                [&out](std::string_view l) { out.emplace_back(l); }));
    return out;
}

/// The lines assembled from the toolpath's own moves.
std::vector<std::string> ring_lines(const std::string& moves, const skew_ring::PrintJob& job) {
    const auto all = assemble(moves, job);
    const auto from = std::find(all.begin(), all.end(), kRingStart);
    REQUIRE(from != all.end());
    const auto count = std::count(moves.begin(), moves.end(), '\n');
    return {from + 1, from + 1 + std::min<std::ptrdiff_t>(count, all.end() - from - 1)};
}

std::ptrdiff_t index_of(const std::vector<std::string>& lines, const std::string& wanted) {
    const auto it = std::find(lines.begin(), lines.end(), wanted);
    return it == lines.end() ? -1 : it - lines.begin();
}

std::optional<double> word(const std::string& line, char letter) {
    std::istringstream in(line);
    std::string w;
    in >> w;
    while (in >> w) {
        if (w[0] == letter) {
            return std::stod(w.substr(1));
        }
    }
    return std::nullopt;
}

bool has_prime(const std::vector<std::string>& lines) {
    // The prime line is the only extrusion ahead of the ring.
    const auto end = std::find(lines.begin(), lines.end(), kRingStart);
    return std::any_of(lines.begin(), end, [](const std::string& l) {
        return l.rfind("G1 ", 0) == 0 && word(l, 'E').value_or(0.0) > 0.0;
    });
}

} // namespace

TEST_CASE("the skew ring is moved to the middle of an off-origin bed", "[calibration][skew_ring]") {
    const auto out = ring_lines("G1 X-10 Y20 F6000\n"
                                "G1 X10 E0.5\n"
                                "G1 Y-20 E1\n"
                                "G1 Z.4\n"
                                "M106 S127\n",
                                job_on(-20, 280, 10, 250));
    REQUIRE(out.size() == 5);
    CHECK(word(out[0], 'X') == Approx(120));
    CHECK(word(out[0], 'Y') == Approx(150));
    CHECK(word(out[1], 'X') == Approx(140));
    CHECK_FALSE(word(out[1], 'Y'));
    CHECK(word(out[2], 'Y') == Approx(110));
    CHECK_FALSE(word(out[2], 'X'));
    CHECK(word(out[2], 'E') == Approx(1));
    CHECK(word(out[3], 'Z') == Approx(0.4));
    CHECK_FALSE(word(out[3], 'X'));
    CHECK(out[4] == "M106 S127");
}

TEST_CASE("the skew ring slows only the moves over the flow limit", "[calibration][skew_ring]") {
    auto job = job_on(0, 250, 0, 250);
    job.max_flow_mm3_s = 5.0f;
    // E per mm of travel 0.05 is 0.12 mm3, so 5 mm3/s allows 2494 mm/min.
    const auto out = ring_lines("G1 X0 Y0 F21000\n"
                                "G1 F6000\n"
                                "G1 X10 E0.5\n"
                                "G1 Y10 E0.5\n"
                                "G1 X20 E0.02\n"
                                "G1 E-0.8 F1800\n"
                                "G1 X30 F21000\n"
                                "G1 E0.8 F1800\n"
                                "G1 X40 E0.5 F1200\n"
                                "G1 X50 E0.5 F6000\n"
                                "G1 X60 E-0.8\n",
                                job);
    REQUIRE(out.size() == 11);
    CHECK(word(out[0], 'F') == Approx(21000));
    const auto limited = word(out[2], 'F');
    REQUIRE(limited);
    CHECK(*limited == Approx(2494).margin(1));
    CHECK_FALSE(word(out[3], 'F'));           // still over, the printer already holds the limit
    CHECK(word(out[4], 'F') == Approx(6000)); // a thin move gets the file's speed back
    CHECK(out[5] == "G1 E-0.80000 F1800");
    CHECK(word(out[6], 'F') == Approx(21000));
    CHECK(out[7] == "G1 E0.80000 F1800");
    CHECK(word(out[8], 'F') == Approx(1200));
    CHECK(word(out[9], 'F') == Approx(*limited));
    CHECK(word(out[10], 'F') == Approx(6000)); // a wipe keeps its own speed

    job.max_flow_mm3_s = 0.0f;
    const auto unlimited = ring_lines("G1 X0 Y0 F6000\nG1 X10 E0.5\n", job);
    CHECK_FALSE(word(unlimited[1], 'F'));
}

TEST_CASE("the skew ring clears skew correction only on a printer that has it",
          "[calibration][skew_ring]") {
    auto job = job_on(0, 250, 0, 250);
    job.machine.macros.start = "PRINT_START";
    const std::string moves = "G1 X0 Y0 F6000\n";
    CHECK(index_of(assemble(moves, job), "SET_SKEW CLEAR=1") == -1);

    job.clear_skew = true;
    const auto out = assemble(moves, job);
    const auto clear = index_of(out, "SET_SKEW CLEAR=1");
    CHECK(clear > index_of(out, "PRINT_START")); // the macro may load a profile
    CHECK(clear < index_of(out, kRingStart));
}

TEST_CASE("the skew ring primes only where the line misses the ring", "[calibration][skew_ring]") {
    const std::string moves = "G1 E-0.8 F1800\nG1 X0 Y0 F6000\nG1 E0.8 F1800\nG1 E-0.8 F1800\n";

    const auto roomy = assemble(moves, job_on(0, 250, 0, 250));
    CHECK(has_prime(roomy));
    // The prime line's retraction stands in for the toolpath's opening one.
    const auto from = index_of(roomy, kRingStart);
    REQUIRE(from >= 0);
    CHECK(word(roomy[from + 1], 'X') == Approx(125));
    CHECK(roomy[from + 2] == "G1 E0.80000 F1800");
    CHECK(roomy[from + 3] == "G1 E-0.80000 F1800");

    const auto tight = assemble(moves, job_on(0, 110, 0, 110));
    CHECK_FALSE(has_prime(tight));
    const auto start = index_of(tight, kRingStart);
    REQUIRE(start >= 0);
    CHECK(tight[start + 1] == "G1 E-0.80000 F1800");
    // Lifted before the travel to the ring, wherever the start left the nozzle.
    CHECK(index_of(tight, "G1 Z5 F600") >= 0);
    CHECK(index_of(tight, "G1 Z5 F600") < start);
}

TEST_CASE("the skew ring file opens and ends as this printer does", "[calibration][skew_ring]") {
    auto job = job_on(0, 250, 0, 250);
    job.machine.macros.end = "PRINT_END";
    job.machine.nozzle_temp = 235;
    const auto out = assemble("G1 X0 Y0 F6000\n", job);
    CHECK(index_of(out, "; first_layer_temperature = 235") >= 0);
    CHECK(index_of(out, "; estimated printing time (normal mode) = 1m 30s") >= 0);
    CHECK(index_of(out, "G28") >= 0);
    CHECK(index_of(out, "G28") < index_of(out, kRingStart));
    CHECK(index_of(out, "PRINT_END") > index_of(out, kRingStart));
    CHECK(index_of(out, "M84") == -1); // a heavy bed slides down with its motors off
}

TEST_CASE("the skew ring changes filament before the ring and at the markings",
          "[calibration][skew_ring]") {
    const std::string moves = "M106 S128\n"
                              "G1 X1 Y2 Z6 F9000\n"
                              "G1 X5 E0.1 F3000\n"
                              "; marks\n"
                              "G1 X7 E0.1\n";
    auto job = job_on(0, 250, 0, 250);
    job.machine.nozzle_temp = 215;

    SECTION("nothing is changed unless asked") {
        const auto out = assemble(moves, job);
        CHECK(std::none_of(out.begin(), out.end(), [](const std::string& l) {
            return (l[0] == 'T' && l.size() == 2) || l == "; marks";
        }));
    }
    SECTION("the ring's filament is loaded hot, before the prime line") {
        job.filament_tool = 3;
        const auto out = assemble(moves, job);
        const auto change = index_of(out, "T3");
        REQUIRE(change > 0);
        const auto hot = std::find_if(out.begin(), out.end(), [](const std::string& l) {
            return l.rfind("TEMPERATURE_WAIT", 0) == 0;
        });
        CHECK(hot < out.begin() + change);
        CHECK(std::none_of(out.begin(), out.begin() + change,
                           [](const std::string& l) { return word(l, 'E').value_or(0) > 0; }));
        CHECK(std::count(out.begin(), out.end(), "T3") == 1);
    }
    SECTION("the end of the file says what each tool uses") {
        // A filament box reads only the last megabyte, and starts nothing it cannot map.
        job.filament_tool = 2;
        const auto ring_only = assemble(moves, job);
        CHECK(index_of(ring_only, "; filament used [mm] = 0.00, 0.00, 0.20") > 0);
        job.marks_tool = 0;
        const auto both = assemble(moves, job);
        CHECK(index_of(both, "; filament used [mm] = 0.10, 0.00, 0.10") >
              static_cast<long>(both.size()) - 10);
        CHECK(index_of(both, "; nozzle_temperature = 215,215,215") > 0);
        CHECK(std::count_if(both.begin(), both.end(), [](const std::string& l) {
                  return l.rfind("; filament used [mm]", 0) == 0;
              }) == 1);
    }
    SECTION("the markings' filament, off the ring and back to the same point") {
        job.marks_tool = 1;
        const auto out = assemble(moves, job);
        const auto change = index_of(out, "T1");
        REQUIRE(change > 0);
        CHECK(out[change - 1] == "G1 Z16.000 F600");
        const auto fan = std::find(out.begin() + change, out.end(), "M106 S128");
        REQUIRE(out.end() - fan > 4);
        CHECK(fan[1] == "G1 Z16.000 F600");
        CHECK(fan[2] == "G1 X130.000 Y127.000 F9000");
        CHECK(fan[3] == "G1 Z6.000 F600");
        CHECK(fan[4] == "G1 X132.000 E0.10000 F3000"); // at the file's own speed again
    }
}

TEST_CASE("the skew ring keeps to an acceleration its first layer holds at",
          "[calibration][skew_ring]") {
    // The first layer is 0.2 mm; travel lifts over it before the second one starts.
    const std::string moves = "G1 X0 Y0 Z.2 F9000\n"
                              "G1 X5 E0.1 F3000\n"
                              "G1 Z.6\n"
                              "G1 X0 Y0\n"
                              "G1 Z.2\n"
                              "G1 X6 E0.1\n"
                              "G1 Z.4\n"
                              "G1 X7 E0.1\n";
    auto job = job_on(0, 250, 0, 250);
    const auto accels = [&] {
        std::vector<std::string> found;
        for (const auto& l : assemble(moves, job)) {
            if (l.rfind("SET_VELOCITY_LIMIT", 0) == 0) {
                found.push_back(l);
            } else if (word(l, 'E').value_or(0) > 0 && l.rfind("G1 X", 0) == 0) {
                found.push_back("line");
            }
        }
        return found;
    };
    const std::string slow = "SET_VELOCITY_LIMIT ACCEL=500";
    const std::string rest = "SET_VELOCITY_LIMIT ACCEL=3000";

    CHECK(accels() == std::vector<std::string>{slow, "line", "line", "line", rest, "line"});
    job.max_accel_mm_s2 = 30000;
    CHECK(accels() == std::vector<std::string>{slow, "line", "line", "line", rest, "line",
                                               "SET_VELOCITY_LIMIT ACCEL=30000"});
    job.max_accel_mm_s2 = 1500; // never faster than the printer
    CHECK(accels() == std::vector<std::string>{slow, "line", "line", "line",
                                               "SET_VELOCITY_LIMIT ACCEL=1500", "line",
                                               "SET_VELOCITY_LIMIT ACCEL=1500"});
}

TEST_CASE("the skew ring names its outline before the start macro meshes the bed",
          "[calibration][skew_ring]") {
    auto job = job_on(0, 250, 0, 250);
    job.machine.macros.start = "PRINT_START";
    const std::string moves = "G1 X0 Y0 F6000\n";
    const auto defined = [&] {
        const auto out = assemble(moves, job);
        const auto it = std::find_if(out.begin(), out.end(), [](const std::string& l) {
            return l.rfind("EXCLUDE_OBJECT_DEFINE", 0) == 0;
        });
        return it == out.end() ? -1 : it - out.begin();
    };
    CHECK(defined() == -1); // unknown to a printer without the section

    job.define_object = true;
    const auto out = assemble(moves, job);
    REQUIRE(defined() >= 0);
    CHECK(defined() < index_of(out, "PRINT_START"));
    CHECK(out[defined()] == "EXCLUDE_OBJECT_DEFINE NAME=skew_ring CENTER=125.0,125.0 "
                            "POLYGON=[[73.0,73.0],[177.0,73.0],[177.0,177.0],[73.0,177.0]]");
}

TEST_CASE("the skew ring does not wait for a bed that overshot to cool",
          "[calibration][skew_ring]") {
    auto job = job_on(0, 250, 0, 250);
    job.machine.macros.start = "PRINT_START";
    job.machine.bed_temp = 60;
    const auto out = assemble("G1 X0 Y0 F6000\n", job);
    CHECK(index_of(out, "M190 S60") == -1);
    CHECK(index_of(out, "TEMPERATURE_WAIT SENSOR=heater_bed MINIMUM=58") >
          index_of(out, "PRINT_START"));
}

TEST_CASE("the skew ring refuses a toolpath it cannot place", "[calibration][skew_ring]") {
    std::vector<std::string> out;
    const auto sink = [&out](std::string_view l) { out.emplace_back(l); };
    const std::string no_header = "G1 X0 Y0\n";
    CHECK_FALSE(
        skew_ring::assemble(skew_ring::lines_of_text(no_header), job_on(0, 250, 0, 250), sink));
    CHECK_FALSE(
        skew_ring::assemble(skew_ring::lines_of_text(kHeader), job_on(0, 100, 0, 250), sink));
    CHECK_FALSE(skew_ring::assemble(skew_ring::lines_of_file("assets/skew_ring/none.gcode.gz"),
                                    job_on(0, 250, 0, 250), sink));
    CHECK(out.empty());
}

TEST_CASE("the skew ring picks a shipped nozzle or none", "[calibration][skew_ring]") {
    const auto file = [](float nozzle, int ring) {
        return skew_ring::toolpath_asset(nozzle, ring).value_or("");
    };
    CHECK(file(0.4f, 112) == "assets/skew_ring/ring_112_n04.gcode.gz");
    CHECK(file(0.6f, 92) == "assets/skew_ring/ring_92_n06.gcode.gz");
    CHECK(file(0.44f, 112) == file(0.4f, 112));
    CHECK(file(0.46f, 112).empty());
    CHECK(file(0.5f, 112).empty());
    CHECK(file(0.8f, 112).empty());
    CHECK(file(0.4f, 140).empty());
}

TEST_CASE("the skew ring's upload is a tuner's own print", "[calibration][skew_ring]") {
    CHECK(tuning::is_tuner_print(skew_ring::upload_filename()));
}

TEST_CASE("every shipped skew ring toolpath is whole, centered and the right size",
          "[calibration][skew_ring]") {
    for (const int ring : skew_ring::kRingSizesMm) {
        for (const float nozzle : {0.4f, 0.6f}) {
            const auto path = skew_ring::toolpath_asset(nozzle, ring);
            REQUIRE(path);
            INFO(*path);
            std::optional<skew_ring::ToolpathInfo> info;
            double x = 0, y = 0, x_min = 1e9, x_max = -1e9, y_min = 1e9, y_max = -1e9;
            size_t foreign = 0;
            size_t marks = 0;
            double body_top = 0, marks_bottom = 1e9, z = 0;
            const auto read = skew_ring::lines_of_file(*path)([&](std::string_view view) {
                if (!info) {
                    info = skew_ring::parse_toolpath_info(view);
                    return;
                }
                if (view == "; marks") {
                    ++marks;
                    return;
                }
                if (view.substr(0, 3) != "G1 ") {
                    foreign += view.substr(0, 3) != "M10";
                    return;
                }
                const std::string line(view);
                const auto nx = word(line, 'X');
                const auto ny = word(line, 'Y');
                z = word(line, 'Z').value_or(z);
                if (word(line, 'E').value_or(0) > 0 && (nx || ny)) {
                    if (marks == 0) {
                        body_top = std::max(body_top, z);
                    } else {
                        marks_bottom = std::min(marks_bottom, z);
                    }
                    for (const double px : {x, nx.value_or(x)}) {
                        x_min = std::min(x_min, px);
                        x_max = std::max(x_max, px);
                    }
                    for (const double py : {y, ny.value_or(y)}) {
                        y_min = std::min(y_min, py);
                        y_max = std::max(y_max, py);
                    }
                }
                x = nx.value_or(x);
                y = ny.value_or(y);
            });
            REQUIRE(read);
            REQUIRE(info);
            CHECK(foreign == 0);
            CHECK(marks == 1);
            // The body is 6 mm, to within half a layer; only the markings are above it.
            CHECK(body_top == Approx(6.0).margin(info->layer_mm / 2));
            CHECK(marks_bottom == Approx(body_top + info->layer_mm).margin(0.001));
            CHECK(info->ring_mm == ring);
            CHECK(info->nozzle_mm == Approx(nozzle));
            // Line centers sit half a line inside the model, tabs included.
            const double outline = ring + 12;
            CHECK(x_max - x_min + info->line_width_mm == Approx(outline).margin(0.3));
            CHECK(y_max - y_min + info->line_width_mm == Approx(outline).margin(0.3));
            CHECK((x_min + x_max) / 2 == Approx(0).margin(0.05));
            CHECK((y_min + y_max) / 2 == Approx(0).margin(0.05));
        }
    }
}
