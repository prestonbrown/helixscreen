// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "src/ui/panel_widgets/full_page_tile_widget.h"

#include <string>

namespace helix {

/// What a Filament operations full page hosts, for jump_to_full_page().
inline constexpr const char kFilamentOpsFunction[] = "filament";

/// Open filament operations from a home tile: the full page when one is placed,
/// else the Filament panel, the same request as its navigation bar button.
void open_filament_controls();

/// The Filament operations tile; its full page shows the Filament panel's own
/// tree, lent by the navigation bar's panel container.
class FilamentOpsWidget : public FullPageTileWidget {
  public:
    explicit FilamentOpsWidget(const std::string& instance_id);

    static void clicked_cb(lv_event_t* e);

  private:
    void handle_click();
};

void register_filament_ops_widget();

} // namespace helix
