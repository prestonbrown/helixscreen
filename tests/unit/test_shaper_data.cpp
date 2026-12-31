// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_frequency_response_chart.h"
#include "ui_shaper_sweep_chart.h"

#include "../../include/shaper_csv_parser.h"
#include "../../include/shaper_response.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/sweep_preview_fakes.h"
#include "core/update_queue.h"
#include "klipper_config_editor.h"
#include "shaper_selection.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
using namespace helix::calibration::test;
using helix::calibration::SelectedShaper;
using helix::calibration::shaper_config_edits;
using helix::system::ConfigEdit;
using helix::ui::ShaperSweepChart;
namespace fs = std::filesystem;

namespace {

/// The chart's only series: the first one added.
constexpr int kSeries = 0;

/// Equal element for element, NaN matching NaN.
bool same_curve(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (!(a[i] == b[i] || (std::isnan(a[i]) && std::isnan(b[i])))) {
            return false;
        }
    }
    return true;
}

struct ShaperSweepChartFixture : LVGLTestFixture {
    SourceLog log;
    ShaperSweepChart chart;
    lv_obj_t* host = nullptr;
    std::vector<bool> curve_events;

    ShaperSweepChartFixture() {
        host = lv_obj_create(test_screen());
        lv_obj_set_size(host, 600, 300);
        chart.set_source_factory(manual_factory(log));
        chart.set_on_curve_changed([this](bool has) { curve_events.push_back(has); });
    }
    ~ShaperSweepChartFixture() override {
        chart.destroy();
    }

    static LiveSweepTarget target(SweepPlan plan = {5.0f, 60.0f, 1.0f}) {
        // FIXED_TMP_OK: read-only input: nothing listens at this socket
        return LiveSweepTarget{"/tmp/k.sock", "adxl345", plan};
    }

    /// Play a sweep's samples, console hints leading by 1.5 s, until `until_s`.
    void play(SweepSynth& synth, const SweepPlan& plan, double until_s) {
        while (synth.time_s() < until_s) {
            const double t = synth.time_s();
            const double f = plan.freq_start_hz + plan.hz_per_sec * (t + 1.5 - 1.7);
            if (f >= plan.freq_start_hz) {
                chart.on_progress(ShaperCalibrationPhase::Sweeping,
                                  std::floor(std::min(static_cast<float>(f), plan.freq_end_hz)));
            }
            AccelBatch batch;
            batch.samples = synth.next(300);
            if (log.last != nullptr) {
                log.last->push(batch);
            }
            helix::ui::UpdateQueue::instance().drain();
        }
    }

    static SweepSynth synth_for(SweepPlan plan) {
        SweepSynthSpec spec;
        spec.plan = plan;
        spec.drive_start_s = 1.7;
        return SweepSynth(spec, [](float f) {
            const float d = (f - 30.0f) / 4.0f;
            const float level = 600.0f * std::sqrt(0.05f + 1.0f / (1.0f + d * d));
            return std::array<float, 3>{level, 0.5f * level, 0.1f * level};
        });
    }

    /// The 0-200 Hz layout as the chart stores it: STANDARD holds 200 points,
    /// so the 201-slot grid is point-picked the way set_data documents
    /// (first and last kept, slot i from source i * (n - 1) / (max - 1)).
    [[nodiscard]] std::vector<float> as_stored(const std::vector<float>& layout) const {
        const size_t max_points = ui_frequency_response_chart_get_max_points(chart.chart());
        if (max_points == 0 || layout.size() <= max_points) {
            return layout;
        }
        std::vector<float> out(max_points);
        for (size_t i = 0; i < max_points; ++i) {
            const size_t src = i == max_points - 1 ? layout.size() - 1
                                                   : i * (layout.size() - 1) / (max_points - 1);
            out[i] = layout[src];
        }
        return out;
    }

    [[nodiscard]] std::vector<float> amps() const {
        return ui_frequency_response_chart_get_series_amplitudes(chart.chart(), kSeries);
    }
};

} // namespace

