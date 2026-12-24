// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/static_panel_registry.h"
#include "overlay_base.h"
#include "tile_preview.h"

#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: config_ held by value

namespace helix {

/**
 * @brief The Temperature Graph tile's settings panel: which curves draw, in which color,
 *        and what the graph follows, beside the graph itself.
 *
 * GridEditMode opens it from the gear (PanelWidget::edit_settings_overlay()). The tile
 * hands it the config it draws. The graph, drawn by its own widget (TilePreview), shows
 * every change as it is made, and each change is saved as it is made.
 *
 * One list holds the two follow switches, then a row per series: a swatch (a tap steps
 * through the palette), the sensor's name and an on/off switch.
 */
class TempGraphSettingsOverlay : public OverlayBase {
  public:
    TempGraphSettingsOverlay() = default;
    ~TempGraphSettingsOverlay() override;
    HELIX_KIND_TAG(TempGraphSettingsOverlay)

    const char* get_name() const override {
        return "Temperature Graph Config";
    }
    const char* xml_component() const override {
        return "temp_graph_settings_overlay";
    }

    /// Edit tile @p widget_id of @p panel_id, drawn with @p config, at the next show().
    void edit(const std::string& panel_id, const std::string& widget_id,
              const nlohmann::json& config);

    void init_subjects() override;
    void register_callbacks() override;
    /// The rows are published before the XML <repeat> that expands them is built.
    lv_obj_t* create(lv_obj_t* parent) override;
    void on_activate() override;
    /// The rows are built into the tree (create()), so every open builds a fresh one.
    bool keep_tree_when_closed() const override {
        return false;
    }
    void repopulate() override;
    bool rebuild_safe() const override {
        return true;
    }

    /// Step row @p idx's series colour to the next palette entry.
    void cycle_color(size_t idx);
    void set_series_on(size_t idx, bool on);
    void set_follow(bool on);
    void set_follow_tool(bool on);

  protected:
    void before_show() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_dismissed() override;
    /// The tree the tile was drawn in is gone, and the tile's widget with it.
    void on_ui_destroyed() override;

  private:
    /// Per-row state for sensor toggles
    struct SensorRow {
        std::string name;    ///< Klipper sensor key
        std::string display; ///< Human-readable name
        int color_idx = 0;   ///< Index into the series palette (temp_graph_series_color)
    };

    /// Publish one subject slot per series (name, colour, on/off) and the
    /// row count the XML <repeat> expands.
    void populate_sensor_list();
    /// The config with this panel's settings applied.
    nlohmann::json build_config() const;
    /// Save the settings and show them in the graph.
    void apply();
    void show_preview();

    std::string panel_id_;
    std::string widget_id_;
    nlohmann::json config_;
    std::vector<SensorRow> rows_;
    TilePreview preview_;
};

inline TempGraphSettingsOverlay& get_temp_graph_settings_overlay() {
    return lazy_global<TempGraphSettingsOverlay>("TempGraphSettingsOverlay");
}

} // namespace helix
