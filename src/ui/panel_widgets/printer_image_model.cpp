// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_image_model.h"

#include "core/subject.h"
#include "subject_debug_registry.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

namespace helix::printer_image_model {

namespace {

Subject s_printer_type;
char s_printer_type_buffer[64];
Subject s_info_visible;
WidgetSubjects s_subjects{"PrinterImageModelSubjects"};

} // namespace

void init_subjects() {
    s_subjects.ensure_init([] {
        s_printer_type.init_string(s_printer_type_buffer, nullptr, sizeof(s_printer_type_buffer),
                                   "");
        s_subjects.publish("printer_type_text", &s_printer_type);
        HELIX_SUBJECT_DEBUG_REGISTER(&s_printer_type, "printer_type_text", LV_SUBJECT_TYPE_STRING);
        s_info_visible.init_int(0);
        s_subjects.publish("printer_info_visible", &s_info_visible);
        HELIX_SUBJECT_DEBUG_REGISTER(&s_info_visible, "printer_info_visible", LV_SUBJECT_TYPE_INT);
        spdlog::debug("[PrinterImageModel] Subjects initialized");
    });
}

void show_printer_name(const std::string& display_name) {
    init_subjects();
    lv_subject_set_string(&s_printer_type, display_name.c_str());
    // Always shown, so the flex layout stays the same (hidden removes it from flex).
    lv_subject_set_int(&s_info_visible, 1);
}

} // namespace helix::printer_image_model