TEST_CASE_METHOD(ShaperSweepChartFixture, "ShaperSweepChart lays the points on its 0-200 Hz axis",
                 "[input_shaper][preview]") {
    const SweepPlan plan{5.0f, 60.0f, 1.0f};
    REQUIRE(chart.begin(host, target(plan)));
    auto synth = synth_for(plan);
    play(synth, plan, 1.7 + 55.0 + 2.0);

    const auto& points = chart.preview().points();
    REQUIRE(points.size() == 56);
    // Slot i of the 0-200 Hz grid is i Hz: NaN outside the sweep, else that
    // point's three directions summed, weighted as Klipper does.
    std::vector<float> layout(201, NAN);
    float max_amp = 0.0f;
    for (size_t i = 5; i <= 60; ++i) {
        const SweepPoint& p = points[i - 5];
        REQUIRE(p.freq_hz == static_cast<float>(i));
        REQUIRE(p.clean);
        layout[i] = p.psd_xyz() * helix::calibration::shaper_power_weight(p.freq_hz);
        max_amp = std::max(max_amp, layout[i]);
    }
    CHECK(same_curve(amps(), as_stored(layout)));
    const auto amp_range = ui_frequency_response_chart_get_amplitude_range(chart.chart());
    CHECK(amp_range.first == 0.0f);
    CHECK(amp_range.second == max_amp * helix::ui::kShaperChartHeadroom);
    CHECK(curve_events == std::vector<bool>{true});
    CHECK(chart.has_curve());
}

TEST_CASE_METHOD(ShaperSweepChartFixture,
                 "ShaperSweepChart finishes on Analyzing, then takes the CSV curve",
                 "[input_shaper][preview]") {
    const SweepPlan plan{5.0f, 135.0f, 1.0f};
    REQUIRE(chart.begin(host, target(plan)));
    auto synth = synth_for(plan);
    play(synth, plan, 20.0);
    REQUIRE(log.created == 1);
    REQUIRE(chart.preview().state() == LiveSweepPreview::State::STREAMING);
    chart.on_progress(ShaperCalibrationPhase::Analyzing, 0.0f);
    CHECK(chart.preview().state() == LiveSweepPreview::State::STREAMING);
    play(synth, plan, 23.0);
    CHECK(chart.preview().state() == LiveSweepPreview::State::DONE);
    CHECK(log.stopped == 1);

    chart.show_curve({{5.0f, 1.0f}, {6.0f, 4.0f}});
    CHECK(amps() == std::vector<float>{1.0f, 4.0f});
    const auto amp_range = ui_frequency_response_chart_get_amplitude_range(chart.chart());
    CHECK(amp_range.first == 0.0f);
    CHECK(amp_range.second == Catch::Approx(4.4f));
    CHECK(chart.has_curve());
    chart.stop();
    CHECK(amps() == std::vector<float>{1.0f, 4.0f});
}

TEST_CASE_METHOD(ShaperSweepChartFixture,
                 "ShaperSweepChart keeps the last curve until the next axis draws",
                 "[input_shaper][preview]") {
    const SweepPlan plan{5.0f, 135.0f, 1.0f};
    REQUIRE(chart.begin(host, target(plan)));
    auto synth = synth_for(plan);
    play(synth, plan, 20.0);
    REQUIRE(curve_events == std::vector<bool>{true});
    chart.show_curve({{5.0f, 1.0f}, {6.0f, 4.0f}});

    // Y arms: X's curve stays up, never blank, until Y's first points.
    REQUIRE(chart.begin(host, target(plan)));
    CHECK(curve_events == std::vector<bool>{true});
    CHECK(chart.has_curve());
    CHECK(amps() == std::vector<float>{1.0f, 4.0f});
    auto second = synth_for(plan);
    play(second, plan, 1.5); // the drive has not started: nothing finite
    CHECK(amps() == std::vector<float>{1.0f, 4.0f});
    play(second, plan, 20.0);
    CHECK(log.created == 2);
    CHECK(curve_events == std::vector<bool>{true});
    CHECK(amps().size() > 2);

    const auto drawn = amps();
    chart.stop();
    CHECK(same_curve(amps(), drawn));

    chart.clear();
    CHECK(curve_events == std::vector<bool>{true, false});
    CHECK_FALSE(chart.has_curve());
    CHECK(log.stopped == 2);

    lv_obj_t* other = lv_obj_create(test_screen());
    lv_obj_set_size(other, 400, 200);
    chart.destroy();
    CHECK(chart.chart() == nullptr);
    REQUIRE(chart.begin(other, target(plan)));
    REQUIRE(chart.chart() != nullptr);
    CHECK(lv_obj_get_parent(ui_frequency_response_chart_get_obj(chart.chart())) == other);
}

TEST_CASE_METHOD(ShaperSweepChartFixture, "ShaperSweepChart can span its axis over the sweep",
                 "[input_shaper][preview][calibration_live]") {
    const SweepPlan plan{5.0f, 60.0f, 1.0f};
    chart.set_axis_follows_sweep(true);
    REQUIRE(chart.begin(host, target(plan)));
    const auto range = ui_frequency_response_chart_get_freq_range(chart.chart());
    CHECK(range.first == plan.freq_start_hz);
    CHECK(range.second == plan.freq_end_hz);

    chart.set_axis_follows_sweep(false);
    REQUIRE(chart.begin(host, target(plan)));
    CHECK(ui_frequency_response_chart_get_freq_range(chart.chart()).second ==
          helix::ui::kShaperChartMaxHz);
}

