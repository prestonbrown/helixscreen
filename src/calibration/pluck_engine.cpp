// SPDX-License-Identifier: GPL-3.0-or-later

#include "pluck_engine.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <limits>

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

namespace {

/// In-place radix-2 FFT; size a power of two.
/// In-place radix-2 FFT of a power-of-two buffer; tw[j] = e^{-2 pi i j / a.size()}.
void fft(std::vector<std::complex<double>>& a, const std::vector<std::complex<double>>& tw) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(a[i], a[j]);
        }
    }
    // Real arithmetic: std::complex's operator* checks every product for inf and NaN.
    for (size_t len = 2; len <= n; len <<= 1) {
        const size_t half = len / 2;
        const size_t stride = n / len;
        for (size_t i = 0; i < n; i += len) {
            for (size_t k = 0; k < half; ++k) {
                const double wr = tw[k * stride].real();
                const double wi = tw[k * stride].imag();
                const double br = a[i + k + half].real();
                const double bi = a[i + k + half].imag();
                const double vr = br * wr - bi * wi;
                const double vi = br * wi + bi * wr;
                const double ur = a[i + k].real();
                const double ui = a[i + k].imag();
                a[i + k] = {ur + vr, ui + vi};
                a[i + k + half] = {ur - vr, ui - vi};
            }
        }
    }
}

/// The DFT of @p x zero-padded to @p n points (a power of two, at least x.size()), at bins
/// k0..k1 only: at[k - k0] = X[k] and, when @p mirror is given, mirror[k - k0] = X[(n - k) % n].
///
/// The padded transform is L = n / n2 transforms of n2 points, n2 the power of two that holds
/// x: X[L q + r] = sum_i (x_i e^{-2 pi i r i / n}) e^{-2 pi i q i / n2}. That is fewer
/// multiplies than one n-point transform, and holds n2 points instead of n.
void padded_bins(const std::vector<std::complex<double>>& x, size_t n, size_t k0, size_t k1,
                 std::vector<std::complex<double>>& at, std::vector<std::complex<double>>* mirror) {
    const size_t m = x.size();
    size_t n2 = 1;
    while (n2 < m) {
        n2 <<= 1;
    }
    const size_t L = n / n2;
    std::vector<std::complex<double>> tw(n2 / 2);
    for (size_t j = 0; j < tw.size(); ++j) {
        tw[j] = std::polar(1.0, -2.0 * M_PI * static_cast<double>(j) / static_cast<double>(n2));
    }
    at.assign(k1 - k0 + 1, {});
    if (mirror) {
        mirror->assign(k1 - k0 + 1, {});
    }
    std::vector<std::complex<double>> buf(n2);
    for (size_t r = 0; r < L; ++r) {
        const double sr = std::cos(-2.0 * M_PI * static_cast<double>(r) / static_cast<double>(n));
        const double si = std::sin(-2.0 * M_PI * static_cast<double>(r) / static_cast<double>(n));
        double wr = 1.0;
        double wi = 0.0;
        for (size_t i = 0; i < m; ++i) {
            const double xr = x[i].real();
            const double xi = x[i].imag();
            buf[i] = {xr * wr - xi * wi, xr * wi + xi * wr};
            const double next = wr * sr - wi * si;
            wi = wr * si + wi * sr;
            wr = next;
        }
        std::fill(buf.begin() + static_cast<std::ptrdiff_t>(m), buf.end(),
                  std::complex<double>(0.0, 0.0));
        fft(buf, tw);
        // Bin L q + r is this pass's q-th output.
        for (size_t k = k0 + (r + L - k0 % L) % L; k <= k1; k += L) {
            at[k - k0] = buf[k / L];
        }
        if (mirror) {
            // (n - k) % n has residue r when k has residue (L - r) % L.
            const size_t want = (L - r) % L;
            for (size_t k = k0 + (want + L - k0 % L) % L; k <= k1; k += L) {
                (*mirror)[k - k0] = buf[((n - k) % n) / L];
            }
        }
    }
}

