// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How much filament a test print extrudes for the line it draws (a slicer's "flow ratio"),
// and the one rule that decides it: the user's value for the material on this printer, the
// picked catalog product's, its type's, its family's, then kDefault. add_test_print_commands()
// puts it in every test print's MachineSetup. docs/devel/PRINTER_MANAGER.md
// "Test Print Commands".

#include <string>

namespace helix::flow_ratio {

/// For a material nothing states a flow for: what most of OrcaSlicer's profiles use.
inline constexpr double kDefault = 0.98;

/// What a user may set. A foaming filament (PLA-AERO) prints near 0.5.
inline constexpr double kMin = 0.40;
inline constexpr double kMax = 1.30;
inline constexpr double kStep = 0.01;

/// The flow for @p material without the user's own value. @p catalog_id is the picked
/// catalog product, "" for none.
[[nodiscard]] double default_for(const std::string& material, const std::string& catalog_id);

/// The flow a test print of @p material uses on the current printer.
[[nodiscard]] double ratio_for(const std::string& material, const std::string& catalog_id);

/// Moves the user's flow for @p material by @p steps of kStep and saves it. Back on the
/// default, the material follows the default again.
void step(const std::string& material, const std::string& catalog_id, int steps);

/// "0.98".
[[nodiscard]] std::string ratio_text(double ratio);

} // namespace helix::flow_ratio
