// SPDX-License-Identifier: GPL-3.0-or-later

#include "pluck_engine.h"

#include "hann_windowed_signal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace helix::calibration {

namespace {

/// A belt tone above this is only looked for when the target itself is that high.
constexpr float kToneMaxHz = 200.0f;

/// Spectrum below the tone band and above twice it, so the running median at the
/// band's edges still has noise on both sides to stand on.
constexpr float kBandMarginHz = 20.0f;

/// Steps either side of 2F that count as 2F: a ringing line is spread over a few
/// steps, and a belt's 2F sits a little sharp of twice its tone.
constexpr long kTwiceReachSteps = 2;

/// How far the peak is followed uphill from the scored step.
constexpr float kClimbHz = 1.0f;

float db(float ratio) {
    return 10.0f * std::log10(std::max(ratio, 1e-30f));
}

/// The highest tone looked for: the band's top, under Nyquist with room for 2F.
float tone_hi(float target_hz, float sample_rate) {
    const float cap = std::max(kToneMaxHz, 1.2f * target_hz);
    float hi = std::min(kToneBandHi * target_hz, cap);
    if (sample_rate > 0.0f) {
        hi = std::min(hi, sample_rate / 4.0f - 2.0f);
    }
    return hi;
}

/// The local maximum of power reached by walking uphill from i, at most max_steps.
size_t climb(const std::vector<float>& power, size_t i, long max_steps) {
    for (long n = 0; n < max_steps; ++n) {
        if (i + 1 < power.size() && power[i + 1] > power[i]) {
            ++i;
        } else if (i > 0 && power[i - 1] > power[i]) {
            --i;
        } else {
            break;
        }
    }
    return i;
}

/// Peak position around step k by a parabola through the log power of k and its
/// neighbors, at most half a step from k.
float interpolate_peak(const FineSpectrum& s, size_t k) {
    if (k == 0 || k + 1 >= s.power.size()) {
        return s.freq(k);
    }
    const float y0 = std::log(s.power[k - 1] + 1e-30f);
    const float y1 = std::log(s.power[k] + 1e-30f);
    const float y2 = std::log(s.power[k + 1] + 1e-30f);
    const float den = y0 - 2.0f * y1 + y2;
    if (den >= 0.0f) {
        return s.freq(k);
    }
    const float off = std::clamp(0.5f * (y0 - y2) / den, -0.5f, 0.5f);
    return s.freq(k) + off * s.step_hz;
}

} // namespace

size_t FineSpectrum::index(float freq_hz) const {
    const float pos = std::round((freq_hz - lo_hz) / step_hz);
    if (!(pos > 0.0f)) {
        return 0;
    }
    return std::min(static_cast<size_t>(pos), power.size() - 1);
}

FineSpectrum fine_spectrum(const std::vector<AccelSample>& samples, float sample_rate, float lo_hz,
                           float hi_hz, float step_hz) {
    FineSpectrum out;
    if (samples.size() < 4 || !(sample_rate > 0.0f) || !(step_hz > 0.0f) || !(lo_hz > 0.0f)) {
        return out;
    }
    hi_hz = std::min(hi_hz, sample_rate * 0.5f);
    if (!(hi_hz > lo_hz)) {
        return out;
    }
    const auto count = static_cast<size_t>((hi_hz - lo_hz) / step_hz) + 1;

    // HannWindowedSignal takes each axis less its mean, so gravity on one axis
    // leaves no line at 0 Hz to leak into the band.
    const size_t n = samples.size();
    std::vector<float> signal(n);
    auto windowed_axis = [&](float AccelSample::*field) {
        for (size_t i = 0; i < n; ++i) {
            signal[i] = samples[i].*field;
        }
        return HannWindowedSignal(signal.data(), n);
    };
    const std::array<HannWindowedSignal, 3> axes{windowed_axis(&AccelSample::x),
                                                 windowed_axis(&AccelSample::y),
                                                 windowed_axis(&AccelSample::z)};

    out.lo_hz = lo_hz;
    out.step_hz = step_hz;
    std::vector<double> omegas(count);
    for (size_t i = 0; i < count; ++i) {
        omegas[i] = 2.0 * M_PI * static_cast<double>(out.freq(i)) / sample_rate;
    }
    std::vector<std::array<double, 3>> power(count);
    HannWindowedSignal::power(axes, omegas.data(), count, power.data());
    out.power.resize(count);
    for (size_t i = 0; i < count; ++i) {
        out.power[i] = static_cast<float>(power[i][0] + power[i][1] + power[i][2]);
    }
    return out;
}

