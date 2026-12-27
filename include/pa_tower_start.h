// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What every test print (the pressure advance towers, the First-Layer Coach, the skew ring,
// the test cube) asks before it prints: filament in the toolhead, one confirmation that says
// how it prints and also stands for "the bed is clear", and where and through which macros
// this printer prints it.

#include "async_lifetime_guard.h"
#include "tuning_test_print.h"

#include <functional>
#include <string>

namespace helix::ui {

/// Whether the app knows the tower's head holds no filament. @p tool is the tool the tower
/// mounts, -1 for the machine's only head. False when nothing reports a loaded state: an
/// unknown head never blocks a tower.
[[nodiscard]] bool tower_head_empty(int tool);

/// Refuse a tower on an empty head: tell the user why and offer the Filament panel to load.
/// Returns true when it refused.
bool refuse_empty_toolhead(int tool, LifetimeToken owner);

/// The test prints' one confirmation: whose commands the printer will follow
/// (test_print_source()), then @p bed_message, one short sentence asking for a clear bed.
/// Start marks the bed cleared, as the generic "Is the bed clear?" question would, and then
/// runs @p start. With "Confirm test prints" off it asks only while a print may still be on
/// the bed. Cancel or a dismissal runs @p on_declined. @p owner gates the dialog's callbacks.
void confirm_test_print(const std::string& title, const std::string& bed_message,
                        const helix::tuning::MachineMacros& macros, LifetimeToken owner,
                        std::function<void()> start, std::function<void()> on_declined = {});

/// confirm_test_print() as "Print the test tower?".
void confirm_tower_print(const std::string& bed_message, const helix::tuning::MachineMacros& macros,
                         LifetimeToken owner, std::function<void()> start);

/// Whose commands start and end the print, in one sentence.
[[nodiscard]] std::string test_print_source(const helix::tuning::MachineMacros& macros);

/// Why a test print cannot start on this printer: a macro needs a parameter no test print
/// can fill. Empty when it can.
[[nodiscard]] std::string test_print_start_refusal(const helix::tuning::MachineMacros& macros);

/// Have @p machine print with head @p tool: the tool, and the command that mounts it without a
/// filament change.
void select_test_print_head(helix::tuning::MachineSetup& machine, int tool);

/// Why a test print cannot use @p machine's head: no tool holds its nozzle (none is mounted),
/// so nothing says which head to select or heat, or nothing says how to pick it up yet. Empty
/// when it can.
[[nodiscard]] std::string test_print_head_refusal(const helix::tuning::MachineSetup& machine);

/// Give @p machine what every test print shares: this printer's commands, the area a print
/// may cover, the tool its filament comes from, and its material's flow. Its tool and
/// material must be set first. @p catalog_id is the filament's catalog product, "" for none.
void add_test_print_commands(helix::tuning::MachineSetup& machine, const std::string& catalog_id);

/// The bed area a test print may use, from the printer's axes, plate and kinematics.
/// nullopt when the axes are unknown.
[[nodiscard]] std::optional<helix::tuning::PrintArea> test_print_area();

} // namespace helix::ui
