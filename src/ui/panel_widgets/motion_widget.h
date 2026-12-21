// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "src/ui/panel_widgets/full_page_tile_widget.h"

#include <string>

namespace helix {

/// What a Motion full page hosts, for jump_to_full_page().
inline constexpr const char kMotionFunction[] = "motion";

/// Open the motion controls from a home tile: the Motion full page when one is
/// placed, else the Motion overlay on @p parent_screen.
void open_motion_controls(lv_obj_t* parent_screen);

/// The Motion tile; its full page hosts the Motion overlay's own tree.
class MotionWidget : public FullPageTileWidget {
  public:
    explicit MotionWidget(const std::string& instance_id);

    static void clicked_cb(lv_event_t* e);

  private:
    void handle_click();
};

void register_motion_widget();

} // namespace helix
