// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/process_async_timers.h"
#include "misc/lv_timer_private.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "scope_exit.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "changed definitions rebuild every widget list",
                 "[widget_registry]") {
    // Panels list widgets through their gate-observer rebuild slot, so both a
    // home panel and a catalog register one; notify schedules an async
    // rebuild per panel rather than rebuilding inline.
    int home = 0, catalog = 0;
    auto& mgr = PanelWidgetManager::instance();
    mgr.setup_gate_observers("test_home", [&] { ++home; });
    mgr.setup_gate_observers("test_catalog", [&] { ++catalog; });
    mgr.notify_widget_defs_changed();
    process_lvgl(50);
    process_async_timers();
    CHECK(home == 1);
    CHECK(catalog == 1);
    PanelWidgetManager::clear_gate_observers("test_home");
    PanelWidgetManager::clear_gate_observers("test_catalog");
}
