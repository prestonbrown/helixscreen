// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_icon_image.h"

#include "ui_icon_codepoints.h"

#include "core/timer_guard.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/src/display/lv_display_private.h" // disp->screens: LVGL has no screen iterator
#include "lvgl/src/misc/cache/instance/lv_image_cache.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <image/lv_image_decoder_private.h>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace helix::ui::icon {

namespace {

/// How often unused sizes are dropped while any icon pixels are held.
constexpr uint32_t kSweepPeriodMs = 30000;

struct Entry;

// One image icon at one MDI size. The lv_font_t is first so a font pointer is the glyph
// font's address; dsc points back at it as well. A size is wanted from when it is handed
// out until a sweep finds no label drawing with it, and holds pixels only while wanted
// and its icon is available: a mask for a Mask icon, an ARGB8888 draw buffer for an
// OwnColors one.
struct GlyphFont {
    lv_font_t font{};
    Entry* entry = nullptr;
    const lv_font_t* base = nullptr;
    uint32_t side = 0;
    bool wanted = false;
    std::vector<uint8_t> mask;      ///< side x side A8
    lv_draw_buf_t* image = nullptr; ///< side x side ARGB8888, the glyph's image source
};

// The decoded plane lives only while a size is built: a new size reads the file again.
struct Entry {
    std::string fallback_text;
    std::string path;
    ImageIconPaint paint = ImageIconPaint::Mask;
    bool available = false;
    std::vector<uint8_t> plane; ///< tight w x h: alpha for Mask, B, G, R, A for OwnColors
    uint32_t w = 0;
    uint32_t h = 0;
    std::vector<std::unique_ptr<GlyphFont>> fonts;
};

ImageIconResolver& resolver() {
    static auto* r = new ImageIconResolver();
    return *r;
}

// Never destroyed: a label deleted during process teardown may still name a glyph font.
std::unordered_map<std::string, std::unique_ptr<Entry>>& registry() {
    static auto* map = new std::unordered_map<std::string, std::unique_ptr<Entry>>();
    return *map;
}

bool has_pixels(const GlyphFont& g) {
    return g.image || !g.mask.empty();
}

size_t pixel_bytes(const GlyphFont& g) {
    return g.image ? g.image->data_size : g.mask.size();
}

bool glyph_dsc(const lv_font_t* font, lv_font_glyph_dsc_t* dsc, uint32_t, uint32_t) {
    const auto* g = static_cast<const GlyphFont*>(font->dsc);
    if (!g->entry->available || !has_pixels(*g))
        return false; // the base font draws the fallback's codepoint
    const auto side = static_cast<uint16_t>(g->side);
    dsc->adv_w = side;
    dsc->box_w = side;
    dsc->box_h = side;
    dsc->ofs_x = 0;
    // The box spans the whole line: its top at the line's top.
    dsc->ofs_y = static_cast<int16_t>(font->line_height - font->base_line - side);
    dsc->is_placeholder = 0;
    if (g->image) {
        // Drawn as an image: the label's color reaches it only as a recolor at zero
        // opacity, so the picture keeps its own colors.
        dsc->stride = 0;
        dsc->format = LV_FONT_GLYPH_FORMAT_IMAGE;
        dsc->gid.src = g->image;
    } else {
        dsc->stride = side;
        dsc->format = LV_FONT_GLYPH_FORMAT_A8;
        dsc->gid.index = 0;
    }
    return true;
}

const void* glyph_bitmap(lv_font_glyph_dsc_t* dsc, lv_draw_buf_t* draw_buf) {
    const auto* g = static_cast<const GlyphFont*>(dsc->resolved_font->dsc);
    if (g->image)
        return g->image; // an image glyph's bitmap is its image source
    if (g->mask.empty() || !draw_buf)
        return nullptr;
    const uint32_t stride = draw_buf->header.stride;
    auto* out = static_cast<uint8_t*>(draw_buf->data);
    for (uint32_t y = 0; y < g->side; ++y)
        std::copy_n(g->mask.data() + y * g->side, g->side, out + y * stride);
    return draw_buf;
}

const GlyphFont* as_glyph(const lv_font_t* font) {
    if (!font || font->get_glyph_dsc != &glyph_dsc)
        return nullptr;
    return static_cast<const GlyphFont*>(font->dsc);
}

ImageIconStatus decode_plane(const std::string& path, Entry& e);

void drop_plane(Entry& e) {
    e.plane.clear();
    e.plane.shrink_to_fit();
}

void drop_pixels(GlyphFont& g) {
    g.mask.clear();
    g.mask.shrink_to_fit();
    if (g.image) {
        if (lv_is_initialized())
            lv_image_cache_drop(g.image);
        helix::safe_draw_buf_destroy(g.image, "image_icon_glyph");
    }
}

/// Fits a tight src_w x src_h picture of @p bpp bytes a pixel (1: alpha; 4: B, G, R, A)
/// into a side x side square at @p dst, rows @p dst_stride apart, centered. @p dst is
/// already clear. Each output pixel averages the source pixels it covers; color channels
/// weight by alpha.
void box_fit(const uint8_t* src, uint32_t src_w, uint32_t src_h, uint32_t bpp, uint8_t* dst,
             uint32_t dst_stride, uint32_t side) {
    const uint32_t longest = std::max(src_w, src_h);
    const uint32_t dst_w = std::max<uint32_t>(1, (src_w * side + longest / 2) / longest);
    const uint32_t dst_h = std::max<uint32_t>(1, (src_h * side + longest / 2) / longest);
    const uint32_t ox = (side - dst_w) / 2;
    const uint32_t oy = (side - dst_h) / 2;
    const uint32_t a = bpp - 1; // the alpha channel's index
    for (uint32_t y = 0; y < dst_h; ++y) {
        const uint32_t sy0 = y * src_h / dst_h;
        const uint32_t sy1 = std::max(sy0 + 1, (y + 1) * src_h / dst_h);
        for (uint32_t x = 0; x < dst_w; ++x) {
            const uint32_t sx0 = x * src_w / dst_w;
            const uint32_t sx1 = std::max(sx0 + 1, (x + 1) * src_w / dst_w);
            uint64_t sum[4] = {};
            for (uint32_t sy = sy0; sy < sy1; ++sy) {
                for (uint32_t sx = sx0; sx < sx1; ++sx) {
                    const uint8_t* p = src + (static_cast<size_t>(sy) * src_w + sx) * bpp;
                    sum[a] += p[a];
                    for (uint32_t c = 0; c < a; ++c)
                        sum[c] += static_cast<uint64_t>(p[c]) * p[a];
                }
            }
            const uint32_t n = (sy1 - sy0) * (sx1 - sx0);
            uint8_t* out = dst + static_cast<size_t>(oy + y) * dst_stride + (ox + x) * bpp;
            out[a] = static_cast<uint8_t>(sum[a] / n);
            for (uint32_t c = 0; c < a; ++c)
                out[c] = sum[a] ? static_cast<uint8_t>(sum[c] / sum[a]) : 0;
        }
    }
}

void arm_sweep();

/// Gives @p g its pixels when the icon is available and it has none.
void build_pixels(GlyphFont& g) {
    Entry& e = *g.entry;
    if (!e.available || has_pixels(g))
        return;
    const bool loaded = !e.plane.empty();
    if (!loaded && decode_plane(e.path, e) != ImageIconStatus::Ok) {
        drop_plane(e); // the file went away: this size draws the fallback
        return;
    }
    if (e.paint == ImageIconPaint::OwnColors) {
        g.image = lv_draw_buf_create(g.side, g.side, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
        if (g.image) {
            std::fill_n(g.image->data, g.image->data_size, uint8_t{0});
            box_fit(e.plane.data(), e.w, e.h, 4, g.image->data, g.image->header.stride, g.side);
        }
    } else {
        g.mask = scale_alpha_mask(e.plane.data(), e.w, e.h, g.side);
    }
    if (!loaded)
        drop_plane(e);
    arm_sweep();
}

GlyphFont& glyph_font(Entry& e, const lv_font_t* base) {
    for (auto& g : e.fonts) {
        if (g->base == base) {
            g->wanted = true;
            build_pixels(*g); // a size handed out again after its pixels were dropped
            return *g;
        }
    }
    auto g = std::make_unique<GlyphFont>();
    g->entry = &e;
    g->base = base;
    g->side = static_cast<uint32_t>(std::max<int32_t>(1, base->line_height));
    g->font.get_glyph_dsc = &glyph_dsc;
    g->font.get_glyph_bitmap = &glyph_bitmap;
    g->font.line_height = base->line_height;
    g->font.base_line = base->base_line;
    g->font.dsc = g.get();
    g->font.fallback = base;
    g->wanted = true;
    build_pixels(*g);
    e.fonts.push_back(std::move(g));
    return *e.fonts.back();
}

void redraw_all() {
    lv_display_t* disp = lv_display_get_default();
    if (!disp)
        return;
    if (lv_obj_t* scr = lv_display_get_screen_active(disp))
        lv_obj_invalidate(scr);
    if (lv_obj_t* top = lv_display_get_layer_top(disp))
        lv_obj_invalidate(top);
}

lv_obj_tree_walk_res_t collect_font(lv_obj_t* obj, void* fonts) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        if (const GlyphFont* g = as_glyph(lv_obj_get_style_text_font(obj, LV_PART_MAIN)))
            static_cast<std::unordered_set<const GlyphFont*>*>(fonts)->insert(g);
    }
    return LV_OBJ_TREE_WALK_NEXT;
}

