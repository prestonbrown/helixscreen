// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

class DisplayManager; // NAMESPACE_OK: declared in the global namespace

namespace helix {

/// Makes the chamber light follow the display's sleep when Settings > Display asks for it
/// (#2255). Once per process, after the display exists.
void wire_chamber_light_sleep(DisplayManager& display);

} // namespace helix
