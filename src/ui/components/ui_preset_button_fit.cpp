// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_preset_button_fit.h"

#include "helix/ui/text_metrics.h"

#include <cstring>
#include <initializer_list>

namespace helix::ui {

namespace {

/// The first widget under @p parent that carries one of @p names, or nullptr.
lv_obj_t* first_named(lv_obj_t* parent, std::initializer_list<const char*> names) {
    for (const char* name : names) {
        if (lv_obj_t* found = lv_obj_find_by_name(parent, name)) {
            return found;
        }
    }
    return nullptr;
}

} // namespace

lv_obj_t* preset_button_of(lv_obj_t* widget) {
    for (lv_obj_t* candidate = widget; candidate != nullptr;
         candidate = lv_obj_get_parent(candidate)) {
        const uint32_t count = lv_obj_get_child_count(candidate);
        for (uint32_t i = 0; i < count; ++i) {
            const char* child_name =
                lv_obj_get_name(lv_obj_get_child(candidate, static_cast<int32_t>(i)));
            if (child_name && std::strcmp(child_name, "preset_name_row") == 0) {
                return candidate;
            }
        }
    }
    return nullptr;
}

void fit_preset_button(lv_obj_t* button, lv_subject_t* has_macro, lv_subject_t* beside) {
    if (!button || !beside) {
        return;
    }
    lv_obj_t* name_row = lv_obj_find_by_name(button, "preset_name_row");
    lv_obj_t* name = first_named(button, {"preset_material_name", "spool_preset_label"});
    lv_obj_t* mark = first_named(button, {"preset_macro_mark", "spool_preset_macro_mark"});
    // DECLARATIVE_OK: measured layout; where the mark sits depends on drawn widths.
    bool fits = true;
    if (name_row && name && mark) {
        const int32_t room = lv_obj_get_content_width(name_row);
        fits = fits_beside(room,
                           label_width(mark) + lv_obj_get_style_pad_column(name_row, LV_PART_MAIN),
                           label_width(name));
    }
    lv_subject_set_int(beside, fits ? 1 : 0);

    const bool mark_before_temps = !fits && has_macro && lv_subject_get_int(has_macro) == 1;
    lv_obj_t* temps_row = lv_obj_find_by_name(button, "preset_temps_row");
    const int32_t reserved =
        mark_before_temps && temps_row && mark
            ? label_width(mark) + lv_obj_get_style_pad_column(temps_row, LV_PART_MAIN)
            : 0;
    show_label_that_fits(lv_obj_find_by_name(button, "preset_temps"),
                         lv_obj_find_by_name(button, "preset_nozzle_temp"), reserved);
}

} // namespace helix::ui