std::vector<float> running_median_noise(const FineSpectrum& spectrum, float half_width_hz) {
    const size_t n = spectrum.power.size();
    std::vector<float> out(n, 0.0f);
    if (n == 0 || !(spectrum.step_hz > 0.0f)) {
        return out;
    }
    const auto half = static_cast<size_t>(std::max(1.0f, half_width_hz / spectrum.step_hz));
    std::vector<float> window;
    window.reserve(2 * half + 1);
    for (size_t i = 0; i < n; ++i) {
        const size_t a = i > half ? i - half : 0;
        const size_t b = std::min(n, i + half + 1);
        window.assign(spectrum.power.begin() + static_cast<std::ptrdiff_t>(a),
                      spectrum.power.begin() + static_cast<std::ptrdiff_t>(b));
        auto mid = window.begin() + static_cast<std::ptrdiff_t>(window.size() / 2);
        std::nth_element(window.begin(), mid, window.end());
        out[i] = *mid;
    }
    return out;
}

void pluck_spectrum_band(float target_hz, float* lo_hz, float* hi_hz) {
    if (lo_hz == nullptr || hi_hz == nullptr) {
        return;
    }
    *lo_hz = std::max(1.0f, kToneBandLo * target_hz - kBandMarginHz);
    *hi_hz = 2.0f * tone_hi(target_hz, 0.0f) + kBandMarginHz;
}

