// SPDX-License-Identifier: GPL-3.0-or-later

#include "pluck_onsets.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix::calibration {

namespace {

constexpr float kButterworthQ = 0.70710678f;

/// RBJ cookbook coefficients, normalized by a0.
void design(float rate, float freq_hz, bool high_pass, float* b0, float* b1, float* b2, float* a1,
            float* a2) {
    const float w = 2.0f * static_cast<float>(M_PI) * freq_hz / rate;
    const float c = std::cos(w);
    const float alpha = std::sin(w) / (2.0f * kButterworthQ);
    const float a0 = 1.0f + alpha;
    const float k = high_pass ? (1.0f + c) / 2.0f : (1.0f - c) / 2.0f;
    *b0 = k / a0;
    *b1 = (high_pass ? -2.0f * k : 2.0f * k) / a0;
    *b2 = k / a0;
    *a1 = -2.0f * c / a0;
    *a2 = (1.0f - alpha) / a0;
}

float percentile10(std::vector<float> v) {
    if (v.empty()) {
        return 0.0f;
    }
    auto at = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 10);
    std::nth_element(v.begin(), at, v.end());
    return *at;
}

} // namespace

float PluckOnsets::Biquad::step(float x) {
    const float y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
}

PluckOnsets::PluckOnsets(float sample_rate_hz)
    : rate_(sample_rate_hz),
      smooth_n_(std::max<size_t>(1, static_cast<size_t>(kOnsetSmoothS * sample_rate_hz))) {
    configure();
}

void PluckOnsets::configure() {
    const float hi = std::min(kOnsetBandHiHz, 0.45f * rate_);
    for (auto& ax : axes_) {
        ax = Axis{};
        design(rate_, kOnsetBandLoHz, true, &ax.hp.b0, &ax.hp.b1, &ax.hp.b2, &ax.hp.a1, &ax.hp.a2);
        design(rate_, hi, false, &ax.lp.b0, &ax.lp.b1, &ax.lp.b2, &ax.lp.a1, &ax.lp.a2);
    }
    smooth_.clear();
    smooth_sum_ = 0.0;
}

float PluckOnsets::level(const AccelSample& s) {
    // Each axis less its first value, so gravity starts the filters at rest.
    const std::array<float, 3> v{s.x, s.y, s.z};
    float sum = 0.0f;
    for (size_t a = 0; a < 3; ++a) {
        Axis& ax = axes_[a];
        if (!ax.primed) {
            ax.offset = v[a];
            ax.primed = true;
        }
        const float y = ax.lp.step(ax.hp.step(v[a] - ax.offset));
        sum += y * y;
    }
    const float mag = std::sqrt(sum);
    smooth_.push_back(mag);
    smooth_sum_ += mag;
    if (smooth_.size() > smooth_n_) {
        smooth_sum_ -= smooth_.front();
        smooth_.pop_front();
    }
    return static_cast<float>(smooth_sum_ / static_cast<double>(smooth_.size()));
}

void PluckOnsets::learn_base(const std::vector<AccelSample>& quiet) {
    PluckOnsets probe(rate_);
    std::vector<float> env;
    env.reserve(quiet.size());
    for (const auto& s : quiet) {
        env.push_back(probe.level(s));
    }
    // The filters' first moments are their own settling, not the room.
    const auto settle = std::min(env.size(), static_cast<size_t>(0.1f * rate_));
    env.erase(env.begin(), env.begin() + static_cast<std::ptrdiff_t>(settle));
    if (env.empty()) {
        return;
    }
    base_ = percentile10(std::move(env));
    base_learned_ = base_ > 0.0f;
    spdlog::debug("[PluckOnsets] quiet band level {:.2f}", base_);
}

uint64_t PluckOnsets::report_delay() const {
    return 2 * static_cast<uint64_t>(std::max(1.0f, kOnsetBackS * rate_)) + 1;
}

std::vector<uint64_t> PluckOnsets::push(const std::vector<AccelSample>& samples) {
    std::vector<uint64_t> onsets;
    const auto back = static_cast<uint64_t>(std::max(1.0f, kOnsetBackS * rate_));
    const auto dead = static_cast<uint64_t>(kOnsetDeadS * rate_);
    for (const auto& s : samples) {
        const float e = level(s);
        env_.push_back(e);
        ++pos_;
        loudest_ = std::max(loudest_, e);
        if (!base_learned_ && pos_ <= static_cast<uint64_t>(rate_)) {
            first_second_.push_back(e);
            if (pos_ == static_cast<uint64_t>(rate_)) {
                base_ = percentile10(std::move(first_second_));
                first_second_.clear();
            }
        }

        // Judge the sample back samples ago, now that the rise after it is here too.
        if (pos_ < 2 * back + 1) {
            continue;
        }
        const uint64_t c = pos_ - 1 - back;
        auto at = [&](uint64_t i) { return env_[static_cast<size_t>(i - env_start_)]; };
        const float thr = std::max(kOnsetOverBase * base_, kOnsetOfLoudest * loudest_);
        if (c >= next_ && base_ > 0.0f && at(c) > thr && at(c) > kOnsetRise * at(c - back)) {
            // The onset is where the level climbs fastest around the candidate.
            uint64_t best = c - back;
            float steepest = -1.0f;
            for (uint64_t k = c - back; k < c + back; ++k) {
                const float d = at(k + 1) - at(k);
                if (d > steepest) {
                    steepest = d;
                    best = k;
                }
            }
            onsets.push_back(best);
            next_ = c + dead;
        }
        while (env_.size() > 2 * back + 2) {
            env_.pop_front();
            ++env_start_;
        }
    }
    return onsets;
}

void PluckOnsets::reset() {
    configure();
    env_.clear();
    env_start_ = 0;
    pos_ = 0;
    loudest_ = 0.0f;
    // The filters restart at rest, mid-ringing if a pluck was ringing across the
    // gap: that start is no onset.
    next_ = static_cast<uint64_t>(kOnsetDeadS * rate_);
    if (!base_learned_) {
        base_ = 0.0f;
        first_second_.clear();
    }
}

} // namespace helix::calibration
