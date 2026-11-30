// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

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

/// Run it once per process and reuse the answer.
///
/// Deliberately not persisted to settings: a stored number goes stale on a
/// rebuild with different flags or a board swap, and a wrong cached "too slow"
/// removes the feature with no way for the user to find out why.
const DspProbeResult& cached_dsp_probe();

} // namespace helix::calibration