namespace {

/// Median power per step over windows of n samples, a quarter window apart.
std::vector<float> median_over_windows(const std::vector<AccelSample>& samples, float sample_rate,
                                       size_t n, float lo_hz, float hi_hz) {
    std::vector<std::vector<float>> specs;
    for (size_t k = 0; k + n <= samples.size(); k += std::max<size_t>(1, n / 4)) {
        const std::vector<AccelSample> seg(samples.begin() + static_cast<std::ptrdiff_t>(k),
                                           samples.begin() + static_cast<std::ptrdiff_t>(k + n));
        specs.push_back(fine_spectrum(seg, sample_rate, lo_hz, hi_hz).power);
    }
    if (specs.empty() || specs.front().empty()) {
        return {};
    }
    std::vector<float> out(specs.front().size());
    std::vector<float> column(specs.size());
    for (size_t i = 0; i < out.size(); ++i) {
        for (size_t w = 0; w < specs.size(); ++w) {
            column[w] = specs[w][i];
        }
        auto mid = column.begin() + static_cast<std::ptrdiff_t>(column.size() / 2);
        std::nth_element(column.begin(), mid, column.end());
        out[i] = *mid;
    }
    return out;
}

/// Steady lines in a quiet recording, after Chordata's steady_lines: tops well over
/// the floor around them, the skirt of a far louder line beside them dropped, each
/// line's core marked and widened for a fan's wandering speed.
void find_steady_lines(const std::vector<AccelSample>& quiet, float sample_rate,
                       PluckBackground& bg) {
    const auto seg = static_cast<size_t>(
        std::min(kSteadyWindowS * sample_rate, static_cast<float>(quiet.size()) / 1.5f));
    if (seg < static_cast<size_t>(0.25f * sample_rate)) {
        return;
    }
    FineSpectrum spec = bg.noise; // the same grid
    spec.power = median_over_windows(quiet, sample_rate, seg, bg.noise.lo_hz,
                                     bg.noise.freq(bg.noise.power.size() - 1));
    if (spec.power.size() != bg.noise.power.size()) {
        return;
    }
    const std::vector<float> floor = running_median_noise(spec, kSteadyFloorHalfWidthHz);
    const auto& p = spec.power;
    const size_t n = p.size();

    std::vector<size_t> tops;
    for (size_t k = 1; k + 1 < n; ++k) {
        if (p[k] > kSteadyLineOverFloor * floor[k] && p[k] >= p[k - 1] && p[k] >= p[k + 1]) {
            tops.push_back(k);
        }
    }
    std::sort(tops.begin(), tops.end(), [&](size_t a, size_t b) { return p[a] > p[b]; });

    // A fan's wandering speed leaves smaller tops close beside its line, and the
    // window's sidelobes leave faint ones further out: both are that line's skirt.
    // A real line that faint beside a loud one hides nothing anyway.
    constexpr float kWanderReachHz = 4.0f;
    constexpr float kWanderDrop = 30.0f; // 15 dB
    constexpr float kSidelobeReachHz = 10.0f;
    constexpr float kSidelobeDrop = 1000.0f; // 30 dB
    const auto wander = static_cast<size_t>(kSteadyWanderHz / spec.step_hz);
    std::vector<size_t> kept;
    for (const size_t k : tops) {
        const bool skirt = std::any_of(kept.begin(), kept.end(), [&](size_t m) {
            const float apart = std::fabs(spec.freq(k) - spec.freq(m));
            return (apart <= kWanderReachHz && p[k] * kWanderDrop < p[m]) ||
                   (apart <= kSidelobeReachHz && p[k] * kSidelobeDrop < p[m]);
        });
        if (skirt) {
            continue;
        }
        kept.push_back(k);
        size_t i = k;
        while (i > 0 && p[i - 1] >= p[k] / kSteadyCoreDrop) {
            --i;
        }
        size_t j = k;
        while (j + 1 < n && p[j + 1] >= p[k] / kSteadyCoreDrop) {
            ++j;
        }
        const size_t a = i > wander ? i - wander : 0;
        const size_t b = std::min(n - 1, j + wander);
        for (size_t s = a; s <= b; ++s) {
            bg.steady[s] = true;
        }
        bg.lines.push_back({spec.freq(k), db(p[k] / std::max(floor[k], 1e-30f))});
    }
    std::sort(bg.lines.begin(), bg.lines.end(),
              [](const auto& a, const auto& b) { return a.freq_hz < b.freq_hz; });
}

} // namespace

PluckBackground learn_background(const std::vector<AccelSample>& quiet, float sample_rate,
                                 float target_hz, size_t window_samples) {
    PluckBackground bg;
    if (!(sample_rate > 0.0f) || !(target_hz > 0.0f) || window_samples < 4 ||
        quiet.size() < window_samples) {
        return bg;
    }
    float lo = 0.0f, hi = 0.0f;
    pluck_spectrum_band(target_hz, &lo, &hi);
    bg.noise.power = median_over_windows(quiet, sample_rate, window_samples, lo, hi);
    if (bg.noise.power.empty()) {
        return bg;
    }
    bg.noise.lo_hz = lo;
    bg.noise.step_hz = kFineStepHz;
    bg.window_s = static_cast<float>(window_samples) / sample_rate;
    bg.steady.assign(bg.noise.power.size(), false);
    find_steady_lines(quiet, sample_rate, bg);
    spdlog::debug("[PluckEngine] background: {} steps, {} steady line(s)", bg.noise.power.size(),
                  bg.lines.size());
    return bg;
}

std::vector<float> hum_near_tone(const PluckBackground& background, float target_hz) {
    std::vector<float> out;
    if (!background.valid() || !(background.window_s > 0.0f)) {
        return out;
    }
    // A Hann window of T seconds spreads a line about 1/T Hz either side.
    const float reach = 1.0f / background.window_s + 1.0f;
    for (const auto& line : background.lines) {
        const bool near = std::fabs(line.freq_hz - target_hz) <= reach ||
                          std::fabs(line.freq_hz - 2.0f * target_hz) <= reach;
        if (near && line.over_floor_db >= kHumDb) {
            out.push_back(line.freq_hz);
        }
    }
    return out;
}

