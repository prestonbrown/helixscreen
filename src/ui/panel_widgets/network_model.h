// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lvgl.h>
#include <memory>

namespace helix {
class WiFiManager;
}

namespace helix::network_model {

/// The connection every network tile shows, `home_network_icon_state`: 0
/// disconnected, 1-4 WiFi strength, 5 Ethernet, 6 WiFi joined without an
/// address yet. One detection, one WiFi state listener and one signal poll
/// however many tiles are placed.

/// Create and publish the subject. Idempotent.
void init_subjects();

/// Watch the connection while at least one tile is attached; every hold is
/// matched by one release(). The first hold reads through @p wifi_manager, or
/// the global one (get_wifi_manager()) when it is null, until the last release.
void hold(std::shared_ptr<WiFiManager> wifi_manager);
void release();

/// A held tile is on screen, or no longer is. Going from none on screen to one
/// detects the connection; the signal poll runs while any is on screen on WiFi.
void activate();
void deactivate();

/// The signal poll timer, null while nothing polls.
lv_timer_t* poll_timer();

} // namespace helix::network_model
