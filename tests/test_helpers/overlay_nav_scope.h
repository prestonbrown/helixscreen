// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_nav_manager.h"

#include "lvgl.h"

#include <array>

namespace helix::test {

/// A navigation stack with seven empty root panels on @p screen and Home active, so an
/// overlay under test can be shown, covered and popped as in the app. The destructor
/// tears the stack down; destroy the overlay under test first.
class OverlayNavScope {
  public:
    explicit OverlayNavScope(lv_obj_t* screen) {
        auto& nav = NavigationManager::instance();
        nav.init();
        for (auto& root : roots_) {
            root = lv_obj_create(screen);
        }
        nav.set_panels(roots_.data());
        nav.activate_initial_panel();
    }
    ~OverlayNavScope() {
        NavigationManager::instance().deinit_subjects();
    }
    OverlayNavScope(const OverlayNavScope&) = delete;
    OverlayNavScope& operator=(const OverlayNavScope&) = delete;

  private:
    std::array<lv_obj_t*, kUiPanelCount> roots_{};
};

} // namespace helix::test
