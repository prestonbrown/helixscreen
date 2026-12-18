// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

/// Which objects react to a tap: the one decision tap telemetry and key navigation share.
namespace helix::ui {

/// Which callbacks count as reacting to a tap.
enum class TapReaction {
    Any,      ///< a press, release, click or long-press callback (what a finger can reach)
    Activate, ///< a click or long-press callback: an action, not a gesture surface's press
};

/// True for LVGL's input widgets: button, checkbox, switch, slider, arc, text area,
/// dropdown, roller and button matrix.
bool is_input_widget(const lv_obj_t* obj);

/// True when @p obj itself handles a tap, ignoring bubbling: an input widget, a checkable
/// object, or one with a callback @p reaction counts.
bool handles_tap(lv_obj_t* obj, TapReaction reaction = TapReaction::Any);

} // namespace helix::ui
