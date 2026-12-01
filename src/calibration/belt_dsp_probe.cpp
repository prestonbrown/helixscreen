// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_dsp_probe.h"

#include "belt_listen_session.h"
#include "pluck_engine.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cmath>
#include <vector>

namespace helix::calibration {

bool dsp_ms_is_capable(double read_ms) {
    return read_ms > 0.0 && read_ms < kMaxReadMs;
}

namespace {

/// A belt ringing at 86 Hz and twice it, one live window long.
std::vector<AccelSample> probe_samples() {
    const auto n = static_cast<size_t>(BeltListenSession::kWindowS * kProbeSampleRateHz);
    std::vector<AccelSample> samples;
    samples.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const float t = static_cast<float>(i) / kProbeSampleRateHz;
        const float decay = std::exp(-6.0f * t);
        const float v = decay * (1000.0f * std::sin(2.0f * 3.14159265f * 86.0f * t) +
                                 400.0f * std::sin(2.0f * 3.14159265f * 172.0f * t));
        samples.push_back(AccelSample{t, v, v * 0.5f, v * 0.25f});
    }
    return samples;
}

} // namespace

double timed_probe_read_ms(const std::function<uint64_t()>& clock_ns) {
    const auto samples = probe_samples();
    const uint64_t t0 = clock_ns();
    const PluckReading reading = read_pluck(samples, kProbeSampleRateHz, kProbeTargetHz);
    const double ms = static_cast<double>(clock_ns() - t0) / 1.0e6;
    spdlog::debug("[BeltDsp] probe read {:.1f} ms, {:.1f} Hz", ms, reading.frequency_hz);
    return ms;
}

DspProbeResult probe_dsp_throughput() {
    const auto samples = probe_samples();
    const size_t n = samples.size();

    const auto t0 = std::chrono::steady_clock::now();
    const PluckReading reading = read_pluck(samples, kProbeSampleRateHz, kProbeTargetHz);
    const auto t1 = std::chrono::steady_clock::now();

    DspProbeResult r;
    r.read_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    r.capable = dsp_ms_is_capable(r.read_ms);
    // read_pluck lives in another translation unit and this build has no LTO, so
    // the optimizer cannot prove the reading unused and drop the call.
    spdlog::info("[BeltDsp] one pluck read ({} samples, {:.0f} Hz target) took {:.1f} ms, "
                 "read {:.1f} Hz - {}",
                 n, kProbeTargetHz, r.read_ms, reading.frequency_hz,
                 r.capable ? "capable" : "too slow for the live tuner");
    return r;
}

const DspProbeResult& cached_dsp_probe() {
    static const DspProbeResult result = probe_dsp_throughput();
    return result;
}

} // namespace helix::calibration
