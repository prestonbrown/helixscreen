// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <lvgl.h>
#include <string>

namespace helix::ui {

/// Shows the first-run "Set Up WiFi" hint while the setup access point is up: a code that
/// joins a phone to @p ap_ssid, or, once @p phone_joined, one that opens the setup page at
/// @p portal_ip. @p on_settings runs when the user picks on-screen setup instead. Returns the
/// dialog, or nullptr when it could not be built.
lv_obj_t* show_wifi_setup_hint(const std::string& ap_ssid, const std::string& portal_ip,
                               bool phone_joined, std::function<void()> on_settings);

} // namespace helix::ui
