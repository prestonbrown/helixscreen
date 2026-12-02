// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/subject.h"

#include <string>

/// Publishing to the subjects a declarative dropdown binds (`bind_options`,
/// `bind_selected`).
namespace helix::ui {

/// Sets a dropdown's options only when they changed: a reset list loses the selection.
inline void publish_options(Subject& subject, const std::string& options) {
    if (options != lv_subject_get_string(&subject)) {
        lv_subject_set_string(&subject, options.c_str());
    }
}

/// Always delivered: a refilled list, or a pick that changed nothing, leaves the dropdown
/// somewhere the stored value does not say.
inline void publish_selected(Subject& subject, int index) {
    if (index != lv_subject_get_int(&subject)) {
        lv_subject_set_int(&subject, index);
    } else {
        lv_subject_notify(&subject);
    }
}

} // namespace helix::ui
