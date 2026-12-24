// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "lvgl/lvgl.h"

#include <string>
#include <utility>
#include <vector>

namespace helix::ui {

/// Build one settings row for @p action from the setting_*_row @p component: its label,
/// icon and help line, named after the action's id. A disabled action shows its
/// disable_reason where the help line goes.
///
/// @p disabled_subject greys the control and its label while it reads 1; "" leaves the row
/// enabled. Naming one also greys the row's root for good, so a caller whose subject
/// changes binds the root's state to it.
/// @p attrs are the attributes only this component takes (its callback, its range).
/// nullptr when the row could not be created.
lv_obj_t* create_device_action_row(lv_obj_t* parent, const char* component,
                                   const helix::printer::DeviceAction& action,
                                   const std::string& disabled_subject,
                                   std::vector<std::pair<std::string, std::string>> attrs);

} // namespace helix::ui
