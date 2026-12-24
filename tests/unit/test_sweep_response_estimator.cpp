// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_test_signals.h"
#include "shaper_csv_parser.h"
#include "sweep_response_estimator.h"
#include "sweep_synth.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
using Catch::Approx;

namespace {
/// Feed one reading whose t0 estimate is `estimate`, at stream time `at`.
void observe_estimate(DriveLock& lock, double at, double estimate, const SweepPlan& plan) {
    lock.observe(at, static_cast<float>(plan.freq_start_hz + plan.hz_per_sec * (at - estimate)));
}

} // namespace

TEST_CASE("DriveLock locks once five estimates of t0 agree", "[sweep_preview][lock]") {
    const SweepPlan plan{5.0f, 135.0f, 1.0f};
    DriveLock lock(plan);
    CHECK(std::isnan(lock.drive_start_s()));
    CHECK(std::isnan(lock.model_hz(5.0)));

    lock.observe(2.00, 5.30f);
    lock.observe(2.25, 5.55f);
    lock.observe(2.50, 5.80f);
    lock.observe(2.75, 6.05f);
    CHECK_FALSE(lock.locked());
    lock.observe(3.00, 6.30f);
    REQUIRE(lock.locked());
    CHECK(lock.drive_start_s() == Approx(1.70).margin(1e-6));
    CHECK(lock.model_hz(10.0) == Approx(13.3f).margin(1e-4));
}

TEST_CASE("DriveLock forgets estimates past its history", "[sweep_preview][lock]") {
    const SweepPlan plan{5.0f, 135.0f, 1.0f};
    DriveLock lock(plan);
    double at = 2.0;
    observe_estimate(lock, at, 1.70, plan);
    for (int k = 0; k < 16; ++k) {
        at += 0.25;
        observe_estimate(lock, at, 5.0 + 0.2 * k, plan);
    }
    for (int k = 0; k < 4; ++k) {
        at += 0.25;
        observe_estimate(lock, at, 1.70, plan);
    }
    CHECK_FALSE(lock.locked());
    at += 0.25;
    observe_estimate(lock, at, 1.70, plan);
    CHECK(lock.locked());
}

TEST_CASE("DriveLock drops a lock the readings disagree with", "[sweep_preview][lock]") {
    const SweepPlan plan{5.0f, 135.0f, 1.0f};
    auto locked_at_1_70 = [&plan]() {
        DriveLock lock(plan);
        for (int k = 0; k < 5; ++k) {
            observe_estimate(lock, 2.0 + 0.25 * k, 1.70, plan);
        }
        REQUIRE(lock.locked());
        return lock;
    };

    SECTION("three seconds of disagreement loses it") {
        auto lock = locked_at_1_70();
        double at = 10.0;
        for (; at <= 12.75 + 1e-9; at += 0.25) {
            lock.observe(at, lock.model_hz(at) + 2.0f);
        }
        CHECK(lock.locked());
        lock.observe(13.0, lock.model_hz(13.0) + 2.0f);
        CHECK_FALSE(lock.locked());
        CHECK(lock.drive_start_s() == Approx(1.70).margin(1e-5));
        CHECK(std::isnan(lock.model_hz(14.0)));

        // A fresh cluster relocks.
        for (int k = 0; k < 5; ++k) {
            observe_estimate(lock, 14.0 + 0.25 * k, 6.70, plan);
        }
        REQUIRE(lock.locked());
        CHECK(lock.drive_start_s() == Approx(6.70).margin(1e-5));
    }

    SECTION("one agreeing reading resets the timer") {
        auto lock = locked_at_1_70();
        for (double at = 10.0; at <= 12.75 + 1e-9; at += 0.25) {
            lock.observe(at, lock.model_hz(at) + 2.0f);
        }
        lock.observe(13.0, lock.model_hz(13.0));
        for (double at = 13.25; at <= 16.0 + 1e-9; at += 0.25) {
            lock.observe(at, lock.model_hz(at) + 2.0f);
        }
        CHECK(lock.locked());
    }
}

