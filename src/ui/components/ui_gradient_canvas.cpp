// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_gradient_canvas.h"

#include "ui_error_reporting.h"
#include "ui_utils.h"

#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_utils.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/lvgl.h"
#include "memory_utils.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace {

// How far each end of the gradient moves from the card color toward the text
// color, in 0..255. The dark pair lifts the top-right well off the card; the
// light pair keeps both ends close to it.
constexpr uint8_t kDarkStartMix = 116;
constexpr uint8_t kDarkEndMix = 14;
constexpr uint8_t kLightStartMix = 24;
constexpr uint8_t kLightEndMix = 80;

// The widget's untinted gradient, top-right gray to bottom-left gray, drawn
// when no theme is loaded to tint it.
constexpr uint8_t kUntintedDarkStartGray = 123;
constexpr uint8_t kUntintedDarkEndGray = 43;
constexpr uint8_t kUntintedLightStartGray = 235;
constexpr uint8_t kUntintedLightEndGray = 188;

// Pre-rendered gradient buffer size
// 256x256 on normal devices, 128x128 on constrained (saves 192KB at 32 bpp, 96KB at 16 bpp)
static int32_t gradient_buffer_size() {
    static const int32_t size = helix::get_system_memory_info().is_constrained_device() ? 128 : 256;
    return size;
}

// 4x4 Bayer dither matrix (normalized to 0-15)
constexpr uint8_t kBayer4x4[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

// Maximum gradient buffer dimension (pixels per axis).
// Caps memory on large displays — a 512x512 buffer is 1 MB at 32 bpp, 512 KB at 16 bpp.
// COVER scaling from 512 to any panel size is visually lossless for a smooth gradient.
static constexpr int32_t kMaxGradientDim = 512;

// User data for gradient configuration
struct GradientData {
    static constexpr uint32_t kMagic = 0x47524144; // "GRAD"
    uint32_t magic = kMagic;
    uint8_t start_r, start_g, start_b;
    uint8_t end_r, end_g, end_b;
    bool dither;
    bool theme_colors;       // true = auto-select colors from current theme (dark/light)
    lv_draw_buf_t* draw_buf; // Pre-rendered gradient buffer
};

/// Safe cast: returns GradientData* only if magic matches, else nullptr
static GradientData* get_gradient_data(lv_obj_t* obj) {
    auto* data = static_cast<GradientData*>(lv_obj_get_user_data(obj));
    if (data && data->magic == GradientData::kMagic)
        return data;
    return nullptr;
}

/**
 * @brief Extract RGB from LVGL color string
 */
static void parse_color_to_rgb(const char* color_str, uint8_t& r, uint8_t& g, uint8_t& b) {
    if (!color_str) {
        r = g = b = 0;
        return;
    }
    if (color_str[0] == '#')
        color_str++;
    lv_color_t color = lv_xml_to_color(color_str);
    lv_color32_t c32 = lv_color_to_32(color, LV_OPA_COVER);
    r = c32.red;
    g = c32.green;
    b = c32.blue;
}

/**
 * @brief Apply Bayer dithering threshold tuned for RGB565
 *
 * RGB565 has 5-6-5 bits per channel, meaning:
 * - Red/Blue: 32 levels (step = 8 in 8-bit)
 * - Green: 64 levels (step = 4 in 8-bit)
 *
 * We use ±12 range for visible effect without excessive noise.
 */
static inline int16_t bayer_threshold(int32_t x, int32_t y) {
    // Bayer value 0-15, map to -12..+11 for RGB565 quantization dithering
    int16_t bayer_val = kBayer4x4[y & 3][x & 3];
    return (bayer_val * 24 / 16) - 12; // Scale to ±12 range
}

/**
 * @brief Render diagonal gradient into an opaque ARGB8888, XRGB8888 or RGB565 draw buffer
 *
 * Renders bright at top-right, dark at bottom-left.
 * Uses ordered dithering for smooth appearance on 16-bit displays.
 * Supports arbitrary (non-square) buffer dimensions.
 */
static void render_gradient_to_buf(lv_draw_buf_t* buf, uint8_t start_r, uint8_t start_g,
                                   uint8_t start_b, uint8_t end_r, uint8_t end_g, uint8_t end_b,
                                   bool dither) {
    if (!buf || !buf->data)
        return;

    uint8_t* buf_data = buf->data;
    uint32_t stride = buf->header.stride;
    int32_t w = buf->header.w;
    int32_t h = buf->header.h;
    const bool rgb565 = buf->header.cf == LV_COLOR_FORMAT_RGB565;

    // For diagonal gradient (top-right to bottom-left), max distance is (w-1)+(h-1)
    float max_dist = static_cast<float>((w - 1) + (h - 1));
    if (max_dist < 1.0f)
        max_dist = 1.0f;

    int16_t dr = end_r - start_r;
    int16_t dg = end_g - start_g;
    int16_t db = end_b - start_b;

    for (int32_t y = 0; y < h; y++) {
        lv_color32_t* row =
            reinterpret_cast<lv_color32_t*>(buf_data + static_cast<uint32_t>(y) * stride);

        for (int32_t x = 0; x < w; x++) {
            // Diagonal interpolation: top-right (bright) to bottom-left (dark)
            float t = static_cast<float>((w - 1 - x) + y) / max_dist;

            int16_t r = start_r + static_cast<int16_t>(t * dr);
            int16_t g = start_g + static_cast<int16_t>(t * dg);
            int16_t b = start_b + static_cast<int16_t>(t * db);

            if (dither) {
                int16_t threshold = bayer_threshold(x, y);
                r = std::clamp<int16_t>(r + threshold, 0, 255);
                g = std::clamp<int16_t>(g + threshold, 0, 255);
                b = std::clamp<int16_t>(b + threshold, 0, 255);
            }

            if (rgb565) {
                reinterpret_cast<uint16_t*>(row)[x] = lv_color_to_u16(lv_color_make(
                    static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b)));
                continue;
            }
            row[x].red = static_cast<uint8_t>(r);
            row[x].green = static_cast<uint8_t>(g);
            row[x].blue = static_cast<uint8_t>(b);
            row[x].alpha = 255;
        }
    }
}

