// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "overlay_base.h"

namespace helix::ui {

/**
 * The lane editor's Filament panel as an overlay over the editor: brands left,
 * products right, Confirm in the header. The picking state and its subjects
 * belong to AmsEditOverlay; this class is the screen that shows them. Leaving
 * the panel any way but Confirm drops the pick.
 */
class AmsEditFilamentPanel : public OverlayBase {
  public:
    void open(lv_obj_t* parent_screen);

    const char* get_name() const override {
        return "Filament Panel";
    }
    const char* xml_component() const override {
        return "ams_edit_filament_panel";
    }
    bool destroy_on_close() const override {
        return true;
    }
    HELIX_KIND_TAG(AmsEditFilamentPanel)

    bool hold_user_back() override;

  protected:
    void on_dismissed() override;
};

AmsEditFilamentPanel& get_ams_edit_filament_panel();

} // namespace helix::ui