/// The glyph fonts some label on some display draws with. Every screen, loaded or not,
/// and the bottom, top and sys layers are entries of a display's screens[].
std::unordered_set<const GlyphFont*> fonts_in_use() {
    std::unordered_set<const GlyphFont*> fonts;
    for (lv_display_t* d = lv_display_get_next(nullptr); d; d = lv_display_get_next(d)) {
        for (uint32_t i = 0; i < d->screen_cnt; ++i)
            lv_obj_tree_walk(d->screens[i], collect_font, &fonts);
    }
    return fonts;
}

bool any_wanted() {
    for (const auto& [name, e] : registry()) {
        for (const auto& g : e->fonts) {
            if (g->wanted)
                return true;
        }
    }
    return false;
}

lv_timer_t*& sweep_timer() {
    static lv_timer_t* t = nullptr;
    return t;
}

void sweep_cb(lv_timer_t* timer) {
    release_unused_image_icons();
    if (!any_wanted()) {
        sweep_timer() = nullptr;
        lv_timer_cancel_safe(timer);
    }
}

/// Starts the sweep while any pixels are held.
void arm_sweep() {
    if (!sweep_timer() && lv_is_initialized())
        sweep_timer() = lv_timer_create(sweep_cb, kSweepPeriodMs, nullptr);
}

