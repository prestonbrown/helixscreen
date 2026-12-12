// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_heater_row_fit.h"

#include "helix/ui/text_metrics.h"

namespace helix::ui {

namespace {

/// The heater row's top line: the nearest ancestor of @p widget holding the reading.
lv_obj_t* reading_of(lv_obj_t* widget) {
    for (lv_obj_t* candidate = widget; candidate != nullptr;
         candidate = lv_obj_get_parent(candidate)) {
        if (lv_obj_t* reading = lv_obj_find_by_name(candidate, "heater_row_reading")) {
            return reading;
        }
    }
    return nullptr;
}

} // namespace

void fit_heater_row(lv_obj_t* widget) {
    lv_obj_t* reading = reading_of(widget);
    lv_obj_t* line = reading ? lv_obj_get_parent(reading) : nullptr;
    lv_obj_t* slot = line ? lv_obj_find_by_name(line, "heater_row_name_slot") : nullptr;
    lv_obj_t* label = slot ? lv_obj_find_by_name(slot, "heater_row_label") : nullptr;
    lv_obj_t* group = slot ? lv_obj_get_parent(slot) : nullptr;
    if (!label || !group) {
        return;
    }

    // What the line holds besides the name: the reading, and the icon group's
    // other visible parts with the gaps between them and the name.
    // The icon group's own gaps, and the gap the line keeps before the reading.
    const int32_t gap = lv_obj_get_style_pad_column(group, LV_PART_MAIN);
    int32_t reserved = lv_obj_get_width(reading) + gap_beside(line);
    const uint32_t count = lv_obj_get_child_count(group);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t* child = lv_obj_get_child(group, static_cast<int32_t>(i));
        if (child != slot && !lv_obj_is_hidden(child)) {
            reserved += lv_obj_get_width(child) + gap;
        }
    }
    const bool fits = fits_beside(lv_obj_get_content_width(line), reserved, label_width(label));
    // DECLARATIVE_OK: measured layout; whether the name shows depends on drawn widths.
    lv_obj_set_hidden(slot, !fits);
}

} // namespace helix::ui
