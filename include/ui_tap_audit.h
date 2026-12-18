// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"
#include "system/tap_telemetry_keys.h"

#include <optional>
#include <string>
#include <string_view>

/// Tap telemetry: taps on greyed-out controls and taps that hit nothing tappable.
/// The display's own pointer feeds it from the read callback; remote and
/// screen-sharing pointers are separate input devices and never reach it.
namespace helix::tap_audit {

/// What a short tap landed on.
enum class TapKind {
    Hit,      ///< something that reacts to a tap
    Disabled, ///< a control in LV_STATE_DISABLED
    Miss,     ///< nothing that reacts to a tap
};

struct TapClass {
    TapKind kind = TapKind::Miss;
    lv_obj_t* target = nullptr;
    /// Distance in dp from the tap to the nearest reachable control, for a miss.
    std::optional<int32_t> nearest_dp;
};

/// True when @p name is one of the static name="..." attributes in ui_xml.
bool is_static_xml_name(std::string_view name);

/// The nearest named ancestor-or-self of @p obj when its name is a static XML
/// name, else "other". A name set at runtime can carry user text, so it never matches.
std::string control_key(lv_obj_t* obj);

/// True when a tap on @p obj reaches a handler: a press, release or click
/// callback on it or on an ancestor the event bubbles to, or an input widget.
bool reacts_to_tap(lv_obj_t* obj);

/// The kMissBuckets entry for @p dp.
const char* distance_bucket(std::optional<int32_t> dp);

/// "<breakpoint>:<scale>": the screen size class and the UI scale setting
/// rounded to 10 percent, or "auto" for nullopt.
std::string layout_key(std::optional<int> ui_scale_percent);

/// Classifies a tap at @p point on @p disp, searching the layers in LVGL's order.
TapClass classify(lv_display_t* disp, lv_point_t point);

/// Feeds one sample of the display's pointer. A short tap (no scroll, no drag)
/// is classified and counted at its release.
void on_pointer_sample(lv_indev_t* indev, bool pressed, lv_point_t point);

} // namespace helix::tap_audit
