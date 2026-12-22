// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_overlay_width_class.cpp
 * @brief Overlay width classification (#1178): a destination is parked on (drill-downs
 *        inherit it), a transient layer is opened over something. Push-time wiring is in
 *        test_overlay_width_push.cpp.
 */

#include "ui_nav_manager.h"

#include "overlay_class.h"

#include "../catch_amalgamated.hpp"

using helix::OverlayClass;
using helix::PanelId;
using helix::resolve_overlay_is_destination;

TEST_CASE("Overlay class: explicit, else the overlay beneath, else the nav root",
          "[overlay][width][1178]") {
    constexpr auto kDestination = OverlayClass::Destination;
    constexpr auto kInherit = OverlayClass::Inherit;
    struct Row {
        const char* name;
        OverlayClass cls;
        bool has_parent, parent_dest, root_dest, destination;
    };
    const Row rows[] = {
        // AMS and Print Status are promoted: full width from any launcher.
        {"promoted over nothing", kDestination, false, false, false, true},
        {"promoted over a transient", kDestination, true, false, false, true},
        {"parent is a destination", kInherit, true, true, false, true},
        {"parent is transient", kInherit, true, false, false, false},
        {"parent beats a destination root", kInherit, true, false, true, false},
        {"first overlay on Settings", kInherit, false, false, true, true},
        {"first overlay on Advanced", kInherit, false, false, false, false},
        {"a stale parent flag is ignored", kInherit, false, true, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(resolve_overlay_is_destination(row.cls, row.has_parent, row.parent_dest,
                                             row.root_dest) == row.destination);
    }

    for (PanelId root : {PanelId::Home, PanelId::PrintSelect, PanelId::Controls, PanelId::Filament,
                         PanelId::Settings, PanelId::Advanced}) {
        CAPTURE(static_cast<int>(root));
        CHECK(helix::nav_root_is_destination(root) == (root == PanelId::Settings));
    }
}