/// Convenience wrapper for GradientData (used by the XML widget)
static void render_gradient_buffer(GradientData* data) {
    if (!data || !data->draw_buf)
        return;
    render_gradient_to_buf(data->draw_buf, data->start_r, data->start_g, data->start_b, data->end_r,
                           data->end_g, data->end_b, data->dither);
}

/// Apply current theme colors to GradientData
static void apply_theme_colors(GradientData* data) {
    if (!data || !data->theme_colors)
        return;
    const helix::ui::GradientEnds ends =
        helix::ui::gradient_canvas_theme_ends(theme_manager_is_dark_mode());
    const lv_color32_t a = lv_color_to_32(ends.start, LV_OPA_COVER);
    const lv_color32_t b = lv_color_to_32(ends.end, LV_OPA_COVER);
    data->start_r = a.red;
    data->start_g = a.green;
    data->start_b = a.blue;
    data->end_r = b.red;
    data->end_g = b.green;
    data->end_b = b.blue;
}

/**
 * @brief Recreate the gradient buffer at the widget's current dimensions
 *
 * Called on LV_EVENT_SIZE_CHANGED. Caps buffer at kMaxGradientDim per axis
 * and uses COVER scaling for the remainder (visually lossless on gradients).
 */
static void gradient_resize_to_widget(lv_obj_t* obj) {
    GradientData* data = get_gradient_data(obj);
    if (!data)
        return;

    int32_t w = lv_obj_get_width(obj);
    int32_t h = lv_obj_get_height(obj);
    if (w <= 0 || h <= 0)
        return;

    // Cap buffer dimensions to save memory; COVER handles the rest
    int32_t buf_w = std::min(w, kMaxGradientDim);
    int32_t buf_h = std::min(h, kMaxGradientDim);

    if (data->draw_buf && data->draw_buf->header.w == buf_w && data->draw_buf->header.h == buf_h)
        return;

    // The widget's image src still points at the old buffer until the
    // lv_image_set_src below; a blend of it may be in flight.
    helix::safe_draw_buf_destroy(data->draw_buf, "grad_cv");

    data->draw_buf = lv_draw_buf_create(buf_w, buf_h, LV_COLOR_FORMAT_DEFAULT, 0);
    if (!data->draw_buf) {
        // The image would otherwise keep naming the buffer just freed.
        lv_image_set_src(obj, nullptr);
        spdlog::error("[GradientCanvas] Failed to resize buffer to {}x{}", buf_w, buf_h);
        return;
    }

    apply_theme_colors(data);
    render_gradient_buffer(data);
    lv_image_set_src(obj, data->draw_buf);

    spdlog::trace("[GradientCanvas] Resized buffer to {}x{} (widget {}x{})", buf_w, buf_h, w, h);
}

static void gradient_size_changed_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    gradient_resize_to_widget(obj);
}

