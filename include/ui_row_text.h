// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl/lvgl.h"
#include "lvgl/src/widgets/label/lv_label_private.h" // translation_tag: LVGL has no getter

#include <cstring>

namespace helix::ui {

/// Sets the text of the label named @p label_name inside an XML-created row.
///
/// For text a user, the printer or a plugin supplies (printer, file, object,
/// material, device, macro and widget names). helix-xml resolves a prop value
/// starting with '#' as a const reference and drops it when no such const
/// exists, so that text cannot travel as a prop: the label would come up blank.
///
/// Text the label already shows is left alone: LVGL re-lays out and repaints a label
/// on every set, equal text or not. A label still carrying a translation tag is set
/// anyway, since setting is what drops the tag that would retranslate it.
inline void set_row_label_text(lv_obj_t* row, const char* label_name, const char* text) {
    lv_obj_t* label = row ? lv_obj_find_by_name(row, label_name) : nullptr;
    if (!label) {
        return;
    }
    const char* want = text ? text : "";
    const auto* l = reinterpret_cast<const lv_label_t*>(label);
    const char* shown = lv_label_get_text(label);
    if (l->translation_tag == nullptr && shown && std::strcmp(shown, want) == 0) {
        return;
    }
    // DECLARATIVE_OK: user text; as a prop a leading '#' reads as a const
    lv_label_set_text(label, want);
}

} // namespace helix::ui
