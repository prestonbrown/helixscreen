// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file snapmaker_nozzle_firmware.h
 * @brief What the Snapmaker U1 firmware accepts as a head's fitted nozzle
 *
 * Plain values with no dependencies, so the real client side
 * (snapmaker_nozzle_properties.h) and the mock firmware agree on one list
 * without the mock reaching up into printer code.
 */

#include <array>

namespace helix::snapmaker::nozzle {

/// The diameters the firmware accepts, mm. It compares them exactly.
inline constexpr std::array<double, 4> kDiameters = {0.2, 0.4, 0.6, 0.8};
/// The two flow types the firmware accepts.
inline constexpr const char* kStandard = "standard";
inline constexpr const char* kHighFlow = "high_flow";
/// The one diameter the firmware has High Flow parameters for, mm.
inline constexpr double kHighFlowDiameter = 0.4;

} // namespace helix::snapmaker::nozzle