/**
 * @brief Cleanup handler - free gradient data and buffer on delete
 */
static void gradient_delete_cb(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    std::unique_ptr<GradientData> data(get_gradient_data(obj));
    lv_obj_set_user_data(obj, nullptr);
    if (data) {
        // The buffer was this image widget's src until now; a blend of it may
        // still be in flight.
        helix::safe_draw_buf_destroy(data->draw_buf, "grad_cv");
    }
}

/**
 * @brief XML create handler - creates image widget with self-sizing gradient
 *
 * The widget starts with a small placeholder buffer. On LV_EVENT_SIZE_CHANGED
 * it recreates the buffer at the widget's actual dimensions (capped at
 * kMaxGradientDim) and uses COVER scaling for the remainder.
 *
 * By default, colors are derived from the current theme (dark/light).
 * Explicit start_color/end_color attributes override this.
 */
static void* ui_gradient_canvas_xml_create(lv_xml_parser_state_t* state, const char** attrs) {
    LV_UNUSED(attrs);

    void* parent = lv_xml_state_get_parent(state);
    lv_obj_t* img = lv_image_create(static_cast<lv_obj_t*>(parent));

    if (!img) {
        LOG_ERROR_INTERNAL("[GradientCanvas] Failed to create image object");
        return nullptr;
    }

    auto data_ptr = std::make_unique<GradientData>();
    data_ptr->dither = true;
    data_ptr->theme_colors = true;
    data_ptr->draw_buf = nullptr;
    apply_theme_colors(data_ptr.get());

    // Create initial small buffer — gradient_resize_to_widget() will
    // recreate at actual dimensions once layout resolves
    int32_t init_size = gradient_buffer_size();
    // Every pixel is opaque, so the native format: half the bytes of ARGB8888 on a
    // 16-bit display, which a full-panel backdrop on the ESP32 cannot spare.
    data_ptr->draw_buf = lv_draw_buf_create(init_size, init_size, LV_COLOR_FORMAT_DEFAULT, 0);

    if (!data_ptr->draw_buf) {
        LOG_ERROR_INTERNAL("[GradientCanvas] Failed to create draw buffer");
        helix::ui::safe_delete(img);
        return nullptr;
    }

    render_gradient_buffer(data_ptr.get());
    lv_image_set_src(img, data_ptr->draw_buf);

    lv_obj_set_user_data(img, data_ptr.release());

    // COVER scales the buffer to fill the widget (clips overflow)
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_COVER);

    lv_obj_set_style_border_width(img, 0, 0);
    lv_obj_set_style_pad_all(img, 0, 0);
    lv_obj_set_scrollable(img, false);

    lv_obj_add_event_cb(img, gradient_size_changed_cb, LV_EVENT_SIZE_CHANGED, nullptr);
    lv_obj_add_event_cb(img, gradient_delete_cb, LV_EVENT_DELETE, nullptr);

    spdlog::trace("[GradientCanvas] Created gradient (initial {}x{} buffer)", init_size, init_size);
    return static_cast<void*>(img);
}

/**
 * @brief XML apply handler - processes custom attributes
 */
static void ui_gradient_canvas_xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
    void* item = lv_xml_state_get_item(state);
    lv_obj_t* obj = static_cast<lv_obj_t*>(item);

    if (!obj) {
        LOG_ERROR_INTERNAL("[GradientCanvas] NULL object in xml_apply");
        return;
    }

    GradientData* data = get_gradient_data(obj);
    bool colors_changed = false;

    for (int i = 0; attrs[i] && attrs[i + 1]; i += 2) {
        if (strcmp(attrs[i], "start_color") == 0) {
            if (data) {
                parse_color_to_rgb(attrs[i + 1], data->start_r, data->start_g, data->start_b);
                data->theme_colors = false; // explicit color overrides theme
                colors_changed = true;
            }
        } else if (strcmp(attrs[i], "end_color") == 0) {
            if (data) {
                parse_color_to_rgb(attrs[i + 1], data->end_r, data->end_g, data->end_b);
                data->theme_colors = false;
                colors_changed = true;
            }
        } else if (strcmp(attrs[i], "dither") == 0) {
            if (data) {
                data->dither = (strcmp(attrs[i + 1], "true") == 0);
                colors_changed = true;
            }
        }
    }

    lv_xml_obj_apply(state, attrs);

    if (colors_changed && data) {
        render_gradient_buffer(data);
        // Note: No explicit invalidate needed - LVGL will redraw when buffer is accessed
        // Calling lv_obj_invalidate() here can trigger assertion if called during render

        spdlog::trace("[GradientCanvas] Applied (start=#{:02X}{:02X}{:02X}, "
                      "end=#{:02X}{:02X}{:02X}, dither={})",
                      data->start_r, data->start_g, data->start_b, data->end_r, data->end_g,
                      data->end_b, data->dither);
    }
}

} // anonymous namespace