ImageIconStatus decode_plane(const std::string& path, Entry& e) {
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec)
        return ImageIconStatus::Missing;
    const size_t cap =
        e.paint == ImageIconPaint::OwnColors ? kMaxColorIconFileBytes : kMaxImageIconFileBytes;
    if (bytes > cap)
        return ImageIconStatus::TooLarge;
    const std::string src = "A:" + path;
    lv_image_header_t header{};
    if (lv_image_decoder_get_info(src.c_str(), &header) != LV_RESULT_OK)
        return ImageIconStatus::Invalid;
    if (header.w == 0 || header.h == 0)
        return ImageIconStatus::Invalid;
    if (header.w > kMaxImageIconSide || header.h > kMaxImageIconSide)
        return ImageIconStatus::TooLarge;
    lv_image_decoder_dsc_t dsc;
    if (lv_image_decoder_open(&dsc, src.c_str(), nullptr) != LV_RESULT_OK)
        return ImageIconStatus::Invalid;
    const lv_draw_buf_t* buf = dsc.decoded;
    // A mask comes from an ARGB8888 picture's alpha (a PNG) or is an A8 one itself (a
    // user icon's cache); own colors need the ARGB8888 picture.
    const uint32_t cf = buf ? static_cast<uint32_t>(buf->header.cf) : 0u;
    const uint32_t px = cf == LV_COLOR_FORMAT_ARGB8888 ? 4 : cf == LV_COLOR_FORMAT_A8 ? 1 : 0;
    const uint32_t keep = e.paint == ImageIconPaint::OwnColors ? 4 : 1;
    const bool ok = px != 0 && px >= keep;
    if (ok) {
        e.w = buf->header.w;
        e.h = buf->header.h;
        e.plane.resize(static_cast<size_t>(e.w) * e.h * keep);
        for (uint32_t y = 0; y < e.h; ++y) {
            const uint8_t* row = buf->data + static_cast<size_t>(y) * buf->header.stride;
            uint8_t* out = e.plane.data() + static_cast<size_t>(y) * e.w * keep;
            if (keep == 4) {
                std::copy_n(row, static_cast<size_t>(e.w) * 4, out);
            } else {
                for (uint32_t x = 0; x < e.w; ++x)
                    out[x] = row[x * px + px - 1];
            }
        }
    }
    lv_image_decoder_close(&dsc);
    return ok ? ImageIconStatus::Ok : ImageIconStatus::Invalid;
}

} // namespace

