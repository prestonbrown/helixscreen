// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "helix/ui/text_metrics.h"

#include "lvgl/src/misc/lv_text_private.h" // lv_text_get_width
#include "theme_manager.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>

namespace helix::ui {

int32_t text_width_n(const char* txt, uint32_t len, const lv_font_t* font, int32_t letter_space) {
    if (!txt || !font || len == 0) {
        return 0;
    }
    lv_text_attributes_t attributes = {};
    attributes.letter_space = letter_space;
    attributes.max_width = LV_COORD_MAX;
    attributes.text_flags = LV_TEXT_FLAG_NONE;
    return lv_text_get_width(txt, len, font, &attributes);
}

int32_t text_width(const char* txt, const lv_font_t* font, int32_t letter_space) {
    if (!txt) {
        return 0;
    }
    return text_width_n(txt, static_cast<uint32_t>(std::strlen(txt)), font, letter_space);
}

lv_point_t text_ink_center_shift(const char* txt, const lv_font_t* font, int32_t letter_space) {
    if (!txt || !*txt || !font)
        return {0, 0};
    // The glyphs' box, from the top-left of the label's line, placed as lv_draw_label places
    // them: each at the pen, raised from the baseline by its own offset.
    int32_t x1 = INT32_MAX, y1 = INT32_MAX, x2 = INT32_MIN, y2 = INT32_MIN;
    int32_t pen = 0;
    uint32_t i = 0;
    uint32_t letter = lv_text_encoded_next(txt, &i);
    while (letter) {
        const uint32_t next = lv_text_encoded_next(txt, &i);
        lv_font_glyph_dsc_t g = {};
        if (lv_font_get_glyph_dsc(font, &g, letter, next) && g.box_w > 0 && g.box_h > 0) {
            const int32_t top = (font->line_height - font->base_line) - g.box_h - g.ofs_y;
            x1 = std::min(x1, pen + g.ofs_x);
            x2 = std::max(x2, pen + g.ofs_x + g.box_w);
            y1 = std::min(y1, top);
            y2 = std::max(y2, top + g.box_h);
        }
        pen += g.adv_w + letter_space;
        letter = next;
    }
    if (x1 > x2)
        return {0, 0};
    // The label's box: its text's width, one line tall.
    const int32_t w = text_width(txt, font, letter_space);
    const int32_t h = lv_font_get_line_height(font);
    return {(int32_t)std::lround((float)(w - x1 - x2) / 2.0f),
            (int32_t)std::lround((float)(h - y1 - y2) / 2.0f)};
}

void fit_dropdown_to_text(lv_obj_t* dropdown) {
    if (!dropdown)
        return;
    const char* text = lv_dropdown_get_text(dropdown);
    char selected[64] = {};
    if (!text) {
        lv_dropdown_get_selected_str(dropdown, selected, sizeof(selected));
        text = selected;
    }
    const lv_font_t* font = lv_obj_get_style_text_font(dropdown, LV_PART_MAIN);
    const lv_font_t* arrow_font = lv_obj_get_style_text_font(dropdown, LV_PART_INDICATOR);
    // DECLARATIVE_OK: measured layout; the dropdown cannot size itself to its text.
    const int32_t arrow = arrow_font ? lv_font_get_line_height(arrow_font) : 0;
    const int32_t width = text_width(text, font) + arrow +
                          lv_obj_get_style_pad_left(dropdown, LV_PART_MAIN) +
                          lv_obj_get_style_pad_right(dropdown, LV_PART_MAIN) +
                          lv_obj_get_style_pad_column(dropdown, LV_PART_MAIN) +
                          2 * lv_obj_get_style_border_width(dropdown, LV_PART_MAIN);
    const int32_t min_w = lv_obj_get_style_min_width(dropdown, LV_PART_MAIN);
    lv_obj_set_width(dropdown, LV_MAX(width, min_w));
}

int32_t label_width(lv_obj_t* label) {
    return text_width(lv_label_get_text(label), lv_obj_get_style_text_font(label, LV_PART_MAIN),
                      lv_obj_get_style_text_letter_space(label, LV_PART_MAIN));
}

int32_t gap_beside(lv_obj_t* line) {
    const int32_t own = line ? lv_obj_get_style_pad_column(line, LV_PART_MAIN) : 0;
    return std::max<int32_t>(own, theme_manager_get_spacing("space_xs"));
}

void show_label_that_fits(lv_obj_t* full, lv_obj_t* fallback, int32_t reserved) {
    if (!full || !fallback) {
        return;
    }
    lv_obj_t* parent = lv_obj_get_parent(full);
    if (!parent) {
        return;
    }
    const int32_t room = lv_obj_get_content_width(parent);
    const bool fits = fits_beside(room, reserved, label_width(full));
    // DECLARATIVE_OK: measured layout; which line shows depends on drawn text width.
    lv_obj_set_hidden(full, !fits);
    lv_obj_set_hidden(fallback, fits);
}

const char* text_that_fits(lv_obj_t* label, const char* full, const char* fallback) {
    if (!label || !full) {
        return fallback;
    }
    const int32_t wide = text_width(full, lv_obj_get_style_text_font(label, LV_PART_MAIN),
                                    lv_obj_get_style_text_letter_space(label, LV_PART_MAIN));
    return fits_beside(lv_obj_get_content_width(label), 0, wide) ? full : fallback;
}

} // namespace helix::ui
