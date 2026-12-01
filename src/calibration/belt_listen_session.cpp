// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "belt_listen_session.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix::calibration {

BeltListenSession::BeltListenSession(float target_hz, float sample_rate_hz)
    : target_hz_(target_hz), sample_rate_hz_(sample_rate_hz), onsets_(sample_rate_hz),
      capture_(belt_capture_dir(), target_hz) {}

size_t BeltListenSession::window_samples() const {
    return static_cast<size_t>(std::lround(kWindowS * sample_rate_hz_));
}

bool BeltListenSession::learn_background(const std::vector<AccelSample>& quiet) {
    capture_.write_quiet(quiet, sample_rate_hz_);
    background_ =
        calibration::learn_background(quiet, sample_rate_hz_, target_hz_, window_samples());
    if (!background_.valid()) {
        return false;
    }
    onsets_.learn_base(quiet);
    return true;
}

size_t BeltListenSession::accepted_count() const {
    return aggregator_.count();
}

size_t BeltListenSession::rejected_count() const {
    return rejected_;
}

float BeltListenSession::pull_gap_db() const {
    if (gaps_.size() < kGapMinPlucks) {
        return kPullGapDb;
    }
    std::vector<float> g(gaps_);
    const auto mid = g.begin() + static_cast<std::ptrdiff_t>(g.size() / 2);
    std::nth_element(g.begin(), mid, g.end());
    float med = *mid;
    if (g.size() % 2 == 0) {
        med = 0.5f * (med + *std::max_element(g.begin(), mid));
    }
    return std::max(kPullGapDb, med + kGapOverMedianDb);
}

PluckEvent BeltListenSession::resolve(uint64_t onset, bool cut_short) {
    const auto skip = static_cast<uint64_t>(kSkipS * sample_rate_hz_);
    const auto pre = static_cast<uint64_t>(kPreS * sample_rate_hz_);
    const uint64_t a0 = onset + skip;
    const uint64_t a1 = a0 + window_samples();
    const uint64_t end = buffer_start_ + buffer_.size();
    auto slice = [&](uint64_t from, uint64_t to) {
        from = std::clamp(from, buffer_start_, end);
        to = std::clamp(to, from, end);
        return std::vector<AccelSample>(
            buffer_.begin() + static_cast<std::ptrdiff_t>(from - buffer_start_),
            buffer_.begin() + static_cast<std::ptrdiff_t>(to - buffer_start_));
    };
    const std::vector<AccelSample> event = slice(onset > pre ? onset - pre : 0, a1);

    PluckEvent out;
    CaptureVerdict v;
    if (cut_short) {
        // The next onset came first: the window would hold two events, and the
        // background was learned for the full length only.
        out.reject = PluckReject::CUT_SHORT;
        ++rejected_;
        v.reject = out.reject;
        v.median_hz = aggregator_.median();
        capture_.write_event(event, nullptr, sample_rate_hz_, v);
        return out;
    }

    const std::vector<AccelSample> ring = slice(a0, a1);
    if (collecting_taps_) {
        out.tap = true;
        taps_.push_back(ring);
        capture_.write_event(event, &ring, sample_rate_hz_, v);
        return out;
    }
    last_window_ = ring;
    const SeriesReading series = aggregator_.reading();
    PluckHints hints;
    hints.prev_hz = series.verdict == SeriesVerdict::GOOD ? series.frequency_hz : last_reading_hz_;
    hints.pull_gap_db = pull_gap_db();
    const uint64_t t0 = read_clock_ ? read_clock_() : 0;
    const PluckReading r =
        read_pluck(ring, sample_rate_hz_, target_hz_, background_.valid() ? &background_ : nullptr,
                   toolhead_.valid() ? &toolhead_ : nullptr, hints);
    if (read_clock_) {
        read_ms_.push_back(static_cast<double>(read_clock_() - t0) / 1.0e6);
    }
    out.frequency_hz = r.frequency_hz;
    out.tone_db = r.tone_db;
    out.twice_db = r.twice_db;
    if (!r.found) {
        out.reject = PluckReject::NOT_A_PLUCK;
    } else if (r.knock) {
        out.reject = PluckReject::KNOCK;
    } else if (!r.clear) {
        out.reject = PluckReject::TOO_SOFT;
    } else {
        out.accepted = true;
        aggregator_.add(r.frequency_hz);
        if (r.tone_db - r.twice_db <= kPullGapDb) {
            gaps_.push_back(r.tone_db - r.twice_db);
        }
    }
    if (!out.accepted) {
        ++rejected_;
    }
    spdlog::debug("[BeltListen] onset at {:.2f} s: {:.2f} Hz {}",
                  static_cast<double>(onset) / sample_rate_hz_, out.frequency_hz,
                  out.accepted ? "accepted" : "refused");

    v.accepted = out.accepted;
    v.reject = out.reject;
    if (r.found) {
        v.tone_db = r.tone_db;
        v.twice_db = r.twice_db;
    }
    v.estimate_hz = r.frequency_hz;
    v.median_hz = aggregator_.median();
    capture_.write_event(event, &ring, sample_rate_hz_, v);
    return out;
}

std::optional<PluckEvent> BeltListenSession::push(const AccelBatch& batch) {
    if (!batch.contiguous()) {
        // Dropped samples: nothing across the gap is one ringing.
        onsets_.reset();
        buffer_.clear();
        buffer_start_ = 0;
        pending_.clear();
    } else {
        const auto skip = static_cast<uint64_t>(kSkipS * sample_rate_hz_);
        const auto gap = static_cast<uint64_t>(0.01f * sample_rate_hz_);
        buffer_.insert(buffer_.end(), batch.samples.begin(), batch.samples.end());
        for (const uint64_t onset : onsets_.push(batch.samples)) {
            if (!pending_.empty() && onset < pending_.back() + skip + window_samples() + gap) {
                ready_.push_back(resolve(pending_.back(), true));
                pending_.pop_back();
            }
            pending_.push_back(onset);
        }
        // A window is read once no onset can still be reported inside it.
        const uint64_t end = buffer_start_ + buffer_.size();
        const uint64_t settled = skip + window_samples() + gap + onsets_.report_delay();
        while (!pending_.empty() && pending_.front() + settled <= end) {
            ready_.push_back(resolve(pending_.front(), false));
            pending_.pop_front();
        }

        // Keep what a pending event still needs, and a window's worth besides.
        const auto keep =
            static_cast<uint64_t>((kPreS + kSkipS + kWindowS + kOnsetDeadS) * sample_rate_hz_);
        uint64_t keep_from = end > keep ? end - keep : 0;
        if (!pending_.empty()) {
            const auto pre = static_cast<uint64_t>(kPreS * sample_rate_hz_);
            keep_from = std::min(keep_from, pending_.front() > pre ? pending_.front() - pre : 0);
        }
        while (buffer_start_ < keep_from && !buffer_.empty()) {
            buffer_.pop_front();
            ++buffer_start_;
        }
    }

    if (ready_.empty()) {
        return std::nullopt;
    }
    PluckEvent out = ready_.front();
    ready_.pop_front();
    return out;
}

void BeltListenSession::forget_plucks() {
    // A pluck still ringing belongs to whatever came before.
    pending_.clear();
    ready_.clear();
    aggregator_.reset();
    gaps_.clear();
    last_window_.clear();
    rejected_ = 0;
}

void BeltListenSession::reset() {
    onsets_.reset();
    buffer_.clear();
    buffer_start_ = 0;
    pending_.clear();
    forget_plucks();
}

} // namespace helix::calibration