namespace {

constexpr float kRate = 3053.0f;
constexpr size_t kBatch = 300;
constexpr double kConsoleLeadS = 1.5;

/// amp * sqrt(0.02 + 1 / (1 + ((f - peak) / hwhm)^2)) * weight[axis]
SweepAxisGain lorentzian(float peak_hz, float hwhm_hz,
                         std::array<float, 3> weights = {0.5f, 0.5f, 0.1f}, float amp = 800.0f) {
    return [=](float f) {
        const float d = (f - peak_hz) / hwhm_hz;
        const float level = amp * std::sqrt(0.02f + 1.0f / (1.0f + d * d));
        return std::array<float, 3>{level * weights[0], level * weights[1], level * weights[2]};
    };
}

SweepSynthSpec main_spec(SweepPlan plan = {5.0f, 135.0f, 1.0f}) {
    SweepSynthSpec spec;
    spec.plan = plan;
    spec.drive_start_s = 1.7;
    spec.rate_hz = kRate;
    spec.noise_mm_s2 = 30.0f;
    return spec;
}

/// What a case changes about the driver's stream.
struct DriveOptions {
    bool hints = true;
    /// Samples before this stream time are never delivered.
    double first_sample_s = 0.0;
    /// Batch [first, last] times -> whether it arrives contiguous.
    std::function<bool(double, double)> contiguous;
    /// Added to every sample before delivery.
    std::function<void(AccelSample&)> overlay;
    /// Rate each batch is delivered with, by its first sample's time.
    std::function<float(double)> rate;
    /// After each batch: the accumulator, the batch's last time, points so far.
    std::function<void(const SweepResponseAccumulator&, double, size_t)> after_batch;
    /// Swap to this synth (and its hints) from this stream time on.
    const SweepSynthSpec* second_spec = nullptr;
    double second_from_s = 0.0;
};

struct DriveResult {
    std::vector<SweepPoint> points;
    bool locked = false;
    double drive_start_s = 0.0;
    bool complete = false;
};

float ramp_hz(const SweepSynthSpec& spec, double t_s) {
    return static_cast<float>(spec.plan.freq_start_hz +
                              spec.plan.hz_per_sec * (t_s - spec.drive_start_s));
}

/// The console leads the motion by kConsoleLeadS and prints whole Hz.
DriveResult drive_sweep(const SweepSynthSpec& spec, const SweepAxisGain& gain,
                        const DriveOptions& opt = {}) {
    SweepResponseAccumulator acc(spec.plan);
    SweepSynth synth(spec, gain);
    std::unique_ptr<SweepSynth> second;
    if (opt.second_spec != nullptr) {
        // Advanced batch for batch with the first, so the swap keeps stream time.
        second = std::make_unique<SweepSynth>(*opt.second_spec, gain);
    }
    const SweepSynthSpec& last_spec = opt.second_spec != nullptr ? *opt.second_spec : spec;
    const double end_s =
        last_spec.drive_start_s +
        (last_spec.plan.freq_end_hz - last_spec.plan.freq_start_hz) / last_spec.plan.hz_per_sec +
        2.0;

    DriveResult result;
    while (synth.time_s() < end_s) {
        const double t = synth.time_s();
        const bool use_second = second && t >= opt.second_from_s;
        const SweepSynthSpec& active = use_second ? *opt.second_spec : spec;
        auto batch = synth.next(kBatch);
        if (second) {
            auto other = second->next(kBatch);
            if (use_second) {
                batch = std::move(other);
            }
        }
        if (static_cast<double>(batch.back().time) < opt.first_sample_s) {
            continue;
        }
        batch.erase(std::remove_if(batch.begin(), batch.end(),
                                   [&](const AccelSample& s) {
                                       return static_cast<double>(s.time) < opt.first_sample_s;
                                   }),
                    batch.end());
        if (opt.overlay) {
            for (auto& s : batch) {
                opt.overlay(s);
            }
        }
        if (opt.hints && t + kConsoleLeadS >= active.drive_start_s) {
            acc.note_console_frequency(
                std::floor(std::min(ramp_hz(active, t + kConsoleLeadS), active.plan.freq_end_hz)));
        }
        const bool contiguous =
            !opt.contiguous || opt.contiguous(static_cast<double>(batch.front().time),
                                              static_cast<double>(batch.back().time));
        const float rate = opt.rate ? opt.rate(t) : kRate;
        const auto fresh = acc.add_samples(batch, contiguous, rate);
        result.points.insert(result.points.end(), fresh.begin(), fresh.end());
        if (opt.after_batch) {
            opt.after_batch(acc, static_cast<double>(batch.back().time), result.points.size());
        }
    }
    result.locked = acc.locked();
    result.drive_start_s = acc.drive_start_s();
    result.complete = acc.complete();
    return result;
}

void require_every_point_once(const std::vector<SweepPoint>& points, const SweepPlan& plan) {
    REQUIRE(points.size() == plan.point_count());
    for (size_t i = 0; i < points.size(); ++i) {
        INFO("point " << i);
        REQUIRE(points[i].freq_hz == plan.point_hz(i));
    }
}

} // namespace