void ui_gradient_canvas_register(void) {
    lv_xml_register_widget("ui_gradient_canvas", ui_gradient_canvas_xml_create,
                           ui_gradient_canvas_xml_apply);
    spdlog::trace("[GradientCanvas] Registered <ui_gradient_canvas> widget");
}

void ui_gradient_canvas_redraw(lv_obj_t* obj) {
    if (!obj)
        return;
    GradientData* data = get_gradient_data(obj);
    if (data) {
        apply_theme_colors(data);
        render_gradient_buffer(data);
        lv_obj_invalidate(obj);
    }
}

/// Tree walker: find gradient canvas widgets and re-render with current theme
static lv_obj_tree_walk_res_t gradient_canvas_theme_cb(lv_obj_t* obj, void* user_data) {
    LV_UNUSED(user_data);
    if (!lv_obj_check_type(obj, &lv_image_class))
        return LV_OBJ_TREE_WALK_NEXT;

    GradientData* data = get_gradient_data(obj);
    if (!data || !data->theme_colors || !data->draw_buf)
        return LV_OBJ_TREE_WALK_NEXT;

    apply_theme_colors(data);
    render_gradient_buffer(data);
    lv_obj_invalidate(obj);

    return LV_OBJ_TREE_WALK_NEXT;
}

void ui_gradient_canvas_theme_update(lv_obj_t* root) {
    if (!root)
        return;
    lv_obj_tree_walk(root, gradient_canvas_theme_cb, nullptr);
}

void ui_gradient_canvas_set_dither(lv_obj_t* obj, bool enable) {
    if (!obj)
        return;
    GradientData* data = get_gradient_data(obj);
    if (data && data->dither != enable) {
        data->dither = enable;
        render_gradient_buffer(data);
        lv_obj_invalidate(obj);
    }
}

/**
 * @brief Apply rounded corner alpha mask to an ARGB8888 draw buffer
 *
 * Sets alpha to 0 for pixels outside the rounded rectangle, with 1px
 * anti-aliased fringe for smooth edges. Workaround for LVGL's style_clip_corner
 * not reliably clipping children on SDL/GLES backends.
 */
static void apply_corner_radius_mask(lv_draw_buf_t* buf, int32_t radius) {
    if (!buf || !buf->data || radius <= 0)
        return;

    uint8_t* buf_data = buf->data;
    uint32_t stride = buf->header.stride;
    int32_t w = buf->header.w;
    int32_t h = buf->header.h;

    radius = std::min(radius, std::min(w, h) / 2);

    for (int32_t cy = 0; cy < radius; cy++) {
        auto* top_row =
            reinterpret_cast<lv_color32_t*>(buf_data + static_cast<uint32_t>(cy) * stride);
        auto* bot_row =
            reinterpret_cast<lv_color32_t*>(buf_data + static_cast<uint32_t>(h - 1 - cy) * stride);

        for (int32_t cx = 0; cx < radius; cx++) {
            float dx = static_cast<float>(radius - cx) - 0.5f;
            float dy = static_cast<float>(radius - cy) - 0.5f;
            float dist = sqrtf(dx * dx + dy * dy);
            float r = static_cast<float>(radius);

            if (dist > r) {
                top_row[cx].alpha = 0;
                top_row[w - 1 - cx].alpha = 0;
                bot_row[cx].alpha = 0;
                bot_row[w - 1 - cx].alpha = 0;
            } else if (dist > r - 1.0f) {
                uint8_t aa = static_cast<uint8_t>((r - dist) * 255.0f);
                top_row[cx].alpha = std::min(top_row[cx].alpha, aa);
                top_row[w - 1 - cx].alpha = std::min(top_row[w - 1 - cx].alpha, aa);
                bot_row[cx].alpha = std::min(bot_row[cx].alpha, aa);
                bot_row[w - 1 - cx].alpha = std::min(bot_row[w - 1 - cx].alpha, aa);
            }
        }
    }
}

