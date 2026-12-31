// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_edit_filament_panel.h"

#include "ui_ams_edit_overlay.h"

namespace helix::ui {

AmsEditFilamentPanel& get_ams_edit_filament_panel() {
    return lazy_global<AmsEditFilamentPanel>("AmsEditFilamentPanel");
}

void AmsEditFilamentPanel::open(lv_obj_t* parent_screen) {
    show(parent_screen);
}

void AmsEditFilamentPanel::on_dismissed() {
    get_ams_edit_overlay().handle_brand_panel_closed();
}

bool AmsEditFilamentPanel::hold_user_back() {
    return get_ams_edit_overlay().leave_material_question();
}

} // namespace helix::ui