/// One axis less its mean, times the Hann window HannWindowedSignal uses.
void hann_axis(const std::vector<AccelSample>& samples, float AccelSample::*field,
               std::vector<double>& out) {
    const size_t n = samples.size();
    double mean = 0.0;
    for (const auto& s : samples) {
        mean += s.*field;
    }
    mean /= static_cast<double>(n);
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const double w =
            0.5 - 0.5 * std::cos(2.0 * M_PI * static_cast<double>(i) / static_cast<double>(n - 1));
        out[i] = (static_cast<double>(samples[i].*field) - mean) * w;
    }
}

} // namespace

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
    // Zero padding to N points puts the DFT's bins rate / N apart: the power at each
    // bin is the windowed signal's power at that frequency, the same as the direct sum.
    size_t n = 1;
    while (static_cast<float>(n) < sample_rate / step_hz || n < samples.size()) {
        n <<= 1;
    }
    const double bin_hz = static_cast<double>(sample_rate) / static_cast<double>(n);
    const auto k0 = static_cast<size_t>(std::ceil(lo_hz / bin_hz - 1e-6));
    const auto k1 = std::min(n / 2, static_cast<size_t>(std::floor(hi_hz / bin_hz + 1e-6)));
    if (k1 < k0) {
        return out;
    }

    // Two real axes share one complex transform (x + iy), split by the symmetry of a
    // real signal's spectrum; z takes a second. Only the band's bins are kept.
    std::vector<double> axis_a, axis_b;
    hann_axis(samples, &AccelSample::x, axis_a);
    hann_axis(samples, &AccelSample::y, axis_b);
    std::vector<std::complex<double>> x(samples.size());
    for (size_t i = 0; i < samples.size(); ++i) {
        x[i] = {axis_a[i], axis_b[i]};
    }
    std::vector<std::complex<double>> at, mirror;
    padded_bins(x, n, k0, k1, at, &mirror);

    out.lo_hz = static_cast<float>(static_cast<double>(k0) * bin_hz);
    out.step_hz = static_cast<float>(bin_hz);
    std::vector<double> power(k1 - k0 + 1);
    for (size_t k = k0; k <= k1; ++k) {
        const std::complex<double> a = at[k - k0];
        const std::complex<double> b = std::conj(mirror[k - k0]);
        power[k - k0] = std::norm(a + b) / 4.0 + std::norm(a - b) / 4.0;
    }

    hann_axis(samples, &AccelSample::z, axis_a);
    for (size_t i = 0; i < samples.size(); ++i) {
        x[i] = {axis_a[i], 0.0};
    }
    padded_bins(x, n, k0, k1, at, nullptr);
    out.power.resize(power.size());
    for (size_t k = k0; k <= k1; ++k) {
        out.power[k - k0] = static_cast<float>(power[k - k0] + std::norm(at[k - k0]));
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
    auto median_at = [&](size_t i) {
        const size_t a = i > half ? i - half : 0;
        const size_t b = std::min(n, i + half + 1);
        window.assign(spectrum.power.begin() + static_cast<std::ptrdiff_t>(a),
                      spectrum.power.begin() + static_cast<std::ptrdiff_t>(b));
        auto mid = window.begin() + static_cast<std::ptrdiff_t>(window.size() / 2);
        std::nth_element(window.begin(), mid, window.end());
        return *mid;
    };
    // The median over a window this wide moves little from one step to the next:
    // it is taken every stride steps and drawn straight between.
    const size_t stride = std::max<size_t>(1, half / 40);
    size_t prev = 0;
    float prev_value = median_at(0);
    out[0] = prev_value;
    while (prev + 1 < n) {
        const size_t next = std::min(n - 1, prev + stride);
        const float next_value = median_at(next);
        for (size_t i = prev + 1; i <= next; ++i) {
            const float t = static_cast<float>(i - prev) / static_cast<float>(next - prev);
            out[i] = prev_value + t * (next_value - prev_value);
        }
        prev = next;
        prev_value = next_value;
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
FineSpectrum median_over_windows(const std::vector<AccelSample>& samples, float sample_rate,
                                 size_t n, float lo_hz, float hi_hz) {
    FineSpectrum grid;
    std::vector<std::vector<float>> specs;
    for (size_t k = 0; k + n <= samples.size(); k += std::max<size_t>(1, n / 4)) {
        const std::vector<AccelSample> seg(samples.begin() + static_cast<std::ptrdiff_t>(k),
                                           samples.begin() + static_cast<std::ptrdiff_t>(k + n));
        FineSpectrum spec = fine_spectrum(seg, sample_rate, lo_hz, hi_hz);
        if (specs.empty()) {
            grid.lo_hz = spec.lo_hz;
            grid.step_hz = spec.step_hz;
        }
        specs.push_back(std::move(spec.power));
    }
    if (specs.empty() || specs.front().empty()) {
        return {};
    }
    std::vector<float>& out = grid.power;
    out.resize(specs.front().size());
    std::vector<float> column(specs.size());
    for (size_t i = 0; i < out.size(); ++i) {
        for (size_t w = 0; w < specs.size(); ++w) {
            column[w] = specs[w][i];
        }
        auto mid = column.begin() + static_cast<std::ptrdiff_t>(column.size() / 2);
        std::nth_element(column.begin(), mid, column.end());
        out[i] = *mid;
    }
    return grid;
}

/// Steady lines in a quiet recording, after Chordata's steady_lines: tops well over
/// the floor around them, the skirt of a far louder line beside them dropped, each
/// line's core marked and widened for a fan's wandering speed.
void find_steady_lines(const std::vector<AccelSample>& quiet, float sample_rate, float lo_hz,
                       float hi_hz, PluckBackground& bg) {
    const auto seg = static_cast<size_t>(
        std::min(kSteadyWindowS * sample_rate, static_cast<float>(quiet.size()) / 1.5f));
    if (seg < static_cast<size_t>(0.25f * sample_rate)) {
        return;
    }
    const FineSpectrum spec = median_over_windows(quiet, sample_rate, seg, lo_hz, hi_hz);
    if (spec.power.size() != bg.noise.power.size() || spec.lo_hz != bg.noise.lo_hz) {
        return; // not the noise's grid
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
    bg.noise = median_over_windows(quiet, sample_rate, window_samples, lo, hi);
    if (bg.noise.power.empty()) {
        return bg;
    }
    bg.window_s = static_cast<float>(window_samples) / sample_rate;
    bg.steady.assign(bg.noise.power.size(), false);
    find_steady_lines(quiet, sample_rate, lo, hi, bg);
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

namespace {

/// The noise a window is judged against: the background when it was learned for this
/// window's grid and length, the spectrum's own running median without one, and null
/// for a background of another grid.
const std::vector<float>* window_noise(const FineSpectrum& s, size_t samples, float sample_rate,
                                       const PluckBackground* background,
                                       std::vector<float>& self_noise) {
    if (background == nullptr) {
        self_noise = running_median_noise(s, kSelfNoiseHalfWidthHz);
        return &self_noise;
    }
    // Power grows with the window's length, so only a background learned on windows
    // of this length is this window's noise.
    if (background->noise.power.size() != s.power.size() || background->noise.lo_hz != s.lo_hz ||
        std::fabs(background->window_s * sample_rate - static_cast<float>(samples)) > 1.0f) {
        spdlog::warn("[PluckEngine] background learned for {} steps over {:.3f} s, the window has "
                     "{} steps over {:.3f} s: not this window's background",
                     background->noise.power.size(), background->window_s, s.power.size(),
                     static_cast<float>(samples) / sample_rate);
        return nullptr;
    }
    return &background->noise.power;
}

/// The highest step from lo_hz to hi_hz, clamped to the spectrum.
size_t highest_step_between(const FineSpectrum& s, float lo_hz, float hi_hz) {
    const auto n = static_cast<long>(s.power.size());
    const long a = std::clamp(static_cast<long>(s.index(lo_hz)), 0L, n - 1);
    const long b = std::clamp(static_cast<long>(s.index(hi_hz)), a, n - 1);
    size_t best = static_cast<size_t>(a);
    for (long j = a; j <= b; ++j) {
        if (s.power[static_cast<size_t>(j)] > s.power[best]) {
            best = static_cast<size_t>(j);
        }
    }
    return best;
}

/// A belt's twice-the-tone runs sharp of exactly 2F, never flat, the more so on a short
/// stiff span (a V0's 71.2 Hz belt rings its second line at 142.6-143.5 Hz): its partner
/// is looked for from 0.6 Hz under 2F to 1% over it.
constexpr float kPartnerNearHz = 0.6f;
constexpr float kPartnerSharpFrac = 0.01f;

/// The step of the line twice base_hz would be, if base_hz is a belt's tone.
size_t twice_step(const FineSpectrum& s, float base_hz) {
    const float at = 2.0f * base_hz;
    return highest_step_between(s, at - kPartnerNearHz,
                                at + std::max(kPartnerNearHz, kPartnerSharpFrac * at));
}

/// The step of the line half upper_hz would be, if upper_hz is a belt's twice-the-tone.
size_t half_step(const FineSpectrum& s, float upper_hz) {
    const float at = upper_hz / 2.0f;
    return highest_step_between(s, at - std::max(kPartnerNearHz / 2.0f, kPartnerSharpFrac * at),
                                at + kPartnerNearHz / 2.0f);
}

/// The highest step within half_hz of freq_hz.
size_t near_step(const FineSpectrum& s, float freq_hz, float half_hz) {
    const auto reach = static_cast<long>(std::max(1.5f, half_hz / s.step_hz));
    const auto c = static_cast<long>(s.index(freq_hz));
    const auto n = static_cast<long>(s.power.size());
    size_t best = static_cast<size_t>(c);
    for (long j = std::max(0L, c - reach); j <= std::min(n - 1, c + reach); ++j) {
        if (s.power[static_cast<size_t>(j)] > s.power[best]) {
            best = static_cast<size_t>(j);
        }
    }
    return best;
}

/// Full width of the line at step k where it is 6 dB down.
float line_width(const FineSpectrum& s, size_t k) {
    const float level = s.power[k] / 4.0f;
    size_t i = k;
    while (i > 0 && s.power[i] > level) {
        --i;
    }
    size_t j = k;
    while (j + 1 < s.power.size() && s.power[j] > level) {
        ++j;
    }
    return static_cast<float>(j - i) * s.step_hz;
}

/// A window's first and second halves, each against its own running median: how long
/// a line rings is read from how much of it is left in the second half.
struct Halves {
    FineSpectrum early, late;
    std::vector<float> early_noise, late_noise;
    float half_s = 0.0f;

    /// Seconds for the line at freq_hz to fall to 1/e of its level; infinite for a line
    /// as loud in the second half as in the first, 0 for no line there.
    [[nodiscard]] float tau(float freq_hz) const {
        const size_t ke = near_step(early, freq_hz, 0.3f);
        const size_t kl = near_step(late, freq_hz, 0.3f);
        const float ee = early.power[ke] / std::max(early_noise[ke], 1e-30f) - 1.0f;
        const float el = std::max(late.power[kl] / std::max(late_noise[kl], 1e-30f) - 1.0f, 0.1f);
        if (ee + 1.0f < std::pow(10.0f, kWeakDb / 10.0f)) {
            return 0.0f;
        }
        if (ee <= el) {
            return std::numeric_limits<float>::infinity();
        }
        return 2.0f * half_s / std::log(ee / el); // power falls as e^(-2t/tau)
    }
    /// The line at freq_hz is still there, kWeakDb clear, in the second half.
    [[nodiscard]] bool late_line(float freq_hz) const {
        const size_t k = near_step(late, freq_hz, 0.3f);
        return late.power[k] / std::max(late_noise[k], 1e-30f) >= std::pow(10.0f, kWeakDb / 10.0f);
    }
};

Halves halves_of(const std::vector<AccelSample>& samples, float sample_rate, float lo_hz,
                 float hi_hz) {
    Halves h;
    const size_t half = samples.size() / 2;
    const auto mid = samples.begin() + static_cast<std::ptrdiff_t>(half);
    h.early = fine_spectrum({samples.begin(), mid}, sample_rate, lo_hz, hi_hz);
    h.late =
        fine_spectrum({mid, mid + static_cast<std::ptrdiff_t>(half)}, sample_rate, lo_hz, hi_hz);
    h.early_noise = running_median_noise(h.early, kSelfNoiseHalfWidthHz);
    h.late_noise = running_median_noise(h.late, kSelfNoiseHalfWidthHz);
    h.half_s = static_cast<float>(half) / sample_rate;
    return h;
}

} // namespace

std::vector<ToolheadLine> tap_lines(const std::vector<AccelSample>& ringing, float sample_rate,
                                    float target_hz, const PluckBackground* background) {
    std::vector<ToolheadLine> out;
    if (ringing.size() < 8 || !(sample_rate > 0.0f) || !(target_hz > 0.0f)) {
        return out;
    }
    float lo = 0.0f, hi = 0.0f;
    pluck_spectrum_band(target_hz, &lo, &hi);
    const FineSpectrum s = fine_spectrum(ringing, sample_rate, lo, hi);
    if (s.empty()) {
        return out;
    }
    std::vector<float> self_noise;
    const std::vector<float>* noise =
        window_noise(s, ringing.size(), sample_rate, background, self_noise);
    if (noise == nullptr) {
        return out;
    }
    const Halves halves = halves_of(ringing, sample_rate, lo, hi);
    if (halves.early.power.size() != s.power.size() || halves.late.power.size() != s.power.size()) {
        return out;
    }
    const auto& p = s.power;
    const size_t n = p.size();
    auto snr = [&](size_t k) { return p[k] / std::max((*noise)[k], 1e-30f); };
    const float strong = std::pow(10.0f, kStrongDb / 10.0f);
    const float weak = std::pow(10.0f, kWeakDb / 10.0f);

    // Real lines only: a local maximum over +-3 Hz that clears the strength rule.
    const auto w = static_cast<size_t>(3.0f / s.step_hz);
    auto local_max = [&](size_t k) {
        if (k < w || k + w >= n) {
            return false;
        }
        return p[k] >= *std::max_element(p.begin() + static_cast<std::ptrdiff_t>(k - w),
                                         p.begin() + static_cast<std::ptrdiff_t>(k + w + 1));
    };
    std::vector<size_t> cands;
    for (size_t k = w; k + w < n; ++k) {
        if (local_max(k) && snr(k) >= strong) {
            cands.push_back(k);
        }
    }
    std::sort(cands.begin(), cands.end(), [&](size_t a, size_t b) { return p[a] > p[b]; });

    // A line of its own at step j, clear of the noise: a belt's F or 2F.
    auto own = [&](size_t j) { return snr(j) >= weak && local_max(j); };
    const float top_hz = s.freq(n - 1);
    const auto side = static_cast<size_t>(10.0f / s.step_hz);
    std::vector<size_t> kept;
    for (const size_t k : cands) {
        if (out.size() >= 5) {
            break;
        }
        const float fk = interpolate_peak(s, k);
        if (std::any_of(out.begin(), out.end(), [&](const ToolheadLine& m) {
                return std::fabs(fk - m.freq_hz) <= 3.0f * kTapGuardHz;
            })) {
            continue;
        }
        // Prominent: a dip of 6 dB between it and each stronger line, and 6 dB over
        // the level 10 Hz away, so a strong line's skirt is not a second line.
        const bool prominent = std::all_of(kept.begin(), kept.end(), [&](size_t m) {
            const auto a = static_cast<std::ptrdiff_t>(std::min(k, m));
            const auto b = static_cast<std::ptrdiff_t>(std::max(k, m));
            return p[k] >= 4.0f * *std::min_element(p.begin() + a, p.begin() + b + 1);
        });
        const float beside = std::min(p[k > side ? k - side : 0], p[std::min(n - 1, k + side)]);
        if (!prominent || p[k] < 4.0f * beside) {
            continue;
        }
        if (background != nullptr && background->steady[k]) {
            continue; // a fan
        }
        const float tau = halves.tau(fk);
        // A belt the tap set ringing: a line at twice it, unless that is a knock's
        // click well under a line that dies fast, or a line at half it.
        const size_t j2 = twice_step(s, fk);
        if (2.0f * fk <= top_hz && own(j2)) {
            const bool click =
                tau < kKnockTauS && snr(j2) * std::pow(10.0f, kPullGapDb / 10.0f) <= snr(k);
            if (!click) {
                continue;
            }
        }
        if (fk / 2.0f >= lo && own(half_step(s, fk))) {
            continue;
        }
        if (std::isinf(tau)) {
            continue;
        }
        // Far wider than a mode ringing this long can be (6 dB down: sqrt(3)/(pi tau),
        // plus the window's own spread): the tap's impulse, no mode.
        const float width = line_width(s, k);
        if (tau > 0.0f && width > 2.0f * (std::sqrt(3.0f) / (static_cast<float>(M_PI) * tau) +
                                          1.0f / halves.half_s)) {
            continue;
        }
        kept.push_back(k);
        out.push_back({fk, tau, width, std::clamp(width / 2.0f, kTapGuardHz, kGuardMaxHz)});
    }
    return out;
}

ToolheadPrint learn_toolhead(const std::vector<std::vector<AccelSample>>& taps, float sample_rate,
                             float target_hz, const PluckBackground* background) {
    ToolheadPrint out;
    std::vector<std::vector<ToolheadLine>> rung;
    for (const auto& tap : taps) {
        rung.push_back(tap_lines(tap, sample_rate, target_hz, background));
    }
    auto rings = [](const std::vector<ToolheadLine>& lines, const ToolheadLine& ref) {
        return std::find_if(lines.begin(), lines.end(), [&](const ToolheadLine& z) {
            return std::fabs(z.freq_hz - ref.freq_hz) <= ref.width_hz / 2.0f;
        });
    };
    // The spot's line: the one rung by the most taps (ties: the louder, earlier tap's).
    const ToolheadLine* ref = nullptr;
    int ref_count = 0;
    for (const auto& lines : rung) {
        for (const auto& r : lines) {
            const auto count = std::count_if(rung.begin(), rung.end(), [&](const auto& other) {
                return rings(other, r) != other.end();
            });
            if (count > ref_count) {
                ref = &r;
                ref_count = static_cast<int>(count);
            }
        }
    }
    std::vector<std::vector<ToolheadLine>> good;
    for (const auto& lines : rung) {
        const auto hit = ref != nullptr ? rings(lines, *ref) : lines.end();
        if (hit == lines.end()) {
            ++out.bad;
            out.soft += lines.empty() ? 1 : 0;
            continue;
        }
        ++out.good;
        if (static_cast<int>(good.size()) < kTapsNeeded) {
            std::vector<ToolheadLine> g{*hit};
            for (auto it = lines.begin(); it != lines.end(); ++it) {
                if (it != hit) {
                    g.push_back(*it);
                }
            }
            good.push_back(std::move(g));
        }
    }
    if (good.empty()) {
        spdlog::debug("[PluckEngine] toolhead: no good tap, {} rang nothing", out.soft);
        return out;
    }

    // Lines within twice the least guard across the good taps are one line; it is
    // kept when two taps rang it, or it is the main line.
    struct Rung {
        ToolheadLine line;
        size_t tap;
        bool main;
    };
    std::vector<Rung> all;
    for (size_t t = 0; t < good.size(); ++t) {
        for (size_t i = 0; i < good[t].size(); ++i) {
            all.push_back({good[t][i], t, i == 0});
        }
    }
    std::sort(all.begin(), all.end(),
              [](const Rung& a, const Rung& b) { return a.line.freq_hz < b.line.freq_hz; });
    std::vector<float> mains;
    for (const auto& g : good) {
        mains.push_back(g.front().freq_hz);
    }
    std::sort(mains.begin(), mains.end());
    const float main_hz = mains[mains.size() / 2];

    for (size_t a = 0; a < all.size();) {
        size_t b = a + 1;
        while (b < all.size() &&
               all[b].line.freq_hz - all[b - 1].line.freq_hz <= 2.0f * kTapGuardHz) {
            ++b;
        }
        std::vector<size_t> taps_in;
        std::vector<float> freqs;
        ToolheadLine merged;
        bool has_main = false;
        for (size_t i = a; i < b; ++i) {
            if (std::find(taps_in.begin(), taps_in.end(), all[i].tap) == taps_in.end()) {
                taps_in.push_back(all[i].tap);
            }
            freqs.push_back(all[i].line.freq_hz);
            merged.tau_s = std::max(merged.tau_s, all[i].line.tau_s);
            merged.width_hz = std::max(merged.width_hz, all[i].line.width_hz);
            merged.guard_hz = std::max(merged.guard_hz, all[i].line.guard_hz);
            has_main = has_main || all[i].main;
        }
        if (taps_in.size() >= std::min<size_t>(2, good.size()) || has_main) {
            merged.freq_hz = freqs[freqs.size() / 2];
            out.lines.push_back(merged);
        }
        a = b;
    }
    const auto main =
        std::min_element(out.lines.begin(), out.lines.end(), [&](const auto& x, const auto& y) {
            return std::fabs(x.freq_hz - main_hz) < std::fabs(y.freq_hz - main_hz);
        });
    std::rotate(out.lines.begin(), main, main + 1);
    spdlog::debug("[PluckEngine] toolhead: {} good tap(s), {} bad, main line {:.1f} Hz, {} line(s)",
                  out.good, out.bad, out.lines.front().freq_hz, out.lines.size());
    return out;
}

PluckReading read_pluck(const std::vector<AccelSample>& samples, float sample_rate, float target_hz,
                        const PluckBackground* background, const ToolheadPrint* toolhead,
                        const PluckHints& hints) {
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

    std::vector<float> self_noise;
    const std::vector<float>* noise =
        window_noise(s, samples.size(), sample_rate, background, self_noise);
    if (noise == nullptr) {
        return out;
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

    // The toolhead rings at its own lines with nothing at twice them: near one, a tone
    // counts only with a clear 2F. A 2F on one of them says nothing about a belt, and
    // there a toolhead line can't be told from its own skirt closer than the window
    // resolves (a Hann window of T s spreads a line about 2/T Hz).
    const float strong = std::pow(10.0f, kStrongDb / 10.0f);
    const float resolve = 2.0f * sample_rate / static_cast<float>(samples.size());
    auto guarded = [&](float freq_hz, bool twice) {
        if (toolhead == nullptr) {
            return false;
        }
        return std::any_of(toolhead->lines.begin(), toolhead->lines.end(), [&](const auto& m) {
            const float g = twice ? std::max(m.guard_hz, resolve) : m.guard_hz;
            return std::fabs(freq_hz - m.freq_hz) <= g;
        });
    };
    auto tone_and_twice = [&](size_t i, size_t k2, float* s1, float* s2) {
        *s2 = twice_snr(k2);
        *s1 = guarded(s.freq(i), false) && *s2 < strong ? 0.0f : snr[i];
        if (guarded(s.freq(k2), true)) {
            *s2 = std::min(*s2, *s1);
        }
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
        float s1 = 0.0f, s2 = 0.0f;
        tone_and_twice(i, k2, &s1, &s2);
        const double score =
            std::log1p(static_cast<double>(s1)) + std::log1p(static_cast<double>(s2));
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best_score <= 0.0) {
        return out;
    }

    // How long the lines ring settles the octave of the pick.
    const Halves halves = halves_of(samples, sample_rate, lo, hi);
    const bool timed =
        halves.early.power.size() == s.power.size() && halves.late.power.size() == s.power.size();
    const float weak = std::pow(10.0f, kWeakDb / 10.0f);
    const auto climb_steps = static_cast<long>(kClimbHz / s.step_hz);
    auto line_snr = [&](float freq_hz) {
        if (freq_hz < s.lo_hz || freq_hz > s.freq(s.power.size() - 1)) {
            return 0.0f;
        }
        return snr[near_step(s, freq_hz, 0.3f)];
    };
    // A line of its own, not the skirt of a strong line close by: the top within 1 Hz
    // of it is the top within 3 Hz.
    const auto own_reach = static_cast<size_t>(3.0f / s.step_hz);
    auto own = [&](float freq_hz) {
        const size_t j = near_step(s, freq_hz, 1.0f);
        const auto a = static_cast<std::ptrdiff_t>(j > own_reach ? j - own_reach : 0);
        const auto b = static_cast<std::ptrdiff_t>(std::min(s.power.size() - 1, j + own_reach));
        return s.power[j] >= *std::max_element(s.power.begin() + a, s.power.begin() + b + 1);
    };
    // fl and 2fl ring like a belt's tone and twice it: the tone rings longer (1), dies
    // faster (-1: not a belt's tone), or it can't be told (0).
    // The line twice fl would be, where a belt's runs: a little sharp of 2fl.
    auto twice_of = [&](float fl) { return interpolate_peak(s, twice_step(s, fl)); };
    auto partner_snr = [&](float fl) {
        return 2.0f * fl > s.freq(s.power.size() - 1) ? 0.0f : snr[twice_step(s, fl)];
    };
    auto harmonic = [&](float fl) {
        const float f2 = twice_of(fl);
        if (!timed || guarded(f2, true)) {
            return 0; // twice it is the toolhead ringing: its own time, not the belt's
        }
        const float t1 = halves.tau(fl);
        const float t2 = halves.tau(f2);
        if (t1 == 0.0f || t2 == 0.0f) {
            return 0;
        }
        if (t1 < t2 && halves.late_line(f2)) {
            return -1;
        }
        return t1 >= kHarmonicTauRatio * t2 && halves.late_line(fl) ? 1 : 0;
    };

    float fk = interpolate_peak(s, climb(s.power, best, climb_steps));
    float alt = 0.0f;
    const float lh = interpolate_peak(s, half_step(s, fk));
    if (lh >= band_lo + 2.0f * s.step_hz && line_snr(fk) >= strong && line_snr(lh) >= weak &&
        !guarded(lh, false) && own(lh) && harmonic(lh) == 1) {
        alt = lh; // the pick was the belt's 2F
    }
    if (alt == 0.0f && 2.0f * fk <= band_hi) {
        // Up only on evidence at 4x the pick: the line at twice the pick has its own
        // 2F, and the pick dies faster than it.
        const float f2 = twice_of(fk);
        if (!guarded(f2, false) && line_snr(f2) >= std::max(strong, line_snr(fk)) &&
            partner_snr(f2) >= weak && harmonic(fk) == -1) {
            alt = f2;
        }
    }
    if (alt == 0.0f && harmonic(fk) == -1) {
        spdlog::debug("[PluckEngine] {:.2f} Hz dies faster than twice it: no belt's tone", fk);
        return out;
    }
    if (alt == 0.0f && hints.prev_hz > 0.0f) {
        // The ring times can't tell, or nearly: the octave nearer the belt's last reading.
        auto score = [&](float f) { return std::log1p(line_snr(f)) + std::log1p(partner_snr(f)); };
        const float edge = 2.0f * s.step_hz;
        for (const float at : {fk / 2.0f, 2.0f * fk}) {
            if (at < band_lo + edge || at > band_hi - edge) {
                continue;
            }
            const float c = interpolate_peak(s, at < fk ? half_step(s, fk) : twice_step(s, fk));
            const bool fits = c < fk ? harmonic(c) != -1 : harmonic(fk) != 1;
            if (fits && !guarded(c, false) && line_snr(c) >= weak && partner_snr(c) >= weak &&
                score(c) >= score(fk) - kOctaveTie &&
                std::fabs(std::log(c / hints.prev_hz)) < std::fabs(std::log(fk / hints.prev_hz))) {
                alt = c;
                break;
            }
        }
    }
    if (alt != 0.0f) {
        spdlog::debug("[PluckEngine] octave: {:.2f} Hz read as {:.2f} Hz", fk, alt);
        best = climb(s.power, s.index(alt), climb_steps);
    }

    const size_t k2 = twice_step(s, s.freq(best));
    float s1 = 0.0f, s2 = 0.0f;
    tone_and_twice(best, k2, &s1, &s2);
    out.found = true;
    out.tone_db = db(s1);
    out.twice_db = db(s2);

    // A knock rings the toolhead or the frame at a line that dies fast, with only its
    // click at twice it; a plucked belt's pull stands within the knock gap of its tone
    // (hints.pull_gap_db: kPullGapDb, or wider where the session's own plucks pull weakly).
    // Twice the tone on a toolhead line says nothing about a pull.
    const bool pull = !guarded(s.freq(k2), true) && out.twice_db >= kWeakDb &&
                      out.tone_db < out.twice_db + hints.pull_gap_db;
    // A tau of 0 is no ring time read, not a fast one.
    const float tau = timed ? halves.tau(s.freq(best)) : 0.0f;
    out.knock = tau > 0.0f && out.tone_db >= kStrongDb && !pull && tau < kKnockTauS;
    out.clear = !out.knock && std::max(out.tone_db, out.twice_db) >= kStrongDb &&
                std::min(out.tone_db, out.twice_db) >= kWeakDb;

    // The stronger line places the reading: it stands furthest out of the noise, so
    // its peak is the least pulled by whatever rings beside it.
    if (s1 >= s2) {
        out.line = PluckLine::TONE;
        out.frequency_hz = interpolate_peak(s, climb(s.power, best, climb_steps));
    } else {
        out.line = PluckLine::TWICE_TONE;
        out.frequency_hz = interpolate_peak(s, climb(s.power, k2, 2 * climb_steps)) / 2.0f;
    }

    spdlog::debug("[PluckEngine] {:.2f} Hz from {} (F {:.1f} dB, 2F {:.1f} dB): {}",
                  out.frequency_hz, out.line == PluckLine::TONE ? "F" : "2F", out.tone_db,
                  out.twice_db,
                  out.knock   ? "a knock"
                  : out.clear ? "clear"
                              : "not clear");
    return out;
}

} // namespace helix::calibration
