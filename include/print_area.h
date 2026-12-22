// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "tuning_test_print.h"

namespace helix {
class PrinterState;

namespace tuning {

/// Where on @p state's printer a generated test print may go; nullopt until the printer
/// reports its axes.
[[nodiscard]] std::optional<PrintArea> print_area_of(const PrinterState& state);

} // namespace tuning
} // namespace helix
