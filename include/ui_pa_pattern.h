// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#include <string>
#include <vector>

/// @file ui_pa_pattern.h
/// @brief The pressure advance test's Vs as they lie on the bed, seen from above, and close-ups of
/// a V's tip.
///
///     <pa_pattern name="pa_test_pattern" width="100%" height="0" flex_grow="1" clickable="true">
///       <event_cb trigger="value_changed" callback="on_pa_test_v"/>
///     </pa_pattern>
///     <pa_tip look="low"/>   low: a blob on the tip, good: sharp and full, high: slits running
///     into it
///
/// The owner sets the Vs; the widget draws them and says which one a tap or a drag is on.

namespace helix::ui {

/// Registers <pa_pattern> and <pa_tip>. Call before the XML that uses them.
void register_pa_pattern_widgets();

/// One entry per V: the number printed in front of it, "" for none. @p picked: -1 for none.
void pa_pattern_set(lv_obj_t* pattern, const std::vector<std::string>& numbers, int picked);

/// The V under the latest press; -1 before one.
int pa_pattern_tapped(lv_obj_t* pattern);

} // namespace helix::ui
