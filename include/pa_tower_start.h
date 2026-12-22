// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What the by-eye tuners (both pressure advance tuners, the First-Layer Coach) ask before
// they print a test: filament in the toolhead, one confirmation that also stands for "the bed
// is clear", and where and through which macros this printer prints it.

#include "async_lifetime_guard.h"
#include "tuning_test_print.h"

#include <functional>
#include <string>

namespace helix {
class PrinterState;
}

namespace helix::ui {

/// Whether the app knows the tower's head holds no filament. @p tool is the tool the tower
/// mounts, -1 for the machine's only head. False when nothing reports a loaded state: an
/// unknown head never blocks a tower.
[[nodiscard]] bool tower_head_empty(int tool);

/// Refuse a tower on an empty head: tell the user why and offer the Filament panel to load.
/// Returns true when it refused.
bool refuse_empty_toolhead(int tool, LifetimeToken owner);

/// "Print the test tower?" with @p message. Start marks the bed cleared, as the generic
/// "Is the bed clear?" question would, and then runs @p start. @p owner gates the dialog's
/// callbacks.
void confirm_tower_print(const std::string& message, LifetimeToken owner,
                         std::function<void()> start);

/// The printer's own start and end macros, from the discovered macro set.
[[nodiscard]] helix::tuning::MachineMacros test_print_macros();

/// The bed area a test print may use, from the printer's axes, plate and kinematics.
/// nullopt when the axes are unknown.
[[nodiscard]] std::optional<helix::tuning::PrintArea> test_print_area();
/// The same for @p state.
[[nodiscard]] std::optional<helix::tuning::PrintArea>
test_print_area(const helix::PrinterState& state);

} // namespace helix::ui
