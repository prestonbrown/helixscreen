// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl/lvgl.h"

#include <cstdint>

namespace helix::ui {

/**
 * @brief Drawn width of @p txt in @p font, as lv_draw_label would lay it out
 *
 * Measuring by any other route (byte counts, glyph advances summed by hand)
 * drifts from what is rendered, and a layout decided on a width the label does
 * not draw clips or leaves a gap.
 *
 * A measured-exact fit still renders as an overlap by a pixel or two, so a
 * caller budgeting text should keep a comfort margin rather than treating this
 * as an upper bound.
 *
 * @param txt           NUL-terminated text; nullptr measures 0
 * @param font          face to measure in; nullptr measures 0
 * @param letter_space  extra tracking the label will apply
 */
int32_t text_width(const char* txt, const lv_font_t* font, int32_t letter_space = 0);

/// text_width() over the first @p len bytes of @p txt, for a caller measuring a prefix or a
/// slice of a longer string that need not be NUL-terminated at @p len.
int32_t text_width_n(const char* txt, uint32_t len, const lv_font_t* font,
                     int32_t letter_space = 0);

/// How far to shift a label showing @p txt in @p font, sized to its text, so the drawn glyphs'
/// own box centers where the label's box center stood. A label box spans the font's whole line,
/// ascent and descent, and each glyph's advance, so a digit centered by its box alone stands
/// off its middle by a pixel or more, more as the font grows. (0, 0) for no text or no font.
lv_point_t text_ink_center_shift(const char* txt, const lv_font_t* font, int32_t letter_space = 0);

/// text_width() of what @p label shows, in its own font and letter space: the
/// same whether the label is shown or hidden. A label that cuts a long text
/// short with dots has had its text rewritten in place, so it measures as wide
/// as what its box shows, which is the room the label takes.
int32_t label_width(lv_obj_t* label);

/**
 * @brief True when a label @p wide pixels wide fits a line @p room pixels wide
 *        beside @p reserved pixels of anything else on it.
 *
 * One rule for every surface that places something beside a label. A line
 * with no room fits nothing, so a parent not laid out yet never reads as
 * roomy.
 */
constexpr bool fits_beside(int32_t room, int32_t reserved, int32_t wide) {
    return room > 0 && reserved + wide <= room;
}

/**
 * @brief The gap a flex line keeps between two of its items: its column padding,
 *        and never less than #space_xs, so two texts placed beside each other
 *        cannot touch where the line sets no gap of its own.
 */
int32_t gap_beside(lv_obj_t* line);

/**
 * @brief Widen a closed dropdown so its button text and arrow both fit.
 *
 * lv_dropdown reports no content width, so width="content" falls back to the
 * min width the XML gives it; text set later (lv_dropdown_set_text) is not
 * measured. Call after setting the text. Never narrower than the XML min width.
 */
void fit_dropdown_to_text(lv_obj_t* dropdown);

/**
 * @brief Show @p full when its text fits its parent's content width, else @p fallback.
 *
 * For a label with a shorter form ("220°C / 60°C" or "220°C") where an
 * ellipsis would cut the part that matters. Measures @p full's text whether or
 * not it is shown, so call it again whenever the parent resizes or the text changes.
 * @p reserved is the width of anything else on the line, which the text cannot use.
 */
void show_label_that_fits(lv_obj_t* full, lv_obj_t* fallback, int32_t reserved = 0);

/**
 * @brief @p full when it fits @p label's box in the label's own font, else @p fallback.
 *
 * For a bounded label with one line ("Load Gate 0" or "Gate 0") where an
 * ellipsis would cut the part that matters. A label not laid out yet has no
 * room, so it gets @p fallback until its size is known; call it again when the
 * label resizes or the text changes.
 */
[[nodiscard]] const char* text_that_fits(lv_obj_t* label, const char* full, const char* fallback);

} // namespace helix::ui
