// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_widget_ref.h"

#include "panel_widget.h"

#include <memory>
#include <string>

#include "hv/json.hpp" // JSON_HPP_OK: config_ held by value

namespace helix {

/**
 * @brief A tile's own drawing, built in a frame of its settings panel.
 *
 * The tile is a second copy of the registry widget, built the way the home grid builds
 * one (its XML component, then PanelWidget::attach_tile()) and given the config the
 * panel is editing, so a change shows exactly as the tile will draw it. The copy has an
 * instance id of its own, saves nothing, and takes no tap: a press on it neither runs a
 * macro nor opens a screen.
 *
 * Whatever the copy runs (a graph's samples) follows the panel: pause() while it is
 * covered or the display sleeps, resume() when it is back in front.
 */
class TilePreview {
  public:
    TilePreview() = default;
    ~TilePreview();
    TilePreview(const TilePreview&) = delete;
    TilePreview& operator=(const TilePreview&) = delete;

    /// Build the tile of registry widget @p widget_type (the id without a copy number)
    /// in @p frame, sized to the frame, with @p config. Replaces a tile already shown.
    /// False when the widget has no factory or its component cannot be created.
    bool show(lv_obj_t* frame, const std::string& widget_type, const nlohmann::json& config);

    /// Draw the tile again with @p config.
    void apply(const nlohmann::json& config);

    void pause();
    void resume();

    /// Remove the tile.
    void stop();

    [[nodiscard]] bool running() const {
        return tile_ != nullptr;
    }
    [[nodiscard]] PanelWidget* widget() const {
        return widget_.get();
    }

  private:
    std::unique_ptr<PanelWidget> widget_;
    helix::ui::WidgetRef frame_;
    helix::ui::WidgetRef tile_;
    std::string widget_type_;
    bool paused_ = false;
};

} // namespace helix