lv_draw_buf_t* ui_gradient_canvas_create_buf(int32_t width, int32_t height, bool dark_mode,
                                             int32_t radius) {
    if (width <= 0 || height <= 0)
        return nullptr;

    lv_draw_buf_t* buf = lv_draw_buf_create(width, height, LV_COLOR_FORMAT_ARGB8888, 0);
    if (!buf) {
        spdlog::error("[GradientCanvas] Failed to allocate {}x{} draw buffer", width, height);
        return nullptr;
    }

    const helix::ui::GradientEnds ends = helix::ui::gradient_canvas_theme_ends(dark_mode);
    const lv_color32_t a = lv_color_to_32(ends.start, LV_OPA_COVER);
    const lv_color32_t b = lv_color_to_32(ends.end, LV_OPA_COVER);
    render_gradient_to_buf(buf, a.red, a.green, a.blue, b.red, b.green, b.blue, true);

    if (radius > 0) {
        apply_corner_radius_mask(buf, radius);
    }

    spdlog::debug("[GradientCanvas] Created shared {}x{} gradient buffer ({}, radius={})", width,
                  height, dark_mode ? "dark" : "light", radius);
    return buf;
}

namespace helix::ui {

GradientEnds gradient_canvas_theme_ends(bool dark) {
    const lv_color_t card = theme_manager_get_color("card_bg");
    const lv_color_t text = theme_manager_get_color("text");
    // Before a theme loads both lookups come back black: nothing to tint with.
    if (lv_color_eq(card, text)) {
        const uint8_t start = dark ? kUntintedDarkStartGray : kUntintedLightStartGray;
        const uint8_t end = dark ? kUntintedDarkEndGray : kUntintedLightEndGray;
        return {lv_color_make(start, start, start), lv_color_make(end, end, end)};
    }
    return theme_gradient_ends(card, text, dark);
}

lv_draw_buf_t* gradient_canvas_create_opaque_buf(int32_t width, int32_t height, bool dark_mode,
                                                 int32_t radius, lv_color_t behind,
                                                 lv_color_t under) {
    lv_draw_buf_t* masked = ui_gradient_canvas_create_buf(width, height, dark_mode, radius);
    if (!masked)
        return nullptr;
    lv_draw_buf_t* out = lv_draw_buf_create(width, height, LV_COLOR_FORMAT_DEFAULT, 0);
    if (!out) {
        spdlog::error("[GradientCanvas] Failed to allocate {}x{} opaque buffer", width, height);
        lv_draw_buf_destroy(masked);
        return nullptr;
    }

    auto mix = [](uint8_t fg, uint8_t bg, uint8_t a) {
        return static_cast<uint8_t>((fg * a + bg * (255 - a) + 127) / 255);
    };
    for (int32_t y = 0; y < height; y++) {
        const auto* src = reinterpret_cast<const lv_color32_t*>(
            masked->data + static_cast<uint32_t>(y) * masked->header.stride);
        uint8_t* dst = out->data + static_cast<uint32_t>(y) * out->header.stride;
        for (int32_t x = 0; x < width; x++) {
            const lv_color32_t p = src[x];
            // The masked image's fringe let the card's own rounded background,
            // anti-aliased by about the same coverage, show over the page.
            const uint8_t a = p.alpha;
            const lv_color_t c = lv_color_make(mix(p.red, mix(under.red, behind.red, a), a),
                                               mix(p.green, mix(under.green, behind.green, a), a),
                                               mix(p.blue, mix(under.blue, behind.blue, a), a));
#if LV_COLOR_DEPTH == 16
            reinterpret_cast<uint16_t*>(dst)[x] = lv_color_to_u16(c);
#else
            reinterpret_cast<lv_color32_t*>(dst)[x] = lv_color_to_32(c, LV_OPA_COVER);
#endif
        }
    }
    lv_draw_buf_destroy(masked);
    return out;
}

void gradient_canvas_render(lv_draw_buf_t* buf, lv_color_t start, lv_color_t end, bool dither) {
    render_gradient_to_buf(buf, start.red, start.green, start.blue, end.red, end.green, end.blue,
                           dither);
}

} // namespace helix::ui

namespace helix::ui {

GradientEnds theme_gradient_ends(lv_color_t card, lv_color_t text, bool dark) {
    // lv_color_mix(c1, c2, mix) weighs c1 by mix/255.
    const uint8_t start_mix = dark ? kDarkStartMix : kLightStartMix;
    const uint8_t end_mix = dark ? kDarkEndMix : kLightEndMix;
    return {lv_color_mix(text, card, start_mix), lv_color_mix(text, card, end_mix)};
}

} // namespace helix::ui
