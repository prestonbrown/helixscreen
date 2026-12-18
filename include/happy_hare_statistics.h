// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_statistics.h"
#include "happy_hare_status_parse.h"
#include "json_fwd.h"

#include <vector>

namespace helix::happy_hare {

/// Happy Hare's lifetime statistics from Klipper's `save_variables.variables`, where
/// it persists them on 4.2 and 4.3 alike (it publishes none in printer.mmu):
/// `mmu_statistics_swaps`, `mmu_statistics_counters`, and one
/// `mmu_<unit>_statistics_gate_<local gate>` per gate (unnamespaced on a unit
/// with no name). @p units places each unit's gates in global order.
[[nodiscard]] AmsStatistics read_statistics(const nlohmann::json& variables,
                                            const std::vector<MachineUnit>& units);

/// The MMU_STATS command that resets counter @p id; empty for an id it cannot
/// carry (Happy Hare reads COUNTER= as one bare word).
[[nodiscard]] std::string counter_reset_gcode(const std::string& id);

} // namespace helix::happy_hare
