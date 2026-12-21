// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "full_page_tile_widget.h"

#include <utility>

namespace helix {

FullPageTileWidget::FullPageTileWidget(const std::string& instance_id,
                                       TileSizing::Content tile_content, std::string function,
                                       std::function<FullPageContent&()> content,
                                       FullPageHost::EmbedFn embed)
    : TiledPanelWidget(instance_id, std::move(tile_content)),
      full_page_(sizing_, std::move(function), std::move(content), std::move(embed)) {}

FullPageTileWidget::~FullPageTileWidget() {
    FullPageTileWidget::detach();
}

void FullPageTileWidget::attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) {
    parent_screen_ = parent_screen;
    full_page_.attach(widget_obj);
    install_delete_hook(widget_obj);
}

void FullPageTileWidget::detach() {
    uninstall_delete_hook();
    full_page_.detach();
    parent_screen_ = nullptr;
}

void FullPageTileWidget::on_hooked_root_deleted() {
    full_page_.on_tile_deleted();
}

void FullPageTileWidget::on_activate() {
    full_page_.activate();
}

void FullPageTileWidget::on_deactivate() {
    full_page_.deactivate();
}

void FullPageTileWidget::on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
    TiledPanelWidget::on_size_changed(colspan, rowspan, width_px, height_px);
    full_page_.set_placement(fills_extra_page(), page_index());
}

} // namespace helix
