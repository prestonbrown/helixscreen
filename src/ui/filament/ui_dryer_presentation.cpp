// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_dryer_presentation.h"

#include "lvgl.h"

namespace helix::ui {

std::string drying_status_text(const DryerInfo& dryer) {
    if (!dryer.active) {
        return {};
    }
    const bool heating = dryer.phase == DryingPhase::Heating && dryer.target_temp_c > 0.0f;
    const char* phase = heating ? lv_tr("Heating") : lv_tr("Drying");
    std::string text = phase;
    // 0 is a cycle whose end the dryer does not report.
    if (dryer.remaining_min > 0) {
        text += kDryingTextSeparator;
        text += drying_time_left_text(dryer.remaining_min);
    }
    return text;
}

} // namespace helix::ui
