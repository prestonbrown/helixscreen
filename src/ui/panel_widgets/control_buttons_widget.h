// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "core/subject.h"
#include "panel_widget.h"
#include "subject_managed_panel.h"

#include <string>
#include <vector>

namespace helix {

/// How the two print-control buttons are laid out in a given box.
struct ControlButtonsLayout {
    bool column = false; ///< buttons stacked top to bottom
    bool labels = false; ///< buttons show their text beside the icon
    bool fill = false;   ///< buttons take the tile's full height, uncapped
};

/// Decide the layout for a tile of @p colspan x @p rowspan tracks drawn at
/// @p width_px x @p height_px. Buttons stack when the box is taller than it is
/// wide, and fill the tile's height once it is two cells tall. Labels
/// show only at two cells wide or more, never at the Tiny breakpoint, and only
/// when each button is at least @p button_need_px wide: the widest icon, gap,
/// label and horizontal padding a button draws. @p pad_px is the tile's inner
/// padding on each side and @p gap_px the space between the buttons.
ControlButtonsLayout decide_control_buttons_layout(int colspan, int rowspan, int width_px,
                                                   int height_px, int pad_px, int gap_px,
                                                   int button_need_px, bool tiny_breakpoint);

/// Home-panel widget with two print-control buttons: a primary Pause/Resume
/// button and a Stop button. Icon, label text, enabled state, and click
/// handling are owned by the shared helix::ui::PrintControlButtons singleton;
/// this widget only decides the layout for its size.
class ControlButtonsWidget : public PanelWidget {
  public:
    explicit ControlButtonsWidget(const std::string& instance_id);
    ~ControlButtonsWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;

    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;

    /// Widest a labelled button draws: icon, gap, the widest label it can
    /// show and its inset. 0 before the tree exists.
    [[nodiscard]] int button_need_px() const;

  private:
    lv_obj_t* widget_obj_ = nullptr;
    ObserverGuard language_observer_;

    // This copy's layout verdict, owned by instance_subjects() and created in the
    // constructor: the manager parses this tile's XML before attach() runs.
    lv_subject_t* labels_subject_ = nullptr;
    lv_subject_t* column_subject_ = nullptr;
    lv_subject_t* fill_subject_ = nullptr;
};

} // namespace helix
