// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"
#include "panel_widget.h"
#include "src/ui/panel_widgets/tip_line.h"

namespace helix {

/// The Tips home tile: one rotating tip line (TipLine) filling the tile.
class TipsWidget : public PanelWidget {
  public:
    explicit TipsWidget(const std::string& instance_id);
    ~TipsWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_activate() override;
    void on_deactivate() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    void set_config(const nlohmann::json& config) override;
    bool has_edit_configure() const override {
        return true;
    }
    /// Flips whether featured lines replace the tips, saves it and asks for a rebuild.
    bool on_edit_configure() override;
    /// Refuses a width whose title column cannot hold the widest unbreakable run of any tip title.
    bool fits_at(int width_px, int height_px) const override;

  private:
    TipLine line_;
    // Featured lines mix in with the tips unless the tile opts into replacing them (featured_tip.h)
    bool featured_only_ = false;
};

} // namespace helix
