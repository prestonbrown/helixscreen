// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

#include <optional>
#include <string>

/**
 * @file ui_lock_reason.h
 * @brief Says why a control is locked when the user taps it
 *
 * XML locks a control by binding its disabled state to a subject. That subject is
 * also the name of the reason: one table (ui_lock_reason.cpp) turns it into words,
 * so a control bound to a subject the table knows explains itself with no markup
 * of its own. A subject the table does not know stays silent.
 */
namespace helix::ui {

struct LockReason {
    std::string message; ///< Translated
    std::string detail;  ///< Translated: what to do about it, or empty
};

/// Why @p obj is disabled now, from the bindings holding it, or its nearest
/// container's when it has none. The first row of the
/// table that both holds @p obj and is true wins. Main thread only.
[[nodiscard]] std::optional<LockReason> lock_reason(lv_obj_t* obj);

/// Show lock_reason() as a toast when @p pointer taps a disabled control. Call once
/// per device; the hook goes with the device.
void explain_locked_taps(lv_indev_t* pointer);

} // namespace helix::ui
