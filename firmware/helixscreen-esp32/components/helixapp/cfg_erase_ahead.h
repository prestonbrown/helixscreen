// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

class DisplayManager;

namespace helix::esp {

/// While the display sleeps, compacts the settings partition's metadata and erases its
/// free blocks, one per tick, so the next settings saves need no flash erase while the
/// screen shows (prestonbrown/helixscreen#1866). UI thread, once, after the display
/// manager exists.
void start_cfg_erase_ahead(DisplayManager& display);

} // namespace helix::esp
