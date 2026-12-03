// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_icon_image.h
 * @brief Image icons: a picture drawn by the <icon> widget like an MDI glyph
 *
 * An image icon is registered under a name and drawn wherever that name is an icon
 * `src`. A mask icon's glyph is the picture's alpha scaled to the icon size (A8), so it
 * takes the icon's variant or color exactly as a font glyph does, and follows theme
 * changes. An own-colors icon's glyph is the picture itself scaled to the icon size
 * (an LV_FONT_GLYPH_FORMAT_IMAGE glyph, as lv_imgfont draws): the text color, the
 * variant and the theme never touch it; the label's opacity still does.
 *
 * Every image-icon font lives for the process: a label may hold one after its icon is
 * unregistered. Only the pixels of sizes some label shows stay in memory:
 * release_unused_image_icons() drops the rest (a timer runs it while any are held), and a
 * size handed out again reads the file again. An unregistered or undecodable icon draws
 * its fallback app icon, at the same size, through the font's fallback chain.
 *
 * @threading Main thread only
 */

#pragma once

#include "lvgl/lvgl.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace helix::ui::icon {

/// The largest PNG file an image icon reads, and the largest decoded side.
constexpr size_t kMaxImageIconFileBytes = 64 * 1024;
constexpr uint32_t kMaxImageIconSide = 256;
/// The largest file an own-colors icon reads: an uncompressed ARGB8888 bin at the
/// largest side, with its header.
constexpr size_t kMaxColorIconFileBytes = size_t{kMaxImageIconSide} * kMaxImageIconSide * 4 + 64;

/// How an image icon's picture becomes its glyph.
enum class ImageIconPaint {
    Mask,      ///< the alpha channel (or an A8 file itself), painted in the text color
    OwnColors, ///< an ARGB8888 picture drawn as it is
};

enum class ImageIconStatus {
    Ok,       ///< decoded; the image draws
    Missing,  ///< no such file; the fallback draws
    TooLarge, ///< over kMaxImageIconFileBytes or kMaxImageIconSide; the fallback draws
    Invalid,  ///< not a decodable image; the fallback draws
};

/**
 * Registers @p name as an icon drawn from the image at @p path (a filesystem path): its
 * alpha channel for ImageIconPaint::Mask, its own pixels for OwnColors (which needs an
 * ARGB8888 image). @p fallback is an app icon name, drawn whenever the image is not
 * available; an unknown one draws the broken-image icon. Registering a name again
 * replaces its image, paint and fallback, and icons already showing it redraw.
 */
ImageIconStatus register_image_icon(const std::string& name, const std::string& path,
                                    const std::string& fallback,
                                    ImageIconPaint paint = ImageIconPaint::Mask);

/// Withdraws @p name's image. Icons still showing it draw its fallback.
void unregister_image_icon(const std::string& name);

/// True while @p name is registered and its image draws.
bool image_icon_available(const std::string& name);

/// True while @p name is available and draws in its own colors.
bool image_icon_keeps_colors(const std::string& name);

/// Drops the pixels of every image-icon size no label on any screen draws with, and says
/// how many bytes that freed. Main thread, outside a render.
size_t release_unused_image_icons();

/// The bytes of image-icon pixels held now, every icon and size.
size_t image_icon_resident_bytes();

/// The timer that runs release_unused_image_icons() while any size is wanted, or null
/// when it has stopped. A test fires it by hand: the test pump runs no periodic timer.
lv_timer_t* image_icon_sweep_timer();

/// Registers an image icon on first use: called with a name nothing has registered, it
/// registers that name (register_image_icon) and returns true, or returns false when the
/// name is not one it knows. Main thread.
using ImageIconResolver = std::function<bool(const std::string& name)>;

/// Installs the resolver image_icon_glyph() and ensure_image_icon() ask for a name not
/// yet registered. One at a time; an empty function removes it.
void set_image_icon_resolver(ImageIconResolver resolve);

/// True when @p name draws as an image icon, registering it through the resolver first
/// when needed.
bool ensure_image_icon(const std::string& name);

/// What the icon widget draws for an image-icon source at one size.
struct ImageIconGlyph {
    const lv_font_t* font = nullptr; ///< the glyph font for this size
    const char* text = nullptr;      ///< the label text it draws (the fallback's codepoint)
};

/**
 * The glyph for @p name at the size of MDI font @p base, or a null font when @p name was
 * never registered. A withdrawn icon still has a glyph: its font then draws the fallback.
 */
ImageIconGlyph image_icon_glyph(const char* name, const lv_font_t* base);

/// The MDI font an image-icon glyph font is sized from, or null when @p font is not one.
const lv_font_t* image_icon_base_font(const lv_font_t* font);

/// The same image icon's glyph font at the size of @p base. @p font must be a glyph font.
const lv_font_t* image_icon_rebase(const lv_font_t* font, const lv_font_t* base);

/**
 * Scales a tight @p src_w x @p src_h alpha plane to fit a @p side x @p side square, aspect
 * kept and centered. Shrinking averages the source pixels each output pixel covers;
 * enlarging repeats the nearest one.
 */
std::vector<uint8_t> scale_alpha_mask(const uint8_t* alpha, uint32_t src_w, uint32_t src_h,
                                      uint32_t side);

} // namespace helix::ui::icon
