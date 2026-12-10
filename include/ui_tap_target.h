// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

/// Which objects react to a tap: the one decision tap telemetry and key navigation share.
namespace helix::ui {

/// True when @p obj itself handles a tap, ignoring bubbling: an input widget, a checkable
/// object, or one with a press, release, click or long-press callback.
bool handles_tap(lv_obj_t* obj);

} // namespace helix::ui
