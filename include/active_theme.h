// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "theme_loader.h"

namespace helix {

/// The theme the UI has applied: its name, filename, palettes and the modes it
/// supports. The theme manager writes it whenever it loads or applies a theme;
/// services below the UI (display settings, telemetry) read it. Empty until the
/// first theme loads. Main thread only.
const ThemeData& active_theme();

/// Records `theme` as the applied one. Called by the theme manager only.
void set_active_theme(const ThemeData& theme);

} // namespace helix
