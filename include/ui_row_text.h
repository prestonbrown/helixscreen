// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl/lvgl.h"
#include "lvgl/src/widgets/label/lv_label_private.h" // translation_tag: LVGL has no getter

#include <cstdint>
#include <cstring>

namespace helix::ui {

/// Whether @p label's text is @p text, read through a "dots" truncation: LVGL writes the
/// dots over the text in place and keeps the bytes they replaced, so the text it was
/// given is the bytes before `dot_begin`, the saved bytes, and what follows them.
inline bool label_text_is(lv_obj_t* label, const char* text) {
    // lv_label.c's LV_LABEL_DOT_BEGIN_INV, which it keeps private: no dots written.
    constexpr uint32_t kNoDots = 0xFFFFFFFF;
    const auto* l = reinterpret_cast<const lv_label_t*>(label);
    if (!l->text) {
        return false;
    }
    if (l->dot_begin == kNoDots || l->static_txt) {
        return std::strcmp(l->text, text) == 0;
    }
    const size_t begin = l->dot_begin;
    if (std::strncmp(l->text, text, begin) != 0) {
        return false;
    }
    const char* rest = text + begin;
    size_t i = 0;
    for (; i < sizeof(l->dot) && l->dot[i]; ++i) {
        if (rest[i] != l->dot[i]) {
            return false;
        }
    }
    if (i < sizeof(l->dot)) {
        return rest[i] == '\0';
    }
    return std::strcmp(l->text + begin + i, rest + i) == 0;
}

/// Sets the text of the label named @p label_name inside an XML-created row.
///
/// For text a user, the printer or a plugin supplies (printer, file, object,
/// material, device, macro and widget names). helix-xml resolves a prop value
/// starting with '#' as a const reference and drops it when no such const
/// exists, so that text cannot travel as a prop: the label would come up blank.
///
/// Text the label already holds (truncated or not) is left alone: LVGL re-lays out
/// and repaints a label on every set, equal text or not. A label still carrying a
/// translation tag is set anyway, since setting is what drops the tag that would
/// retranslate it.
inline void set_row_label_text(lv_obj_t* row, const char* label_name, const char* text) {
    lv_obj_t* label = row ? lv_obj_find_by_name(row, label_name) : nullptr;
    if (!label) {
        return;
    }
    const char* want = text ? text : "";
    const auto* l = reinterpret_cast<const lv_label_t*>(label);
    if (l->translation_tag == nullptr && label_text_is(label, want)) {
        return;
    }
    // DECLARATIVE_OK: user text; as a prop a leading '#' reads as a const
    lv_label_set_text(label, want);
}

} // namespace helix::ui
