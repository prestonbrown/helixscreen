// SPDX-License-Identifier: GPL-3.0-or-later

// The mock's load cell probe calibration: Klipper's LOAD_CELL_CALIBRATE session and its
// console answers, on a four-channel bed sensor. HELIX_MOCK_PROBE_TYPE=load_cell_probe
// starts it uncalibrated; a persona with that probe ships calibrated.
// HELIX_MOCK_LOAD_CELL_TARE_LIST=1 holds one tare count per channel in the config.

#include "core/gcode_params.h"
#include "core/text_io.h"
#include "env_knobs.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cmath>
#include <cstdlib>

namespace {

constexpr long long kTareCounts = -334759;
constexpr double kCountsPerGram = 108.06172;
/// Four 24-bit channels, the range the printed percentages are of.
constexpr double kRangeCounts = 33554432.0;

double percent_of_range(long long counts) {
    return static_cast<double>(counts) / kRangeCounts * 100.0;
}

} // namespace

std::map<std::string, std::string> MoonrakerClientMock::Impl::load_cell_config_files() {
    const char* env = std::getenv("HELIX_MOCK_PROBE_TYPE");
    if (!env || std::string(env) != "load_cell_probe") {
        return {};
    }
    return {{"printer.cfg", "[printer]\nkinematics: corexy\n\n[load_cell_probe]\n"
                            "sensor_type: hx711s\nz_offset: 0.000\n"}};
}

bool MoonrakerClientMock::Impl::has_load_cell_probe() const {
    return mock_internal::mock_probe_type(printer_type_) == "load_cell_probe";
}

json MoonrakerClientMock::Impl::load_cell_status() const {
    const char* env = std::getenv("HELIX_MOCK_PROBE_TYPE");
    const bool shipped = !env || std::string(env) != "load_cell_probe";
    const bool calibrated = shipped || load_cell_counts_per_gram_ > 0.0;
    json tare = nullptr;
    if (helix::env_flag("HELIX_MOCK_LOAD_CELL_TARE_LIST")) {
        tare = json::array({-83000, -84000, -83500, -84259});
    } else if (calibrated) {
        tare = kTareCounts;
    }
    return {{"is_calibrated", calibrated},
            {"counts_per_gram", calibrated ? json(kCountsPerGram) : json(nullptr)},
            {"reference_tare_counts", tare}};
}

void MoonrakerClientMock::Impl::commit_load_cell(
    const std::map<std::string, std::string>& options) {
    const auto it = options.find("counts_per_gram");
    if (it == options.end()) {
        return;
    }
    load_cell_counts_per_gram_ = helix::text_io::parse_leading<double>(it->second).value_or(0.0);
    json settings = {{"counts_per_gram", load_cell_counts_per_gram_}};
    if (const auto tare = options.find("reference_tare_counts"); tare != options.end()) {
        settings["reference_tare_counts"] =
            helix::text_io::parse_leading<long long>(tare->second).value_or(0);
    }
    extra_config_settings_["load_cell_probe"] = settings;
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_load_cell(const std::string& gcode) {
    if (!has_load_cell_probe()) {
        return std::nullopt;
    }
    const std::string command = gcode.substr(0, gcode.find(' '));
    auto refuse = [&](const std::string& message) -> GcodeResult {
        dispatch_gcode_response("!! " + message);
        std::lock_guard<std::mutex> lock(gcode_error_mutex_);
        last_gcode_error_ = message;
        return 1;
    };
    if (command == "LOAD_CELL_CALIBRATE") {
        if (load_cell_session_) {
            return refuse("Already Calibrating a Load Cell. Use ABORT to quit.");
        }
        load_cell_session_ = true;
        load_cell_tared_ = false;
        load_cell_reading_ = 0.0;
        return 0;
    }
    if (!load_cell_session_) {
        return std::nullopt;
    }
    if (command == "TARE") {
        load_cell_tared_ = true;
        dispatch_gcode_response(fmt::format("// Load cell tare value: {:.2f}% ({})",
                                            percent_of_range(kTareCounts), kTareCounts));
    } else if (command == "CALIBRATE") {
        if (!load_cell_tared_) {
            return refuse("You must use TARE first.");
        }
        const double grams = helix::text_io::parse_leading<double>(
                                 helix::gcode::gcode_param_value(gcode, "GRAMS").value_or(""))
                                 .value_or(0.0);
        const long long delta = std::llround(grams * kCountsPerGram);
        const long long counts = kTareCounts - delta;
        load_cell_reading_ = kCountsPerGram;
        dispatch_gcode_response(fmt::format(
            "// Calibration value: {:.2f}% ({}), Counts/gram: {:.5f},             Total "
            "capacity: +/- {:.2f}Kg",
            percent_of_range(counts), counts, kCountsPerGram,
            kRangeCounts / kCountsPerGram / 1000.0));
        if (static_cast<double>(delta) < kRangeCounts / 100.0) {
            load_cell_reading_ = 0.0;
            return refuse("ERROR: Tare and Calibration readings are less than 1% different!");
        }
    } else if (command == "ACCEPT") {
        load_cell_session_ = false;
        if (load_cell_reading_ > 0.0) {
            stage_config_change("load_cell_probe", "counts_per_gram",
                                fmt::format("{:.5f}", load_cell_reading_));
            stage_config_change("load_cell_probe", "reference_tare_counts",
                                std::to_string(kTareCounts));
        }
    } else if (command == "ABORT") {
        load_cell_session_ = false;
    } else {
        return std::nullopt;
    }
    return 0;
}
