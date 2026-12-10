// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "panel_widget.h"
#include "src/ui/panel_widgets/display_message_layout.h"

namespace helix {

/// Home widget for Klipper's display_status.message (M117 / SET_DISPLAY_TEXT), shown
/// whether or not a print is running. The text binds the display_message subject
/// PrinterPrintState already publishes; this class only decides, per tile size,
/// whether the message wraps or scrolls on one line and whether the icon fits, and
/// publishes that as this copy's subjects, which panel_widget_display_message.xml binds
/// as `${inst}_<name>`. It has no tap action: the
/// print status rows that show the same message have none either.
class DisplayMessageWidget : public PanelWidget {
  public:
    explicit DisplayMessageWidget(const std::string& instance_id);

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    bool fits_at(int width_px, int height_px) const override;

  private:
    DisplayMessageVerdict decide(int width_px, int height_px) const;
    void publish();

    /// This copy's subjects, owned by instance_subjects().
    struct Subjects {
        lv_subject_t* multiline;
        lv_subject_t* show_icon;
    };
    Subjects subj_;

    DisplayMessageVerdict verdict_;
};

void register_display_message_widget();

} // namespace helix
