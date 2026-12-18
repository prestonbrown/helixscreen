// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <functional>

namespace helix::calibration {

/// Sample rate to probe at: what the reference machine delivers (configured for 3200 Hz).
inline constexpr float kProbeSampleRateHz = 3105.0f;

/// Target to probe at: the reference Voron's, which sets how wide a band is read.
inline constexpr float kProbeTargetHz = 110.0f;

/**
 * @brief Longest acceptable time to read one pluck, in milliseconds
 *
 * One read_pluck over a BeltListenSession::kWindowS window, the work the live
 * session does once per pluck. The reference BTT CB1 (Allwinner H616) measured
 * 93 ms on 2026-11-30. The gate sits at 250 ms, about 2.7x the reference: a pluck
 * comes every second or two at most, and the reading has to keep up with them.
 */
inline constexpr double kMaxReadMs = 250.0;

struct DspProbeResult {
    double read_ms = 0.0; ///< measured milliseconds for one pluck read
    bool capable = false;
};

/// Pure threshold predicate. A non-positive measurement is never capable - it
/// means the timing itself is untrustworthy, not that the hardware is fast.
bool dsp_ms_is_capable(double read_ms);

/// Run the benchmark now. Costs one pluck read.
DspProbeResult probe_dsp_throughput();

/// Run it once per process and reuse the answer. The pluck mode keeps its own
/// measurement per board and version (belt_pluck_gate.h), which a user can redo.
const DspProbeResult& cached_dsp_probe();

/// One probe read timed by @p clock_ns (nanoseconds, e.g. the thread's CPU time), in
/// milliseconds.
double timed_probe_read_ms(const std::function<uint64_t()>& clock_ns);

} // namespace helix::calibration
