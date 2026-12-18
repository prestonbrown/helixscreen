// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

namespace helix::ui {

/**
 * @brief Show a heater row's name only where it fits beside the icon and the reading.
 *
 * The reading always shows whole; where name and reading cannot share the line
 * (a long Off word, a narrow card), the name goes and the heater's icon alone
 * says which heater it is, as on the tiny breakpoint. One measured rule for
 * every heater row, run on each size change of the line, the name or the reading.
 *
 * @param widget Any widget inside the row (the event target).
 */
void fit_heater_row(lv_obj_t* widget);

} // namespace helix::ui
