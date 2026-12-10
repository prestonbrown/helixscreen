// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_status_model.h"

#include "core/subject.h"
#include "printer_print_state.h"
#include "subject_managed_panel.h"
#include "widget_subjects.h"

namespace helix {

namespace {

Subject s_idle_filename;
Subject s_idle_detail;
Subject s_idle_has_last;
Subject s_idle_thumb_path;
char s_idle_filename_buf[160];
char s_idle_detail_buf[160];
char s_idle_thumb_path_buf[512];

WidgetSubjects s_subjects{"PrintStatusModelSubjects"};

} // namespace

const char* print_status_model_placeholder_thumb() {
    // Resolved to its bundle-absolute path: a raw "A:assets/images/..." literal
    // misses the /assets mount on firmware.
    return PrinterPrintState::no_thumbnail_placeholder();
}

void print_status_model_init_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_STRING(s_idle_filename, s_idle_filename_buf, "",
                                  "print_status_idle_filename", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_idle_detail, s_idle_detail_buf, "", "print_status_idle_detail",
                                  s_subjects);
        UI_MANAGED_SUBJECT_INT(s_idle_has_last, 0, "print_status_idle_has_last", s_subjects);
        UI_MANAGED_SUBJECT_STRING(s_idle_thumb_path, s_idle_thumb_path_buf,
                                  print_status_model_placeholder_thumb(),
                                  "print_status_idle_thumb_path", s_subjects);
    });
}

void print_status_model_set_idle_text(const char* filename, const char* detail, bool has_last) {
    lv_subject_set_string(&s_idle_filename, filename);
    lv_subject_set_string(&s_idle_detail, detail);
    lv_subject_set_int(&s_idle_has_last, has_last ? 1 : 0);
}

void print_status_model_set_idle_thumb(const char* src) {
    lv_subject_set_string(&s_idle_thumb_path, src);
}

} // namespace helix