namespace {

SelectedShaper make_shaper(const std::string& type, float freq) {
    SelectedShaper s;
    s.type = type;
    s.frequency = freq;
    return s;
}

/// Value written for @p key, or "<absent>" when no edit touches it.
std::string edited_value(const std::vector<ConfigEdit>& edits, const std::string& key) {
    for (const auto& e : edits) {
        if (e.key == key)
            return e.value;
    }
    return "<absent>";
}

} // namespace

TEST_CASE("shaper_config_edits writes only valid axes, to one decimal",
          "[input_shaper][config_edits]") {
    constexpr const char* kNone = "<absent>";
    struct Row {
        const char* name;
        const char* x_type;
        float x_freq;
        const char* y_type;
        float y_freq;
        const char* type_x;
        const char* freq_x;
        const char* type_y;
        const char* freq_y;
    };
    const Row rows[] = {
        {"X only", "mzv", 47.4f, "", 0.0f, "mzv", "47.4", kNone, kNone},
        {"Y only", "", 0.0f, "2hump_ei", 61.2f, kNone, kNone, "2hump_ei", "61.2"},
        {"neither", "", 0.0f, "", 0.0f, kNone, kNone, kNone, kNone},
        // 0 Hz would be written as a real config value and wedge Klipper.
        {"type without frequency", "mzv", 0.0f, "ei", 0.0f, kNone, kNone, kNone, kNone},
        {"frequency without type", "", 47.4f, "", 35.0f, kNone, kNone, kNone, kNone},
        {"whole number keeps .0", "mzv", 32.0f, "", 0.0f, "mzv", "32.0", kNone, kNone},
        {"rounds down", "mzv", 47.449f, "", 0.0f, "mzv", "47.4", kNone, kNone},
        {"rounds up", "mzv", 47.46f, "", 0.0f, "mzv", "47.5", kNone, kNone},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto edits =
            shaper_config_edits(make_shaper(r.x_type, r.x_freq), make_shaper(r.y_type, r.y_freq));
        size_t written = 0;
        for (const auto& [key, want] :
             {std::pair{"shaper_type_x", r.type_x}, std::pair{"shaper_freq_x", r.freq_x},
              std::pair{"shaper_type_y", r.type_y}, std::pair{"shaper_freq_y", r.freq_y}}) {
            CAPTURE(key);
            CHECK(edited_value(edits, key) == want);
            written += std::string(want) != kNone;
        }
        CHECK(edits.size() == written);
    }
}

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
    "50.0, 3.500e-01, 4.200e-01, 2.100e-01, 9.800e-01, 0.380, 0.285, 0.327, 0.189, 0.126\n"
    "60.0, 1.500e-01, 2.000e-01, 9.500e-02, 4.450e-01, 0.163, 0.122, 0.140, 0.081, 0.054\n";

} // anonymous namespace

// Tests

TEST_CASE("Valid CSV parse with all columns", "[shaper_csv]") {
    TempCsvFile csv(kRealisticCsv);
    auto data = parse_shaper_csv(csv.path, 'X');

    REQUIRE(data.frequencies.size() == 3);
    CHECK(data.frequencies[0] == Catch::Approx(5.0f));
    CHECK(data.frequencies[2] == Catch::Approx(60.0f));
    // Both axes read psd_xyz, the column Klipper fits its shapers to.
    REQUIRE(data.raw_psd.size() == 3);
    CHECK(data.raw_psd[0] == Catch::Approx(4.702e-03f));
    CHECK(data.raw_psd[1] == Catch::Approx(9.800e-01f));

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
        CHECK(data.shaper_curves[i].values.size() == 3);
    }
    // A curve value is the column's transfer times the raw PSD.
    CHECK(data.shaper_curves[0].values[0] == Catch::Approx(0.001f * 4.702e-03f));
    CHECK(data.shaper_curves[1].values[1] == Catch::Approx(0.285f * 0.980f));

    const auto y_data = parse_shaper_csv(csv.path, 'Y');
    REQUIRE(y_data.raw_psd.size() == 3);
    CHECK(y_data.raw_psd[0] == Catch::Approx(4.702e-03f));
}

