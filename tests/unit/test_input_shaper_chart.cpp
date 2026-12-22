// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_input_shaper_chart.cpp
 * @brief Unit tests for the Klipper shaper-calibration CSV parser
 *
 * parse_shaper_csv() supplies the frequency-response chart: frequency bins, the raw
 * PSD for the requested axis, and one filtered response curve per fitted shaper.
 */

#include "../../include/calibration_types.h"
#include "../../include/shaper_csv_parser.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
namespace fs = std::filesystem;

namespace {

/// RAII temp file that auto-deletes on destruction
struct TempCsvFile {
    std::string path;

    explicit TempCsvFile(const std::string& content) {
        path = (fs::temp_directory_path() / ("test_is_chart_" +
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

/// Header of a standard Klipper calibrate_shaper.py CSV (real format, no marker)
const char* kCsvHeader = "freq, psd_x, psd_y, psd_z, psd_xyz, zv(59.0), mzv(53.8), "
                         "ei(56.2), 2hump_ei(71.8), 3hump_ei(89.6)\n";

/// Realistic CSV content matching Klipper's calibrate_shaper.py output
const char* kRealisticCsv =
    "freq, psd_x, psd_y, psd_z, psd_xyz, zv(59.0), mzv(53.8), "
    "ei(56.2), 2hump_ei(71.8), 3hump_ei(89.6)\n"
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

} // anonymous namespace

TEST_CASE("CSV data populates frequency bins and raw PSD", "[input_shaper_chart]") {
    TempCsvFile csv(kRealisticCsv);
    auto csv_data = parse_shaper_csv(csv.path, 'X');

    REQUIRE(csv_data.frequencies.size() == 12);
    REQUIRE(csv_data.raw_psd.size() == csv_data.frequencies.size());

    SECTION("frequency values match CSV") {
        CHECK(csv_data.frequencies[0] == Catch::Approx(5.0f));
        CHECK(csv_data.frequencies[5] == Catch::Approx(30.0f));
        CHECK(csv_data.frequencies[11] == Catch::Approx(60.0f));
    }

    SECTION("PSD amplitude values match the psd_x column") {
        CHECK(csv_data.raw_psd[0] == Catch::Approx(1.234e-03f));
        CHECK(csv_data.raw_psd[7] == Catch::Approx(1.200e-01f));
        CHECK(csv_data.raw_psd[9] == Catch::Approx(3.500e-01f));
    }

    SECTION("the axis argument selects the PSD column") {
        // psd_y, not psd_x — reading the wrong column is a silent wrong chart,
        // not an error.
        auto y_data = parse_shaper_csv(csv.path, 'Y');
        REQUIRE(y_data.raw_psd.size() == 12);
        CHECK(y_data.raw_psd[0] == Catch::Approx(2.345e-03f));
        CHECK(y_data.raw_psd[9] == Catch::Approx(4.200e-01f));
        // The frequency bins are shared between axes.
        CHECK(y_data.frequencies == csv_data.frequencies);
    }
}

TEST_CASE("CSV data populates shaper curves", "[input_shaper_chart]") {
    TempCsvFile csv(kRealisticCsv);
    auto csv_data = parse_shaper_csv(csv.path, 'X');
    REQUIRE(csv_data.shaper_curves.size() == 5);

    const struct {
        const char* name;
        float frequency; // from the column header
    } rows[] = {
        {"zv", 59.0f}, {"mzv", 53.8f}, {"ei", 56.2f}, {"2hump_ei", 71.8f}, {"3hump_ei", 89.6f}};
    for (size_t i = 0; i < 5; ++i) {
        const auto& curve = csv_data.shaper_curves[i];
        INFO(rows[i].name);
        CHECK(curve.name == rows[i].name);
        CHECK(curve.frequency == Catch::Approx(rows[i].frequency));
        REQUIRE(curve.values.size() == csv_data.frequencies.size());
        // The CSV stores 0..1 transfer coefficients; the chart needs the shaped PSD,
        // which never exceeds the raw PSD it attenuates.
        for (size_t j = 0; j < curve.values.size(); ++j) {
            CHECK(curve.values[j] >= 0.0f);
            CHECK(curve.values[j] <= csv_data.raw_psd[j] + 1e-6f);
        }
    }
    // Row 9 (50 Hz): psd_x = 0.350, zv coefficient 0.380, mzv 0.285.
    CHECK(csv_data.shaper_curves[0].values[9] == Catch::Approx(0.380f * 0.350f));
    CHECK(csv_data.shaper_curves[1].values[9] == Catch::Approx(0.285f * 0.350f));

    // Older Klipper emits a bare "shapers:" separator column; it is not a shaper.
    TempCsvFile legacy("freq, psd_x, psd_y, psd_z, psd_xyz, shapers:, zv(59.0), mzv(53.8)\n"
                       "5.0, 1.0, 2.0, 3.0, 6.0, , 0.5, 0.4\n"
                       "10.0, 2.0, 3.0, 4.0, 9.0, , 0.6, 0.5\n");
    auto legacy_data = parse_shaper_csv(legacy.path, 'X');
    REQUIRE(legacy_data.shaper_curves.size() == 2);
    CHECK(legacy_data.shaper_curves[0].name == "zv");
    CHECK(legacy_data.shaper_curves[1].name == "mzv");
    CHECK(legacy_data.frequencies.size() == 2);
}

// Klipper reports a CSV path; when nothing readable comes back from it the UI says the
// chart is unavailable, and it decides that from `frequencies` alone.
TEST_CASE("Unusable CSV input produces no frequency data", "[input_shaper_chart]") {
    const struct {
        const char* name;
        const char* content; // nullptr: the path itself is the input
        const char* path;
        char axis;
        size_t named_curves; // a lone header still names its curves
    } rows[] = {
        // FIXED_TMP_OK: read-only input: the file does not exist
        {"nonexistent file", nullptr, "/tmp/nonexistent_chart_test.csv", 'X', 0},
        {"empty path", nullptr, "", 'X', 0},
        {"empty file", "", nullptr, 'X', 0},
        {"header only", kCsvHeader, nullptr, 'X', 5},
        {"no freq column", "time, accel_x, accel_y\n0.0, 1.0, 2.0\n0.1, 1.1, 2.1\n", nullptr, 'X',
         0},
        {"requested axis column missing", "freq, psd_x, zv(59.0)\n5.0, 1.0, 0.5\n", nullptr, 'Y',
         0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::optional<TempCsvFile> file;
        if (row.content) {
            file.emplace(row.content);
        }
        const auto data = parse_shaper_csv(file ? file->path : row.path, row.axis);
        CHECK(data.frequencies.empty());
        CHECK(data.raw_psd.empty());
        REQUIRE(data.shaper_curves.size() == row.named_curves);
        for (const auto& curve : data.shaper_curves) {
            CHECK_FALSE(curve.name.empty());
            CHECK(curve.values.empty());
        }
    }
}
