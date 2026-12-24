// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/static_panel_registry.h"
#include "overlay_base.h"

#include <functional>

namespace helix::ui {

/**
 * @brief The home page layout picker, a slide-in panel
 *
 * One card per template, each mapping its tiles as they land on the page it would
 * fill. A tap answers with that card's value, once, after the panel has gone back to
 * the home screen; Back answers nothing. HomePanel decides what each choice does and
 * opens the panel through GridEditMode while an edit session is running, so the session
 * and its page survive the panel covering the grid.
 */
class HomeLayoutPickerOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(HomeLayoutPickerOverlay)

    struct Handlers {
        /// Builds each card's map into the tree (its tiles and track grid).
        std::function<void(lv_obj_t* root)> build_maps;
        /// Gives each map its page's proportions at the width the card has now.
        std::function<void(lv_obj_t* root)> size_maps;
        /// A card was tapped: its value (0 Glance, 1 Balanced, 2 Pro, 3 Empty).
        std::function<void(int choice)> on_chosen;
    };

    const char* get_name() const override {
        return "Home Layout Picker";
    }
    const char* xml_component() const override {
        return "home_layout_picker_overlay";
    }
    /// The maps are built from the page each open names.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void register_callbacks() override;

    /// Take what the next show() builds from and answers to. Refused (false) while the
    /// panel is open, so the open one keeps its own.
    bool prepare(Handlers handlers);

  protected:
    void before_show() override;
    /// An XML hot reload rebuilds the tree: fill it as a fresh open does.
    void repopulate() override {
        before_show();
    }
    void on_dismissed() override;

  private:
    static void size_maps_cb(lv_event_t* e);
    void choose(int choice);

    Handlers handlers_;
};

/// The one picker the home screen opens.
inline HomeLayoutPickerOverlay& get_home_layout_picker_overlay() {
    return lazy_global<HomeLayoutPickerOverlay>("HomeLayoutPickerOverlay");
}

} // namespace helix::ui