std::vector<uint8_t> scale_alpha_mask(const uint8_t* alpha, uint32_t src_w, uint32_t src_h,
                                      uint32_t side) {
    std::vector<uint8_t> out(static_cast<size_t>(side) * side, 0);
    if (alpha && src_w != 0 && src_h != 0 && side != 0)
        box_fit(alpha, src_w, src_h, 1, out.data(), side, side);
    return out;
}

ImageIconStatus register_image_icon(const std::string& name, const std::string& path,
                                    const std::string& fallback, ImageIconPaint paint) {
    auto& slot = registry()[name];
    if (!slot)
        slot = std::make_unique<Entry>();
    Entry& e = *slot;
    const char* cp = lookup_codepoint(fallback.c_str());
    e.fallback_text = cp ? cp : lookup_codepoint("image_broken_variant");
    e.path = path;
    e.paint = paint;
    drop_plane(e);
    const ImageIconStatus status = decode_plane(path, e);
    e.available = status == ImageIconStatus::Ok;
    // Only the wanted sizes are rebuilt; the rest build when handed out.
    for (auto& g : e.fonts) {
        drop_pixels(*g);
        if (g->wanted)
            build_pixels(*g);
    }
    drop_plane(e);
    redraw_all();
    return status;
}

void unregister_image_icon(const std::string& name) {
    auto it = registry().find(name);
    if (it == registry().end())
        return;
    Entry& e = *it->second;
    e.available = false;
    drop_plane(e);
    for (auto& g : e.fonts)
        drop_pixels(*g);
    redraw_all();
}

bool image_icon_available(const std::string& name) {
    auto it = registry().find(name);
    return it != registry().end() && it->second->available;
}

bool image_icon_keeps_colors(const std::string& name) {
    auto it = registry().find(name);
    return it != registry().end() && it->second->available &&
           it->second->paint == ImageIconPaint::OwnColors;
}

size_t release_unused_image_icons() {
    size_t freed = 0;
    if (!any_wanted())
        return 0;
    const auto started = std::chrono::steady_clock::now();
    const auto in_use = fonts_in_use();
    static bool cost_logged = false;
    if (!cost_logged) {
        cost_logged = true;
        spdlog::debug("[IconImage] A sweep walked every screen in {} us",
                      std::chrono::duration_cast<std::chrono::microseconds>(
                          std::chrono::steady_clock::now() - started)
                          .count());
    }
    for (auto& [name, e] : registry()) {
        for (auto& g : e->fonts) {
            if (!g->wanted || in_use.count(g.get()))
                continue;
            g->wanted = false;
            freed += pixel_bytes(*g);
            drop_pixels(*g);
        }
    }
    if (freed)
        spdlog::debug("[IconImage] Released {} bytes of unused image icon sizes; {} held", freed,
                      image_icon_resident_bytes());
    return freed;
}

lv_timer_t* image_icon_sweep_timer() {
    return sweep_timer();
}

size_t image_icon_resident_bytes() {
    size_t bytes = 0;
    for (const auto& [name, e] : registry()) {
        for (const auto& g : e->fonts)
            bytes += pixel_bytes(*g);
    }
    return bytes;
}

void set_image_icon_resolver(ImageIconResolver resolve) {
    resolver() = std::move(resolve);
}

bool ensure_image_icon(const std::string& name) {
    if (image_icon_available(name))
        return true;
    return resolver() && resolver()(name) && image_icon_available(name);
}

ImageIconGlyph image_icon_glyph(const char* name, const lv_font_t* base) {
    if (!name || !base)
        return {};
    auto it = registry().find(name);
    // A name never registered, or withdrawn since, may be one the resolver can bring in.
    if ((it == registry().end() || !it->second->available) && resolver()) {
        resolver()(name);
        it = registry().find(name);
    }
    if (it == registry().end())
        return {};
    if (const GlyphFont* g = as_glyph(base))
        base = g->base;
    Entry& e = *it->second;
    return {&glyph_font(e, base).font, e.fallback_text.c_str()};
}

const lv_font_t* image_icon_base_font(const lv_font_t* font) {
    const GlyphFont* g = as_glyph(font);
    return g ? g->base : nullptr;
}

const lv_font_t* image_icon_rebase(const lv_font_t* font, const lv_font_t* base) {
    const GlyphFont* g = as_glyph(font);
    if (!g || !base)
        return base;
    return &glyph_font(*g->entry, base).font;
}

} // namespace helix::ui::icon
