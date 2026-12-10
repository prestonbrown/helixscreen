// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "render_scale.h"

#include "core/text_io.h"
#include "display_metrics.h"

#include <cstring>

namespace {

constexpr int kLogicalWidthMax = 1920;
constexpr float kCandidates[] = {1.0f, 1.5f, 2.0f, 3.0f, 4.0f};
constexpr float kNativeScaleMaxDpi = 225.0f;
constexpr float kHdpiScaleMaxDpi = 260.0f;
constexpr float kScaleMin = 1.0f;
constexpr float kScaleMax = 4.0f;
constexpr float kUiScaleMax = static_cast<float>(helix::DisplayMetrics::kMaxScale);
/// Most pixels Android renders in software per frame: a 1080p canvas.
constexpr int64_t kAndroidCanvasPixelsMax = 1920 * 1080;

int g_android_render_scale_setting = 0;

float minimum_scale_for(float ddpi) {
    if (ddpi > 0.0f && ddpi <= kNativeScaleMaxDpi)
        return 1.0f;
    if (ddpi > kNativeScaleMaxDpi && ddpi <= kHdpiScaleMaxDpi)
        return 1.5f;
    return 2.0f;
}

/// Floor division for a numerator that may be negative and a positive divisor.
int64_t floor_div(int64_t num, int64_t den) {
    const int64_t q = num / den;
    return (num % den != 0 && num < 0) ? q - 1 : q;
}

/// Byte offset of display pixel (x, y) from the area's first pixel.
struct Separable {
    // offset = col_mul * panel_x + row_mul * panel_y + base, split so the column
    // half can be tabled once per flush and the row half added once per row.
    int64_t col_mul;
    int64_t row_mul;
    int64_t base;
};

/// The inverse of helix::render_rotate_area() for one pixel, as byte offsets into
/// the area's buffer. Panel (px, py) is display:
///   0: (px, py)   90: (lh-1-py, px)   180: (lw-1-px, lh-1-py)   270: (py, lw-1-px)
Separable source_offsets(const helix_render_blit_t& b) {
    const int64_t ps = b.px_size;
    const int64_t st = b.src_stride;
    const int64_t ax = b.area.x1;
    const int64_t ay = b.area.y1;
    switch (b.quarter_turns & 3) {
    case 1: // x = lh-1-py, y = px
        return {st, -ps, (b.logical_h - 1 - ax) * ps - ay * st};
    case 2: // x = lw-1-px, y = lh-1-py
        return {-ps, -st, (b.logical_w - 1 - ax) * ps + (b.logical_h - 1 - ay) * st};
    case 3: // x = py, y = lw-1-px
        return {-st, ps, -ax * ps + (b.logical_w - 1 - ay) * st};
    default:
        return {ps, st, -ax * ps - ay * st};
    }
}

inline uint32_t swap_rb_32(uint32_t px) {
    return (px & 0xFF00FF00u) | ((px >> 16) & 0xFFu) | ((px & 0xFFu) << 16);
}

inline uint16_t swap_rb_16(uint16_t px) {
    return static_cast<uint16_t>(((px & 0x1Fu) << 11) | (px & 0x07E0u) | ((px >> 11) & 0x1Fu));
}

} // namespace

extern "C" int helix_render_logical_size(int native, float scale) {
    return static_cast<int>(static_cast<float>(native) / scale + 0.5f);
}

extern "C" float helix_render_scale_for_density(int native_w, float ddpi) {
    const float minimum = minimum_scale_for(ddpi);
    for (float s : kCandidates) {
        if (s >= minimum && helix_render_logical_size(native_w, s) < kLogicalWidthMax)
            return s;
    }
    return kCandidates[sizeof(kCandidates) / sizeof(kCandidates[0]) - 1];
}

extern "C" float helix_android_render_scale_for(int native_w, int native_h, float ddpi,
                                                int setting_percent) {
    if (setting_percent >= helix::kRenderScalePercentMin &&
        setting_percent <= helix::kRenderScalePercentMax)
        return static_cast<float>(setting_percent) / 100.0f;
    const float layout = helix_render_scale_for_density(native_w, ddpi);
    for (float s : kCandidates) {
        if (s >= layout)
            break;
        const int64_t pixels = static_cast<int64_t>(helix_render_logical_size(native_w, s)) *
                               helix_render_logical_size(native_h, s);
        if (layout / s <= kUiScaleMax && pixels <= kAndroidCanvasPixelsMax)
            return s;
    }
    return layout;
}

extern "C" void helix_android_set_render_scale_setting(int setting_percent) {
    g_android_render_scale_setting = setting_percent;
}

extern "C" float helix_android_render_scale(int native_w, int native_h, float ddpi) {
    return helix_android_render_scale_for(native_w, native_h, ddpi, g_android_render_scale_setting);
}

extern "C" float helix_android_ui_scale_factor(int native_w, float ddpi, float render_scale) {
    if (render_scale <= 0.0f)
        return 1.0f;
    const float factor = helix_render_scale_for_density(native_w, ddpi) / render_scale;
    return factor < 1.0f ? 1.0f : factor;
}

int32_t helix::render_native_to_logical(int32_t native, int32_t native_len, int32_t logical_len) {
    return static_cast<int32_t>(floor_div((2 * static_cast<int64_t>(native) + 1) * logical_len,
                                          2 * static_cast<int64_t>(native_len)));
}

