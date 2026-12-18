// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The app-level steps run on a discovery result: subsystem init, the
// post-preset settings reload and the remembered hostname.

#pragma once

#include <string>

namespace helix {

class IMoonrakerAPI;
class IMoonrakerClient;
class PrinterDiscovery;

/**
 * @brief Initialize subsystems from hardware discovery
 *
 * Initializes AMS backend, filament sensor manager, and standard macros
 * based on discovered hardware.
 *
 * @param hardware Hardware discovery results
 * @param api IMoonrakerAPI instance
 * @param client MoonrakerClient instance
 */
void init_subsystems_from_hardware(const PrinterDiscovery& hardware, IMoonrakerAPI* api,
                                   IMoonrakerClient* client);

/// Re-reads the settings a preset can change after startup already loaded them: the
/// filament, probe and width sensor config (a preset assigns sensor roles after discovery)
/// and the audio settings (a preset can ship sound off). Every path that applies a preset
/// calls this, or those keep their pre-preset values until the next restart.
/// UI thread only.
void reload_settings_after_preset();

/// Saves Klipper's hostname for the active printer, writing only when it changed. The
/// connection-failed prompt re-finds the printer over mDNS by it (#1217).
void remember_printer_hostname(const std::string& hostname);

} // namespace helix
