// SPDX-License-Identifier: GPL-3.0-or-later

#include "pluck_aggregator.h"

#include <algorithm>
#include <cmath>

namespace helix::calibration {

namespace {

float median_of(std::vector<float> v) {
    if (v.empty()) {
        return 0.0f;
    }
    std::sort(v.begin(), v.end());
    const size_t mid = v.size() / 2;
    return v.size() % 2 == 1 ? v[mid] : 0.5f * (v[mid - 1] + v[mid]);
}

} // namespace

void PluckAggregator::add(float frequency_hz) {
    if (!(frequency_hz > 0.0f)) {
        return;
    }
    samples_.push_back(frequency_hz);
}

void PluckAggregator::reset() {
    samples_.clear();
}

float PluckAggregator::median() const {
    return median_of(samples_);
}

SeriesReading PluckAggregator::reading() const {
    SeriesReading out;
    out.drops.assign(samples_.size(), SeriesDrop::NONE);
    std::vector<size_t> ok(samples_.size());
    for (size_t i = 0; i < ok.size(); ++i) {
        ok[i] = i;
    }
    auto values = [&] {
        std::vector<float> v;
        v.reserve(ok.size());
        for (const size_t i : ok) {
            v.push_back(samples_[i]);
        }
        return v;
    };
    auto drop_if = [&](SeriesDrop why, auto&& pred) {
        std::vector<size_t> kept;
        for (const size_t i : ok) {
            if (pred(samples_[i])) {
                out.drops[i] = why;
            } else {
                kept.push_back(i);
            }
        }
        ok = std::move(kept);
    };

    // The other belt ringing along: on its reading, and away from this belt's plucks.
    if (other_hz_ > 0.0f && !ok.empty()) {
        const float med = median_of(values());
        drop_if(SeriesDrop::OTHER_BELT, [&](float f) {
            return std::fabs(f - other_hz_) <= kOtherGuardHz && std::fabs(f - med) > kOtherApartHz;
        });
    }
    // Only the latest plucks count: a belt settles over its first ones.
    while (ok.size() > kConsidered) {
        out.drops[ok.front()] = SeriesDrop::EARLIER;
        ok.erase(ok.begin());
    }
    if (ok.size() < kMinGood) {
        return out;
    }

    // Plucks far from the group most agree in rang on another stretch of belt: left
    // out when most agree, else no reading.
    {
        const auto fr = values();
        size_t best_n = 0;
        float centre = 0.0f;
        for (const float x : fr) {
            std::vector<float> members;
            for (const float y : fr) {
                if (std::fabs(y - x) <= kSpreadHz) {
                    members.push_back(y);
                }
            }
            if (members.size() > best_n) {
                best_n = members.size();
                centre = median_of(members);
            }
        }
        if (best_n >= kMinGood && 2 * best_n > fr.size()) {
            drop_if(SeriesDrop::APART,
                    [&](float f) { return std::fabs(f - centre) > kSpanShare * centre; });
        } else if (*std::max_element(fr.begin(), fr.end()) -
                       *std::min_element(fr.begin(), fr.end()) >
                   kSpanShare * median_of(fr)) {
            out.verdict = SeriesVerdict::SPANS;
            return out;
        }
    }

    // The rest agree within kSpreadHz; one stray among them is left out.
    for (bool stray = false;;) {
        const float med = median_of(values());
        std::vector<size_t> far;
        for (const size_t i : ok) {
            if (std::fabs(samples_[i] - med) > kSpreadHz) {
                far.push_back(i);
            }
        }
        if (far.empty()) {
            break;
        }
        if (stray || far.size() > 1 || ok.size() - 1 < kMinGood) {
            out.verdict = SeriesVerdict::SPREAD;
            return out;
        }
        out.drops[far.front()] = SeriesDrop::STRAY;
        ok.erase(std::find(ok.begin(), ok.end(), far.front()));
        stray = true;
    }

    while (ok.size() > kUseLast) {
        out.drops[ok.front()] = SeriesDrop::EARLIER;
        ok.erase(ok.begin());
    }
    double sum = 0.0;
    for (const size_t i : ok) {
        sum += samples_[i];
    }
    out.verdict = SeriesVerdict::GOOD;
    out.used = ok.size();
    out.frequency_hz = static_cast<float>(sum / static_cast<double>(ok.size()));
    return out;
}

} // namespace helix::calibration
