// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "src/ui/panel_widgets/tile_widget.h"

#include "panel_widget_registry.h"

namespace helix {

namespace {

/// What each tile here draws, for measurement. The value strings are worst
/// cases, never a live reading, so a size accepted while a tile reads one thing
/// still draws the widest thing it can ever show.
///
/// Only tiles with no widget class of their own. Every other centered-icon tile
/// owns a TileSizing on its own class, including the three heaters, which share
/// HeaterTempWidget, power_device (PowerDeviceWidget, under src/ui/widgets) and
/// filament (FilamentSensorWidget).
struct TileContentRow {
    const char* id;
    const char* widest_value;
    const char* widest_current;
    const char* label;
    bool has_value;
    /// A part of the tile is sized off the glyph, so the component takes
    /// tile_drawn_subject.
    bool glyph_sized_part;
    /// What stands where the glyph would publishes the least height it draws
    /// in, and the caption gives way to it (TileSizing::follow_icon_min_height).
    bool icon_min_height = false;
};

constexpr TileContentRow kPureXmlTiles[] = {
    {"notifications", "", "", "Alerts", false, true},
    {"firmware_restart", "", "", "Restart", false, false},
    {"lock", "", "", "Lock", false, false},
    {"estop", "", "", "E-Stop", false, false},
    // The spool view stands where a glyph would, and the caption is the one
    // panel_widget_ams.xml draws. A tile whose glyph box is too short for a
    // row of spools draws them without the caption.
    {"ams", "", "", "Filament", false, false, true},
};

} // namespace

void register_tile_widgets() {
    for (const auto& row : kPureXmlTiles) {
        // Only tiles nothing else claims. A widget with its own class owns its
        // sizing; registering over it would swap real behaviour for a shell
        // that merely measures, and silently, because the last registration
        // wins.
        const PanelWidgetDef* def = find_widget_def(row.id);
        if (!def || def->factory) {
            continue;
        }
        TileSizing::Content content{row.widest_value, row.widest_current, row.label, row.has_value};
        const bool glyph_sized_part = row.glyph_sized_part;
        const bool icon_min_height = row.icon_min_height;
        register_widget_factory(
            row.id, [content, glyph_sized_part, icon_min_height](const std::string& instance_id) {
                auto widget = std::make_unique<TileWidget>(instance_id, content);
                TileSizing* sizing = widget->tile_sizing();
                if (glyph_sized_part) {
                    sizing->add_subject_attr("tile_drawn_subject", sizing->drawn_subject_name());
                }
                if (icon_min_height) {
                    sizing->follow_icon_min_height();
                }
                return widget;
            });
    }
}

} // namespace helix
