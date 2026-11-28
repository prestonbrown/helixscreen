// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix::esp {

/// Builds the firmware's DisplayManager over the board's display, its first pointer
/// and the backlight setter main/ handed down, and publishes it as
/// DisplayManager::instance(). UI thread, once, after the display and touch exist and
/// Config is loaded, before any settings subject reads the backlight capability.
void start_display_manager();

/// One dim/sleep/wake check, from the render loop outside any batch. Does nothing on a
/// panel without touch input, which must stay lit.
void tick_display_sleep();

} // namespace helix::esp
