// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_ink.h"

#include "ui_swatch.h"

#include "filament_color_mode.h"

#include <algorithm>
#include <cmath>

namespace helix::ui {

bool FilamentInk::operator==(const FilamentInk& o) const {
    if (mode != o.mode || count != o.count)
        return false;
    for (int i = 0; i < count; ++i)
        if (rgb[i] != o.rgb[i])
            return false;
    return true;
}

FilamentInk make_ink(const std::string& colors_csv, const std::string& mode) {
    FilamentInk ink;
    const std::string m = helix::color_mode::normalize(mode);
    if (m.empty())
        return ink;
    const auto colors = parse_multi_colors(colors_csv);
    if (colors.size() < 2)
        return ink;
    ink.mode = (m == helix::color_mode::kGradient) ? InkMode::Gradient : InkMode::Coaxial;
    ink.count = (uint8_t)std::min<size_t>(colors.size(), kInkMaxColors);
    for (int i = 0; i < ink.count; ++i)
        ink.rgb[i] = lv_color_to_u32(colors[(size_t)i]) & 0xFFFFFF;
    return ink;
}

float ink_period(int32_t gauge) {
    return kInkPeriodPx * (float)std::max<int32_t>(gauge, 1) / (float)kInkRefGauge;
}

int ink_coaxial_index(int32_t x, int32_t width, int n, float s, float period) {
    if (n <= 0 || width <= 0 || period <= 0.0f)
        return 0;
    const float turn = std::fmod(std::max(s, 0.0f), period) / period;
    const int idx = (int)std::floor((float)x * (float)n / (float)width + turn * (float)n);
    return ((idx % n) + n) % n;
}

uint32_t ink_gradient_rgb(const FilamentInk& ink, float s, float period) {
    if (ink.count == 0)
        return 0;
    if (ink.count == 1 || period <= 0.0f)
        return ink.rgb[0];
    const float t = std::max(s, 0.0f) / period;
    const int i = (int)std::floor(t) % ink.count;
    const float f = t - std::floor(t);
    const uint32_t a = ink.rgb[i];
    const uint32_t b = ink.rgb[(i + 1) % ink.count];
    uint32_t out = 0;
    for (int shift = 16; shift >= 0; shift -= 8) {
        const float ca = (float)((a >> shift) & 0xFF);
        const float cb = (float)((b >> shift) & 0xFF);
        out |= (uint32_t)std::lround(ca + (cb - ca) * f) << shift;
    }
    return out;
}

} // namespace helix::ui