TEST_CASE("the live curve's weight is Klipper's", "[input_shaper][preview]") {
    // normalize_to_frequencies() of klippy's shaper_calibrate.py on a power of 1.
    CHECK(shaper_power_weight(5.0f) == Catch::Approx(0.011403).epsilon(0.001));
    CHECK(shaper_power_weight(42.5f) == Catch::Approx(0.023474).epsilon(0.001));
    CHECK(shaper_power_weight(125.0f) == Catch::Approx(0.007994).epsilon(0.001));
}

// Pure-math tests for the ported Klipper input shaper transfer functions
//
// The ei case is pinned against FIRMWARE OUTPUT, not against our own formula:
// the (freq, attenuation) pairs below are read from the ei(29.0) column of a
// real K1C SHAPER_CALIBRATE AXIS=x CSV (calibration_data_x_20260819_164514.csv,
// captured 2026-08-19), the column the firmware itself fitted and wrote. If our
// port drifts from klippy's math, this file goes red.

namespace {

/// One (frequency, firmware-fitted attenuation) pair from the K1C CSV
struct EiFixturePoint {
    double freq;
    double attenuation;
};

/// The ei(29.0) column of the K1C run: DC passes unchanged, the notch bottoms
/// out near 29 Hz, and the EI side lobes rise again past 2x the shaper freq.
const EiFixturePoint kK1cEi29[] = {
    {0.0, 1.000},  {1.5, 0.978},  {18.5, 0.220},  {26.2, 0.026},  {29.3, 0.039},
    {37.0, 0.099}, {55.4, 0.611}, {110.9, 0.403}, {147.8, 0.149}, {184.8, 0.235},
};

} // namespace

TEST_CASE("ei transfer curve matches K1C firmware output", "[shaper_response][calibration]") {
    std::vector<double> freqs;
    for (const auto& p : kK1cEi29) {
        freqs.push_back(p.freq);
    }

    const auto curve = shaper_transfer_curve("ei", 29.0, kShaperDefaultDampingRatio, freqs);

    REQUIRE(curve.size() == freqs.size());
    for (size_t i = 0; i < freqs.size(); i++) {
        INFO("freq " << freqs[i] << " Hz: computed " << curve[i] << ", firmware wrote "
                     << kK1cEi29[i].attenuation);
        CHECK(std::abs(curve[i] - kK1cEi29[i].attenuation) < 0.01);
    }
}

TEST_CASE("misaligned fitted columns are rebuilt, aligned ones kept",
          "[shaper_response][shaper_csv]") {
    // Klipper's misalignment: row i holds its fit's value at 0.2*i Hz, not at the row's bin.
    std::vector<double> bins, grid;
    for (int i = 0; i < 128; ++i) {
        bins.push_back(i * 1.5625);
        grid.push_back(i * 0.2);
    }
    const auto load = [&](const std::vector<double>& at) {
        const auto column = shaper_transfer_curve("2hump_ei", 76.4, 0.1, at);
        std::ostringstream text;
        text << "freq,psd_x,shapers:,2hump_ei(76.4),smooth_ei(60.0)\n";
        for (size_t i = 0; i < bins.size(); ++i) {
            const double psd = i ? 1.0 / (1.0 + std::pow((bins[i] - 45.0) / 5.0, 2)) : 0.0;
            text << bins[i] << ',' << psd << ",," << column[i] << ',' << column[i] << '\n';
        }
        return parse_shaper_csv(TempCsvFile(text.str()).path, 'X');
    };
    const auto repaired = [](ShaperCsvData data) {
        std::vector<std::pair<float, float>> response;
        for (size_t i = 0; i < data.raw_psd.size(); ++i)
            response.emplace_back(data.frequencies[i], data.raw_psd[i]);
        realign_shaper_curves(response, data.shaper_curves);
        return data;
    };
    const auto residual = [](const ShaperCsvData& data) {
        std::vector<double> psd(data.raw_psd.begin(), data.raw_psd.end()), transfer;
        for (size_t i = 0; i < psd.size(); ++i)
            transfer.push_back(psd[i] > 0 ? data.shaper_curves[0].values[i] / psd[i] : 0.0);
        return residual_vibration_percent(psd, transfer);
    };

    const auto aligned = load(bins);
    const auto kept = repaired(aligned);
    REQUIRE(kept.shaper_curves.size() == 2);
    CHECK(kept.shaper_curves[0].values == aligned.shaper_curves[0].values);

    const auto shifted = load(grid);
    REQUIRE(residual(shifted) > 50.0);
    const auto rebuilt = repaired(shifted);
    // The type with no ported taps cannot be rebuilt, so it goes.
    REQUIRE(rebuilt.shaper_curves.size() == 1);
    CHECK(residual(rebuilt) == Catch::Approx(residual(aligned)).margin(0.5));
}
