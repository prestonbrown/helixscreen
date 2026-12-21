// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "src/ui/panel_widgets/full_page_tile_widget.h"

#include <string>

namespace helix {

/// What a Files full page hosts, for jump_to_full_page().
inline constexpr const char kFilesFunction[] = "files";

/// Open the print files from a home tile: the Files full page when one is
/// placed, else the print file panel.
void open_print_files();

/// The Files tile; its full page shows the print file panel's own tree, lent by
/// the navigation bar's panel container.
class FilesWidget : public FullPageTileWidget {
  public:
    explicit FilesWidget(const std::string& instance_id);

    static void clicked_cb(lv_event_t* e);

  private:
    void handle_click();
};

void register_files_widget();

} // namespace helix
