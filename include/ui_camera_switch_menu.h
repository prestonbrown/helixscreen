// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include <functional>
#include <string>

namespace helix::ui {

/// A tap on a view's camera switch button, @p shown being the webcam the view
/// shows: @p pick gets the other camera of two at once, or the one chosen from a
/// list of three or more raised at @p button (webcam::next_camera).
void switch_camera(const std::string& shown, lv_obj_t* button,
                   std::function<void(const std::string& camera)> pick);

/// Take down the list, for a view that goes away under it.
void hide_camera_switch_menu();

} // namespace helix::ui

#endif // HELIX_HAS_CAMERA
