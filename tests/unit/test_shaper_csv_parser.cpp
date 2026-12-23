// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_shaper_csv_parser.cpp
 * @brief Unit tests for Klipper shaper CSV parser
 */

#include "../../include/shaper_csv_parser.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
namespace fs = std::filesystem;

// Test Helpers

namespace {

/// RAII temp file that auto-deletes on destruction
struct TempCsvFile {
    std::string path;

    explicit TempCsvFile(const std::string& content) {
        path = (fs::temp_directory_path() / ("test_shaper_csv_" +
                                             std::to_string(std::hash<std::string>{}(content) ^
                                                            reinterpret_cast<uintptr_t>(this)) +
                                             ".csv"))
                   .string();
        std::ofstream out(path);
        out << content;
    }

    ~TempCsvFile() {
        std::remove(path.c_str());
    }
};

/// Realistic CSV content matching Klipper's calibrate_shaper.py output (real format, no marker)
const char* kRealisticCsv =
    "freq, psd_x, psd_y, psd_z, psd_xyz, zv(59.0), mzv(53.8), ei(56.2), 2hump_ei(71.8), "
    "3hump_ei(89.6)\n"
    "5.0, 1.234e-03, 2.345e-03, 1.123e-03, 4.702e-03, 0.001, 0.001, 0.001, 0.000, 0.000\n"
    "10.0, 2.500e-03, 3.100e-03, 1.800e-03, 7.400e-03, 0.002, 0.002, 0.002, 0.001, 0.001\n"
    "15.0, 4.100e-03, 5.200e-03, 2.900e-03, 1.220e-02, 0.004, 0.003, 0.004, 0.002, 0.001\n"
    "20.0, 8.700e-03, 1.020e-02, 5.600e-03, 2.450e-02, 0.009, 0.007, 0.008, 0.004, 0.003\n"
    "25.0, 1.500e-02, 1.800e-02, 9.200e-03, 4.220e-02, 0.016, 0.012, 0.014, 0.008, 0.005\n"
    "30.0, 3.200e-02, 4.100e-02, 2.100e-02, 9.400e-02, 0.035, 0.026, 0.030, 0.017, 0.011\n"
    "35.0, 6.800e-02, 8.500e-02, 4.200e-02, 1.950e-01, 0.074, 0.055, 0.063, 0.036, 0.024\n"
    "40.0, 1.200e-01, 1.500e-01, 7.800e-02, 3.480e-01, 0.130, 0.098, 0.112, 0.065, 0.043\n"
    "45.0, 2.100e-01, 2.800e-01, 1.400e-01, 6.300e-01, 0.228, 0.171, 0.196, 0.113, 0.075\n"
    "50.0, 3.500e-01, 4.200e-01, 2.100e-01, 9.800e-01, 0.380, 0.285, 0.327, 0.189, 0.126\n"
    "55.0, 2.800e-01, 3.600e-01, 1.700e-01, 8.100e-01, 0.304, 0.228, 0.261, 0.151, 0.101\n"
    "60.0, 1.500e-01, 2.000e-01, 9.500e-02, 4.450e-01, 0.163, 0.122, 0.140, 0.081, 0.054\n";

/// CSV without shaper columns (raw PSD only)
const char* kRawPsdOnlyCsv = "freq, psd_x, psd_y, psd_z, psd_xyz\n"
                             "5.0, 1.234e-03, 2.345e-03, 1.123e-03, 4.702e-03\n"
                             "10.0, 2.500e-03, 3.100e-03, 1.800e-03, 7.400e-03\n"
                             "15.0, 4.100e-03, 5.200e-03, 2.900e-03, 1.220e-02\n";

} // anonymous namespace

// Tests

TEST_CASE("Valid CSV parse with all columns", "[shaper_csv]") {
    TempCsvFile csv(kRealisticCsv);
    auto data = parse_shaper_csv(csv.path, 'X');

    REQUIRE(data.frequencies.size() == 12);
    CHECK(data.frequencies[0] == Catch::Approx(5.0f));
    CHECK(data.frequencies[11] == Catch::Approx(60.0f));
    // The X axis reads the psd_x column.
    REQUIRE(data.raw_psd.size() == 12);
    CHECK(data.raw_psd[0] == Catch::Approx(1.234e-03f));
    CHECK(data.raw_psd[9] == Catch::Approx(3.500e-01f));

    struct Curve {
        const char* name;
        float frequency;
    };
    const Curve want[] = {
        {"zv", 59.0f}, {"mzv", 53.8f}, {"ei", 56.2f}, {"2hump_ei", 71.8f}, {"3hump_ei", 89.6f}};
    REQUIRE(data.shaper_curves.size() == 5);
    for (size_t i = 0; i < 5; ++i) {
        CAPTURE(want[i].name);
        CHECK(data.shaper_curves[i].name == want[i].name);
        CHECK(data.shaper_curves[i].frequency == Catch::Approx(want[i].frequency));
        CHECK(data.shaper_curves[i].values.size() == 12);
    }
    // A curve value is the column's transfer times the raw PSD.
    CHECK(data.shaper_curves[0].values[0] == Catch::Approx(0.001f * 1.234e-03f));
    CHECK(data.shaper_curves[1].values[9] == Catch::Approx(0.285f * 0.350f));

    // The Y axis reads psd_y.
    const auto y_data = parse_shaper_csv(csv.path, 'Y');
    REQUIRE(y_data.raw_psd.size() == 12);
    CHECK(y_data.raw_psd[0] == Catch::Approx(2.345e-03f));
}

