// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "src/ui/panel_widgets/full_page_host.h"
#include "src/ui/panel_widgets/tiled_panel_widget.h"

#include <functional>
#include <string>

namespace helix {

/**
 * @brief A home tile that becomes the view it opens when it fills a page
 *
 * Owns the tile's FullPageHost and forwards the PanelWidget hooks that drive it:
 * attach and detach, the delete hook, page activation, placement. A widget with
 * more to bind overrides attach() / detach() and calls these first.
 *
 * Multi-instance: a compact tile on one page and a full page on another can both
 * exist, and the compact one jumps to the page (jump_to_full_page()).
 */
class FullPageTileWidget : public TiledPanelWidget {
  public:
    ~FullPageTileWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_activate() override;
    void on_deactivate() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;

    const FullPageHost& full_page() const {
        return full_page_;
    }

  protected:
    /// @p function names what the page hosts; @p content and @p embed are
    /// FullPageHost's.
    FullPageTileWidget(const std::string& instance_id, TileSizing::Content tile_content,
                       std::string function, std::function<FullPageContent&()> content,
                       FullPageHost::EmbedFn embed = {});

    void on_hooked_root_deleted() override;

    /// A tap on a full page's frame asks for the view it already shows.
    bool showing_full_page() const {
        return full_page_.is_full_page();
    }

    lv_obj_t* parent_screen() const {
        return parent_screen_;
    }

  private:
    FullPageHost full_page_;
    /// Null once detached or the screen is deleted.
    helix::ui::WidgetRef parent_screen_;
};

} // namespace helix
