// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/static_panel_registry.h"
#include "overlay_base.h"

namespace helix::ui {

/**
 * @brief Belt Tension's "Which belt is which?" slide-in panel
 *
 * Each path's Identify button buzzes that path's motor (the Belt Tension panel sends it
 * and gates it); the layout buttons write settings_belt_layout, which the panel
 * observes to rename every path label. A layout is saved the moment it is tapped, so
 * Back needs no answer.
 *
 * Belt Tension is told Suspended while this page is over it, so a tuning session goes on.
 */
class BeltNamesOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(BeltNamesOverlay)

    const char* get_name() const override {
        return "Belt Names";
    }
    const char* xml_component() const override {
        return "belt_names_overlay";
    }
    /// The page is opened from Belt Tension's own control and resumed by it.
    bool keeps_covered_view_running() const override {
        return true;
    }
    void register_callbacks() override;
};

/// The one page Belt Tension opens.
inline BeltNamesOverlay& get_belt_names_overlay() {
    return lazy_global<BeltNamesOverlay>("BeltNamesOverlay");
}

} // namespace helix::ui
