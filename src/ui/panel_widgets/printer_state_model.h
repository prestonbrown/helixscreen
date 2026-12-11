// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "machine_status.h"

#include <lvgl.h>

namespace helix::printer_state_model {

/// Registers `printer_machine_status` (a MachineStatus int) and watches the three sources
/// classify_machine_status() reads: the Moonraker link, Klipper and the print lifecycle. One
/// writer however many Printer State tiles are placed. Called from the widget's subject hook;
/// calling it again re-attaches to sources that came up since.
void init_subjects();

/// Re-reads the sources and publishes the classification.
void refresh();

/// The last classification published.
MachineStatus status();

lv_subject_t* status_subject();

/// Death signal for status_subject().
SubjectLifetime lifetime();

} // namespace helix::printer_state_model
