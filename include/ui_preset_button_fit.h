// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

namespace helix::ui {

/// The material preset button @p widget sits in (filament_preset_button.xml,
/// filament_spool_preset_button.xml): @p widget or the nearest ancestor with a
/// preset_name_row child. Nullptr when it is in none.
lv_obj_t* preset_button_of(lv_obj_t* widget);

/// Measure one material preset button as it is laid out. Whether the name fits
/// beside the macro mark goes to @p beside (1) or not (0), which the markup
/// follows to put the mark before the name or before the temperature line. The
/// full temperature line shows when it fits what the mark leaves of the button,
/// the short one otherwise. @p has_macro is the preset's has-macro subject;
/// nullptr reads as no macro. Does nothing without @p button or @p beside.
void fit_preset_button(lv_obj_t* button, lv_subject_t* has_macro, lv_subject_t* beside);

} // namespace helix::ui
