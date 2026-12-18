// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Fills the calibration catalog's inputs from the live printer.

#include "calibration_catalog.h"

#include <string>
#include <vector>

struct BedMeshProfile;

namespace helix {
class PrinterState;
}

namespace helix::calibration {

/// Minutes a bed mesh spends probing on the connected printer: its Z probe's type
/// and the grid of @p mesh (the last one it made; null when it has none). The
/// catalog's Bed mesh step and the bed mesh screen both price probing here.
/// Main thread only.
[[nodiscard]] int bed_mesh_probing_minutes(const BedMeshProfile* mesh);

/// The catalog inputs for the connected printer: its capabilities, its Z offset
/// strategy, its probe and its database tiers. Main thread only.
[[nodiscard]] CatalogInputs catalog_inputs_from(const PrinterState& state);

/// One heater of the connected printer, priced for a calibration at @p target_c
/// from the shared thermal model and what the printer runs. Main thread only.
[[nodiscard]] HeaterPricing price_heater(PrinterState& state, const std::string& heater,
                                         int target_c);

/// The heaters the Heaters step calibrates, in its order: the active extruder,
/// then the bed where there is one. Main thread only.
[[nodiscard]] std::vector<HeaterPricing> heater_pricing(PrinterState& state);

/// applicable_steps() for the connected printer, the Heaters step priced by
/// price_heaters_step(). Main thread only.
[[nodiscard]] std::vector<StepInfo> current_printer_steps(PrinterState& state);

} // namespace helix::calibration