PluckReading read_pluck(const std::vector<AccelSample>& samples, float sample_rate, float target_hz,
                        const PluckBackground* background) {
    PluckReading out;
    if (samples.size() < 4 || !(sample_rate > 0.0f) || !(target_hz > 0.0f)) {
        return out;
    }
    float lo = 0.0f, hi = 0.0f;
    pluck_spectrum_band(target_hz, &lo, &hi);
    const FineSpectrum s = fine_spectrum(samples, sample_rate, lo, hi);
    if (s.empty()) {
        return out;
    }

    // Power grows with the window's length, so only a background learned on windows
    // of this length is this pluck's noise.
    std::vector<float> self_noise;
    const std::vector<float>* noise = nullptr;
    if (background == nullptr) {
        self_noise = running_median_noise(s, kSelfNoiseHalfWidthHz);
        noise = &self_noise;
    } else if (background->noise.power.size() != s.power.size() ||
               std::fabs(background->window_s * sample_rate - static_cast<float>(samples.size())) >
                   1.0f) {
        spdlog::warn("[PluckEngine] background learned for {} steps over {:.3f} s, the pluck has "
                     "{} steps over {:.3f} s: not this pluck's background",
                     background->noise.power.size(), background->window_s, s.power.size(),
                     static_cast<float>(samples.size()) / sample_rate);
        return out;
    } else {
        noise = &background->noise.power;
    }

    const auto n = static_cast<long>(s.power.size());
    std::vector<float> snr(s.power.size());
    for (size_t i = 0; i < snr.size(); ++i) {
        snr[i] = s.power[i] / std::max((*noise)[i], 1e-30f);
    }
    auto twice_snr = [&](size_t k2) {
        float best = 0.0f;
        for (long d = -kTwiceReachSteps; d <= kTwiceReachSteps; ++d) {
            const long j = static_cast<long>(k2) + d;
            if (j >= 0 && j < n) {
                best = std::max(best, snr[static_cast<size_t>(j)]);
            }
        }
        return best;
    };

    // The tone where F and 2F together stand highest above the noise. log1p keeps
    // one huge line from outscoring a pair that are both clearly there.
    const float band_lo = kToneBandLo * target_hz;
    const float band_hi = tone_hi(target_hz, sample_rate);
    double best_score = -1.0;
    size_t best = 0;
    for (size_t i = s.index(band_lo); i < s.power.size() && s.freq(i) <= band_hi; ++i) {
        const size_t k2 = s.index(2.0f * s.freq(i));
        if (2.0f * s.freq(i) > s.freq(s.power.size() - 1)) {
            break;
        }
        const double score = std::log1p(static_cast<double>(snr[i])) +
                             std::log1p(static_cast<double>(twice_snr(k2)));
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best_score <= 0.0) {
        return out;
    }

    const size_t k2 = s.index(2.0f * s.freq(best));
    const float s1 = snr[best];
    const float s2 = twice_snr(k2);
    out.found = true;
    out.tone_db = db(s1);
    out.twice_db = db(s2);
    out.clear = std::max(out.tone_db, out.twice_db) >= kStrongDb &&
                std::min(out.tone_db, out.twice_db) >= kWeakDb;

    // The stronger line places the reading: it stands furthest out of the noise, so
    // its peak is the least pulled by whatever rings beside it.
    const auto climb_steps = static_cast<long>(kClimbHz / s.step_hz);
    if (s1 >= s2) {
        out.line = PluckLine::TONE;
        out.frequency_hz = interpolate_peak(s, climb(s.power, best, climb_steps));
    } else {
        out.line = PluckLine::TWICE_TONE;
        out.frequency_hz = interpolate_peak(s, climb(s.power, k2, 2 * climb_steps)) / 2.0f;
    }

    spdlog::debug("[PluckEngine] {:.2f} Hz from {} (F {:.1f} dB, 2F {:.1f} dB): {}",
                  out.frequency_hz, out.line == PluckLine::TONE ? "F" : "2F", out.tone_db,
                  out.twice_db, out.clear ? "clear" : "not clear");
    return out;
}

} // namespace helix::calibration
