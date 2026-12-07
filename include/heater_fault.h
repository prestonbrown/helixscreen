// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix {

/// Generic heater fault classification, shared by chamber heaters and dryers. Vendor
/// codes map to one of these at the backend border; the raw vendor string goes to the
/// log and never reaches the UI. Each surface maps a kind to its own words.
enum class HeaterFault { None, Overtemp, SensorFault, CommsLoss, Other };

namespace chamber {
using FaultReason = HeaterFault;
} // namespace chamber

} // namespace helix
