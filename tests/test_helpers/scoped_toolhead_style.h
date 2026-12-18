// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "settings_manager.h"
#include "toolhead_style.h"

namespace helix::test {

/// Sets the toolhead style for one case and restores the previous one.
struct ScopedToolheadStyle {
    helix::ToolheadStyle previous;
    explicit ScopedToolheadStyle(helix::ToolheadStyle style)
        : previous(prepared().get_toolhead_style()) {
        helix::SettingsManager::instance().set_toolhead_style(style);
    }
    // The style lives in a subject; without one, set_toolhead_style() stores nothing.
    static helix::SettingsManager& prepared() {
        helix::SettingsManager::instance().init_subjects();
        return helix::SettingsManager::instance();
    }
    ~ScopedToolheadStyle() {
        helix::SettingsManager::instance().set_toolhead_style(previous);
    }
    ScopedToolheadStyle(const ScopedToolheadStyle&) = delete;
    ScopedToolheadStyle& operator=(const ScopedToolheadStyle&) = delete;
};

} // namespace helix::test
