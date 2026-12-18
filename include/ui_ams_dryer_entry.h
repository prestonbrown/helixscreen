// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_dryer_entry.h
 * @brief The filament panel's entry to dryers that stand beside the filament system.
 *
 * A filament system that reports no environment zone has no box of its own to open, so
 * a standalone dryer would be reachable from the Dryer home widget only. While the
 * standalone-dryer registry holds a dryer and the filament system has no zone, the
 * panel shows a small "Dryers" pill that opens the dryer: its box screen when there is
 * one device, the box list when there are several.
 *
 * @threading Main thread only
 */

#pragma once

namespace helix::ui {

/// Whether the entry shows: a standalone dryer exists and the filament system offers no
/// box entry of its own (one it did would already lead to the list).
[[nodiscard]] bool ams_dryer_entry_wanted(bool has_standalone_dryers,
                                          bool filament_system_has_zones);

/// Registers the entry's click callback. Before the XML that names it is parsed.
void ams_dryer_entry_register_callbacks();

/// Creates the entry's subjects and starts watching the registry, the filament system's
/// slots and its dryers; recomputes the entry from the current state. Safe to call again.
void ams_dryer_entry_init_subjects();

/// Recomputes whether the entry shows.
void ams_dryer_entry_refresh();

/// What a tap on the entry opens.
void ams_dryer_entry_open();

} // namespace helix::ui
