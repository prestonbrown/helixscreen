// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "panel_widget.h"

#include <memory>

namespace helix {
namespace ui {
class UiBufferSlider;
} // namespace ui

/// Home widget for the filament buffer: where the buffer between the feeder
/// and the extruder sits against its target. 1x1 is the upright slider with its
/// label and number; 2x1 adds the last minute as a trace and the lean in words.
/// Gated on a proportional reading existing (buffer_present).
class FilamentBufferWidget : public PanelWidget {
  public:
    explicit FilamentBufferWidget(const std::string& instance_id);
    ~FilamentBufferWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    /// Refuses a width that cannot stand the slider beside the widest reading.
    bool fits_at(int width_px, int height_px) const override;

  private:
    std::unique_ptr<ui::UiBufferSlider> slider_;
    /// `${inst}_wide`: 1 while this copy is two cells wide.
    lv_subject_t* wide_subject_ = nullptr;
};

} // namespace helix