TEST_CASE("SweepResponseAccumulator marks a step with a gap unclean",
          "[sweep_preview][accumulator]") {
    const auto spec = main_spec();
    const double gap_at = 1.7 + 25.0; // drive 30 Hz
    DriveOptions opt;
    opt.contiguous = [gap_at](double first, double last) {
        return !(first <= gap_at && gap_at <= last);
    };
    const auto r = drive_sweep(spec, lorentzian(58.4f, 3.8f), opt);
    require_every_point_once(r.points, spec.plan);
    for (const auto& p : r.points) {
        INFO(p.freq_hz);
        if (p.freq_hz == 30.0f) {
            CHECK_FALSE(p.clean);
            CHECK(std::isnan(p.psd_x));
            CHECK(std::isnan(p.psd_y));
            CHECK(std::isnan(p.psd_z));
        } else if (p.freq_hz <= 28.0f || p.freq_hz >= 33.0f) {
            CHECK(p.clean);
        }
    }
}

TEST_CASE("SweepResponseAccumulator attaches after the drive started",
          "[sweep_preview][accumulator]") {
    const auto spec = main_spec();
    DriveOptions opt;
    opt.first_sample_s = 4.0;
    const auto r = drive_sweep(spec, lorentzian(58.4f, 3.8f), opt);
    REQUIRE(r.locked);
    require_every_point_once(r.points, spec.plan);
    for (const auto& p : r.points) {
        // The step's span start on the true ramp.
        const double span_start = 1.7 + (std::max(p.freq_hz - 0.5f, 5.0f) - 5.0f);
        INFO(p.freq_hz << " span starts " << span_start);
        CHECK(p.clean == (span_start >= 4.0));
    }
}

TEST_CASE("SweepResponseAccumulator drops and regains a lock", "[sweep_preview][accumulator]") {
    const auto spec = main_spec();
    auto later = main_spec();
    later.drive_start_s = 7.7; // the ramp drops 6 Hz at 30 s
    bool lost_after_33 = false;
    bool relocked_after_loss = false;
    DriveOptions opt;
    opt.second_spec = &later;
    opt.second_from_s = 30.0;
    opt.after_batch = [&](const SweepResponseAccumulator& acc, double t, size_t) {
        if (t > 33.0 && !acc.locked()) {
            lost_after_33 = true;
        }
        if (lost_after_33 && acc.locked()) {
            relocked_after_loss = true;
        }
    };
    const auto r = drive_sweep(spec, lorentzian(58.4f, 3.8f), opt);
    CHECK(lost_after_33);
    CHECK(relocked_after_loss);
    REQUIRE(r.locked);
    CHECK(std::abs(r.drive_start_s - 7.7) < 0.1);
    require_every_point_once(r.points, spec.plan);
    CHECK(std::any_of(r.points.begin(), r.points.end(),
                      [](const SweepPoint& p) { return !p.clean; }));
}
