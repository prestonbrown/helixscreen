// SPDX-License-Identifier: GPL-3.0-or-later

#include "tile_preview.h"

#include "ui_utils.h"

#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl.h"
#include "panel_widget.h"
#include "panel_widget_registry.h"
#include "src/ui/panel_widgets/tile_sizing.h"

#include <spdlog/spdlog.h>

#include <vector>

namespace helix {

namespace {

/// A press must reach nothing in the copy: a tile's tap runs a macro or opens a screen.
void make_inert(lv_obj_t* obj) {
    lv_obj_set_clickable(obj, false);
    const uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; ++i) {
        make_inert(lv_obj_get_child(obj, i));
    }
}

} // namespace

TilePreview::~TilePreview() {
    stop();
}

bool TilePreview::show(lv_obj_t* frame, const std::string& widget_type,
                       const nlohmann::json& config) {
    stop();
    const PanelWidgetDef* def = find_widget_def(widget_type);
    if (!frame || !def || !def->factory) {
        return false;
    }
    frame_ = frame;
    widget_type_ = widget_type;
    // Its own id: the copy on the home grid keeps its subjects.
    widget_ = def->factory(widget_type + ":preview");
    if (!widget_) {
        return false;
    }
    widget_->set_config(config.is_object() ? config : nlohmann::json::object());
    const std::string component = widget_->get_component_name();
    std::vector<const char*> attrs = widget_->component_attrs();
    lv_obj_t* tile = static_cast<lv_obj_t*>(lv_xml_create(frame, component.c_str(), attrs.data()));
    if (!tile) {
        spdlog::warn("[TilePreview] Cannot create component '{}'", component);
        widget_.reset();
        return false;
    }
    tile_ = tile;
    lv_obj_set_size(tile, lv_pct(100), lv_pct(100));
    lv_obj_update_layout(frame);
    if (auto* sizing = widget_->tile_sizing()) {
        sizing->set_content_root(tile);
    }
    widget_->attach_tile(tile, lv_screen_active());
    widget_->notify_size_changed(1, 1, lv_obj_get_content_width(frame),
                                 lv_obj_get_content_height(frame));
    make_inert(tile);
    if (!paused_) {
        widget_->on_activate();
    }
    return true;
}

void TilePreview::apply(const nlohmann::json& config) {
    if (!frame_ || widget_type_.empty()) {
        return;
    }
    show(frame_, widget_type_, config);
}

void TilePreview::pause() {
    paused_ = true;
    if (widget_) {
        widget_->on_deactivate();
    }
}

void TilePreview::resume() {
    paused_ = false;
    if (widget_) {
        widget_->on_activate();
    }
}

void TilePreview::stop() {
    if (widget_) {
        widget_->on_deactivate();
        widget_->detach_tile();
    }
    // Clicks in the panel call this, so the tile goes the deferred way.
    helix::ui::safe_delete_deferred(tile_);
    tile_ = nullptr;
    widget_.reset();
}

} // namespace helix
