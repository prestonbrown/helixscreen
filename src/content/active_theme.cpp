// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_theme.h"

namespace helix {

namespace {

ThemeData& record() {
    static ThemeData theme;
    return theme;
}

} // namespace

const ThemeData& active_theme() {
    return record();
}

void set_active_theme(const ThemeData& theme) {
    record() = theme;
}

} // namespace helix