TEST_CASE("shaper CSV: odd files", "[shaper_csv]") {
    struct Row {
        const char* name;
        const char* content; // nullptr: no such file
        size_t rows;
        size_t curves;
    };
    const Row rows[] = {
        {"missing", nullptr, 0, 0},
        {"empty", "", 0, 0},
        {"header only", "freq, psd_x, psd_y, psd_z, psd_xyz, zv(59.0), mzv(53.8)\n", 0, 2},
        {"no shaper columns", kRawPsdOnlyCsv, 3, 0},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        TempCsvFile csv(r.content ? r.content : "");
        // FIXED_TMP_OK: read-only input: the file does not exist
        const std::string path = r.content ? csv.path : "/tmp/nonexistent_shaper_csv_test.csv";
        const auto data = parse_shaper_csv(path, 'X');
        CHECK(data.frequencies.size() == r.rows);
        CHECK(data.raw_psd.size() == r.rows);
        REQUIRE(data.shaper_curves.size() == r.curves);
        for (const auto& curve : data.shaper_curves) {
            CHECK(curve.values.empty());
        }
    }
}

// Resonance CSV (TEST_RESONANCES OUTPUT=resonances)

TEST_CASE("resonance CSV: columns, errors and the in-plane curve", "[shaper_csv][belt]") {
    using E = ResonanceCsvError;
    struct Row {
        const char* name;
        const char* content; // nullptr: no such file
        ResonanceCsvError error;
        BeltCurve xyz;      // psd_xyz
        BeltCurve in_plane; // psd_x + psd_y on the same bins
    };
    const Row rows[] = {
        {"mainline columns",
         "freq,psd_x,psd_y,psd_z,psd_xyz\n10,1,2,3,6\n11,4,5,1,10\n12,0.5,0.5,9,10\n",
         E::NONE,
         {{10.0f, 6.0f}, {11.0f, 10.0f}, {12.0f, 10.0f}},
         {{10.0f, 3.0f}, {11.0f, 9.0f}, {12.0f, 1.0f}}},
        {"Kalico's extra column",
         "freq,psd_x,psd_y,psd_z,psd_xyz,accel_per_hz\n5.0,1.0e+01,2.0e+01,3.0e+00,3.3e+01,60.0\n",
         E::NONE,
         {{5.0f, 33.0f}},
         {{5.0f, 30.0f}}},
        {"truncated last row",
         "freq,psd_x,psd_y,psd_z,psd_xyz\n5.0,1,2,3,6\n5.8,1,2\n",
         E::NONE,
         {{5.0f, 6.0f}},
         {{5.0f, 3.0f}}},
        {"no psd_x or psd_y",
         "freq,psd_xyz\n5.0,6\n6.0,7\n",
         E::NONE,
         {{5.0f, 6.0f}, {6.0f, 7.0f}},
         {}},
        {"per-chip columns are not guessed",
         "freq,adxl345,adxl345_hotend\n5.0,10,20\n",
         E::MULTI_CHIP,
         {},
         {}},
        {"missing file", nullptr, E::MISSING, {}, {}},
        {"header only", "freq,psd_x,psd_y,psd_z,psd_xyz\n", E::EMPTY, {}, {}},
        {"no psd_xyz column", "freq,psd_x,psd_y\n5.0,1,2\n", E::NO_PSD_COLUMN, {}, {}},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        TempCsvFile csv(r.content ? r.content : "");
        // FIXED_TMP_OK: read-only input: the file does not exist
        const std::string path = r.content ? csv.path : "/tmp/helix-no-such-resonances.csv";
        const auto d = parse_resonance_csv(path);
        CHECK(d.error == r.error);
        CHECK(d.curve == r.xyz);
        CHECK(d.in_plane == r.in_plane);
    }
}
