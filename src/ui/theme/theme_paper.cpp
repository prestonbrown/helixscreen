// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_paper.h"

#include "platform_capabilities.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace helix {

namespace {

/// Tile edge in px. The smaller one repeats sooner but costs a quarter of the memory.
constexpr int kTileFull = 256;
constexpr int kTileSmall = 128;

/// How far each layer moves a color channel, in 8-bit steps per standard deviation.
constexpr float kWashAmount = 6.1F;  // uneven exposure, broad and soft
constexpr float kFiberAmount = 3.4F; // short threads along both axes
constexpr float kGrainAmount = 2.2F; // per-pixel tooth

using Field = std::vector<float>;

/// xorshift32: the tile must come out the same on every board and every run.
class Noise {
  public:
    explicit Noise(uint32_t seed) : state_(seed) {}

    float next() {
        state_ ^= state_ << 13;
        state_ ^= state_ >> 17;
        state_ ^= state_ << 5;
        return static_cast<float>(state_ & 0xFFFF) / 65535.0F - 0.5F;
    }

  private:
    uint32_t state_;
};

/// One wrapping box blur along an axis: `step` is the distance between neighbors on it,
/// `line_step` the distance between lines.
void box_blur(Field& f, int n, int radius, int step, int line_step) {
    std::vector<float> line(static_cast<size_t>(n));
    const float scale = 1.0F / static_cast<float>(2 * radius + 1);
    for (int l = 0; l < n; ++l) {
        float* const row = f.data() + static_cast<ptrdiff_t>(l) * line_step;
        for (int i = 0; i < n; ++i) {
            line[static_cast<size_t>(i)] = row[static_cast<ptrdiff_t>(i) * step];
        }
        float sum = 0;
        for (int i = -radius; i <= radius; ++i) {
            sum += line[static_cast<size_t>((i + n) % n)];
        }
        for (int i = 0; i < n; ++i) {
            row[static_cast<ptrdiff_t>(i) * step] = sum * scale;
            sum += line[static_cast<size_t>((i + radius + 1) % n)] -
                   line[static_cast<size_t>((i - radius + n) % n)];
        }
    }
}

/// Seamless noise blurred by `rx` by `ry`, with mean 0 and standard deviation 1.
Field noise_field(uint32_t seed, int n, int rx, int ry) {
    Field f(static_cast<size_t>(n) * static_cast<size_t>(n));
    Noise noise(seed);
    for (float& v : f) {
        v = noise.next();
    }
    // Three box blurs read as a Gaussian.
    for (int pass = 0; pass < 3; ++pass) {
        if (rx > 0) {
            box_blur(f, n, rx, 1, n);
        }
        if (ry > 0) {
            box_blur(f, n, ry, n, 1);
        }
    }
    float mean = 0;
    for (const float v : f) {
        mean += v;
    }
    mean /= static_cast<float>(f.size());
    float var = 0;
    for (const float v : f) {
        var += (v - mean) * (v - mean);
    }
    const float inv = 1.0F / std::sqrt(std::max(var / static_cast<float>(f.size()), 1e-9F));
    for (float& v : f) {
        v = (v - mean) * inv;
    }
    return f;
}

void add_layer(Field& sum, const Field& layer, float amount) {
    for (size_t i = 0; i < sum.size(); ++i) {
        sum[i] += layer[i] * amount;
    }
}

Field paper_field(int n) {
    Field sum(static_cast<size_t>(n) * static_cast<size_t>(n), 0.0F);
    add_layer(sum, noise_field(0x9E3779B9U, n, n / 8, n / 8), kWashAmount * 0.6F);
    add_layer(sum, noise_field(0x7F4A7C15U, n, n / 20, n / 20), kWashAmount * 0.4F);
    add_layer(sum, noise_field(0xF39CC060U, n, 4, 0), kFiberAmount * 0.5F);
    add_layer(sum, noise_field(0x5CEDC834U, n, 0, 4), kFiberAmount * 0.5F);
    add_layer(sum, noise_field(0x1082276BU, n, 0, 0), kGrainAmount);
    return sum;
}

/// How much each channel moves: the ink's own color. On a dark ground the strongest
/// channel moves most, on a light one the weakest, so the hue holds and only its depth
/// changes. A neutral ground moves evenly.
struct ChannelGain {
    float r, g, b;
};

ChannelGain channel_gain(lv_color_t base) {
    const int hi = std::max({base.red, base.green, base.blue});
    const int lo = std::min({base.red, base.green, base.blue});
    if (hi - lo < 4) {
        return {1, 1, 1};
    }
    const bool dark = lv_color_luminance(base) < 128;
    const auto range = static_cast<float>(hi - lo);
    const auto gain = [&](uint8_t c) {
        const float t = static_cast<float>(dark ? c - lo : hi - c) / range;
        return 0.5F + 0.8F * t;
    };
    return {gain(base.red), gain(base.green), gain(base.blue)};
}

uint8_t shifted(uint8_t c, float by) {
    return static_cast<uint8_t>(std::clamp(static_cast<float>(c) + by + 0.5F, 0.0F, 255.0F));
}

/// The one tile, rebuilt when the ground color, size or pixel format moves. A style holds
/// the descriptor by pointer, so both live for the process.
struct Tile {
    std::vector<uint8_t> pixels;
    lv_image_dsc_t dsc{};
    lv_color_t base{};
};

Tile& tile() {
    static Tile t;
    return t;
}

lv_color_format_t tile_format() {
    lv_display_t* disp = lv_display_get_default();
    return disp && lv_color_format_get_size(lv_display_get_color_format(disp)) == 2
               ? LV_COLOR_FORMAT_RGB565
               : LV_COLOR_FORMAT_XRGB8888;
}

const lv_image_dsc_t* paper_tile(lv_color_t base) {
    Tile& t = tile();
    const int n =
        full_style_effects_allowed(PlatformCapabilities::detect().tier) ? kTileFull : kTileSmall;
    const lv_color_format_t cf = tile_format();
    if (!t.pixels.empty() && lv_color_eq(t.base, base) && t.dsc.header.w == n &&
        t.dsc.header.cf == cf) {
        return &t.dsc;
    }

    const Field field = paper_field(n);
    const ChannelGain gain = channel_gain(base);
    const size_t px_size = lv_color_format_get_size(cf);
    t.pixels.resize(field.size() * px_size);
    for (size_t i = 0; i < field.size(); ++i) {
        const lv_color_t c = lv_color_make(shifted(base.red, field[i] * gain.r),
                                           shifted(base.green, field[i] * gain.g),
                                           shifted(base.blue, field[i] * gain.b));
        uint8_t* const out = t.pixels.data() + i * px_size;
        if (px_size == 2) {
            const uint16_t v = lv_color_to_u16(c);
            out[0] = static_cast<uint8_t>(v & 0xFF);
            out[1] = static_cast<uint8_t>(v >> 8);
        } else {
            out[0] = c.blue;
            out[1] = c.green;
            out[2] = c.red;
            out[3] = 0xFF;
        }
    }

    t.base = base;
    lv_image_cache_drop(&t.dsc);
    t.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    t.dsc.header.cf = cf;
    t.dsc.header.w = static_cast<uint32_t>(n);
    t.dsc.header.h = static_cast<uint32_t>(n);
    t.dsc.header.stride = static_cast<uint32_t>(static_cast<size_t>(n) * px_size);
    t.dsc.data = t.pixels.data();
    t.dsc.data_size = static_cast<uint32_t>(t.pixels.size());
    spdlog::debug("[Theme] Paper tile {}x{}, {} KB", n, n, t.pixels.size() / 1024);
    return &t.dsc;
}

/// Whether @p obj has the Paper role: nothing else tiles a background image.
bool carries_paper(lv_obj_t* obj) {
    return lv_obj_has_style_prop(obj, LV_PART_MAIN, LV_STYLE_BG_IMAGE_TILED);
}

} // namespace

void configure_paper(lv_style_t* style, const ThemePalette& palette) {
    // Set for a plain theme too, where nothing draws it: carries_paper() reads it.
    lv_style_set_bg_image_tiled(style, true);
    if (palette.background_style == BackgroundStyle::Paper) {
        lv_style_set_bg_image_src(style, paper_tile(palette.screen_bg));
    }
}

void theme_paper_attach(lv_obj_t* obj) {
    // Adding a style restyles every descendant, so an overlay pushed again must not.
    if (obj != nullptr && !carries_paper(obj)) {
        lv_obj_add_style(obj, ThemeManager::instance().get_style(StyleRole::Paper), LV_PART_MAIN);
    }
}

void theme_paper_attach_if_ground(lv_obj_t* obj) {
    if (obj == nullptr) {
        return;
    }
    auto& themes = ThemeManager::instance();
    if (lv_color_eq(lv_obj_get_style_bg_color(obj, LV_PART_MAIN),
                    themes.current_palette().screen_bg)) {
        theme_paper_attach(obj);
    } else if (carries_paper(obj)) {
        // Under an earlier theme its own surface had the ground's color.
        lv_obj_remove_style(obj, themes.get_style(StyleRole::Paper), LV_PART_MAIN);
    }
}

} // namespace helix