int32_t helix::render_native_start(int32_t logical, int32_t logical_len, int32_t native_len) {
    // Smallest n with (n + 0.5) * L / N >= logical: n >= (2 * logical * N - L) / 2L.
    const int64_t num = 2 * static_cast<int64_t>(logical) * native_len - logical_len;
    const int64_t den = 2 * static_cast<int64_t>(logical_len);
    const int64_t n = -floor_div(-num, den);
    return static_cast<int32_t>(n < 0 ? 0 : n);
}

void helix::render_rotate_area(helix_render_rect_t* area, int quarter_turns, int32_t panel_w,
                               int32_t panel_h) {
    const helix_render_rect_t a = *area;
    switch (quarter_turns & 3) {
    case 1:
        *area = {a.y1, panel_h - 1 - a.x2, a.y2, panel_h - 1 - a.x1};
        break;
    case 2:
        *area = {panel_w - 1 - a.x2, panel_h - 1 - a.y2, panel_w - 1 - a.x1, panel_h - 1 - a.y1};
        break;
    case 3:
        *area = {panel_w - 1 - a.y2, a.x1, panel_w - 1 - a.y1, a.x2};
        break;
    default:
        break;
    }
}

extern "C" helix_render_rect_t helix_render_blit(const helix_render_blit_t* b) {
    helix_render_rect_t panel = b->area;
    helix::render_rotate_area(&panel, b->quarter_turns, b->logical_w, b->logical_h);

    // Clip to the panel: an area LVGL hands over is inside it, but the table below
    // must never index past the scratch.
    if (panel.x1 < 0)
        panel.x1 = 0;
    if (panel.y1 < 0)
        panel.y1 = 0;
    if (panel.x2 > b->logical_w - 1)
        panel.x2 = b->logical_w - 1;
    if (panel.y2 > b->logical_h - 1)
        panel.y2 = b->logical_h - 1;

    helix_render_rect_t out{};
    out.x1 = helix::render_native_start(panel.x1, b->logical_w, b->native_w);
    out.x2 = helix::render_native_start(panel.x2 + 1, b->logical_w, b->native_w) - 1;
    out.y1 = helix::render_native_start(panel.y1, b->logical_h, b->native_h);
    out.y2 = helix::render_native_start(panel.y2 + 1, b->logical_h, b->native_h) - 1;
    if (out.x2 < out.x1 || out.y2 < out.y1)
        return out;

    const Separable off = source_offsets(*b);
    const int32_t width = out.x2 - out.x1 + 1;
    int32_t* col = b->col_scratch;
    for (int32_t i = 0; i < width; ++i) {
        const int32_t px = helix::render_native_to_logical(out.x1 + i, b->native_w, b->logical_w);
        col[i] = static_cast<int32_t>(off.col_mul * px);
    }

    const uint32_t ps = b->px_size;
    uint8_t* row_dst =
        b->dst + static_cast<int64_t>(out.y1) * b->dst_stride + static_cast<int64_t>(out.x1) * ps;
    int32_t last_py = -1;
    const uint8_t* row_src = nullptr;
    for (int32_t y = out.y1; y <= out.y2; ++y, row_dst += b->dst_stride) {
        const int32_t py = helix::render_native_to_logical(y, b->native_h, b->logical_h);
        if (py != last_py) {
            row_src = b->src + off.row_mul * py + off.base;
            last_py = py;
        }
        if (ps == 4) {
            auto* d = reinterpret_cast<uint32_t*>(row_dst);
            if (b->swap_rb) {
                for (int32_t i = 0; i < width; ++i) {
                    uint32_t v;
                    std::memcpy(&v, row_src + col[i], 4);
                    d[i] = swap_rb_32(v);
                }
            } else {
                for (int32_t i = 0; i < width; ++i)
                    std::memcpy(&d[i], row_src + col[i], 4);
            }
        } else if (ps == 2) {
            auto* d = reinterpret_cast<uint16_t*>(row_dst);
            for (int32_t i = 0; i < width; ++i) {
                uint16_t v;
                std::memcpy(&v, row_src + col[i], 2);
                d[i] = b->swap_rb ? swap_rb_16(v) : v;
            }
        } else {
            for (int32_t i = 0; i < width; ++i) {
                const uint8_t* s = row_src + col[i];
                uint8_t* d = row_dst + static_cast<int64_t>(i) * ps;
                if (b->swap_rb && ps == 3) {
                    d[0] = s[2];
                    d[1] = s[1];
                    d[2] = s[0];
                } else {
                    std::memcpy(d, s, ps);
                }
            }
        }
    }
    return out;
}

namespace helix {

float resolve_linux_render_scale(const char* env_value, int setting_percent) {
    if (env_value != nullptr) {
        if (const auto v = text_io::parse_leading<float>(env_value)) {
            // A factor ("1.5") or a percent ("150").
            const float scale = *v >= 10.0f ? *v / 100.0f : *v;
            if (scale >= kScaleMin && scale <= kScaleMax)
                return scale;
        }
    }
    if (setting_percent >= kRenderScalePercentMin && setting_percent <= kRenderScalePercentMax)
        return static_cast<float>(setting_percent) / 100.0f;
    return 1.0f;
}

} // namespace helix
