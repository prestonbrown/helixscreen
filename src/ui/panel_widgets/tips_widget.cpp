// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tips_widget.h"

#include "ui_toast_manager.h"

#include "featured_tip.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {
void register_tips_widget() {
    register_widget_factory("tips", [](const std::string& instance_id) {
        return std::make_unique<TipsWidget>(instance_id);
    });
    // Before any XML is parsed
    TipLine::register_xml_callbacks();
}
} // namespace helix

using namespace helix;

TipsWidget::TipsWidget(const std::string& instance_id)
    : PanelWidget(instance_id),
      // This copy's own line: each copy rotates its own tips and fits them to its box.
      line_(instance_subjects().add_string("status_text", 512, "Welcome to HelixScreen"),
            // 1 while the label shows a featured line, which hides the "Tip:" label
            instance_subjects().add_int("tip_is_featured", 0), [this] { record_interaction(); }) {}

TipsWidget::~TipsWidget() {
    detach();
}

void TipsWidget::attach(lv_obj_t* widget_obj, lv_obj_t* /*parent_screen*/) {
    line_.set_featured_only(featured_only_);
    line_.attach(widget_obj);
    spdlog::debug("[TipsWidget] Attached");
}

void TipsWidget::detach() {
    line_.detach();
    spdlog::debug("[TipsWidget] Detached");
}

void TipsWidget::on_activate() {
    line_.start();
}

void TipsWidget::on_deactivate() {
    line_.stop();
}

void TipsWidget::on_size_changed(int /*colspan*/, int /*rowspan*/, int width_px, int height_px) {
    line_.set_box(width_px, height_px, width_px < widget_size::w_wide());
}

bool TipsWidget::fits_at(int width_px, int /*height_px*/) const {
    // Measured in font_heading, the larger of the two faces the tile draws in, so
    // the answer cannot turn from yes back to no where wider tiles switch to it.
    return width_px >= TipLine::min_width_px(false);
}

void TipsWidget::set_config(const nlohmann::json& config) {
    featured_only_ = featured_tip::featured_only(config);
    line_.set_featured_only(featured_only_);
}

bool TipsWidget::on_edit_configure() {
    featured_only_ = !featured_only_;
    nlohmann::json config = nlohmann::json::object();
    config[featured_tip::kConfigFeaturedOnly] = featured_only_;
    save_widget_config(config);
    spdlog::info("[TipsWidget] Featured lines {} tips", featured_only_ ? "replace" : "mix with");
    ToastManager::instance().show(ToastSeverity::INFO,
                                  featured_only_ ? lv_tr("Lines from other apps replace tips")
                                                 : lv_tr("Lines from other apps mix with tips"));
    return true;
}
