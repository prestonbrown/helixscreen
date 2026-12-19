// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix::settings {

/// The bounds a material's fields accept, in degrees C: properties of the fields
/// themselves. The printer's live ceiling is a send-time bound (MoonrakerAPI::set_temperature
/// refuses past it), so a material may hold values the current printer cannot reach.
inline constexpr int kMaterialNozzleMinC = 100;
inline constexpr int kMaterialNozzleMaxC = 500;
inline constexpr int kMaterialBedMaxC = 200;
inline constexpr int kMaterialChamberMaxC = 120;

/// Whether @p celsius is a chamber temperature a material may hold (0 = no chamber heat).
[[nodiscard]] constexpr bool chamber_temp_in_range(int celsius) {
    return celsius >= 0 && celsius <= kMaterialChamberMaxC;
}

} // namespace helix::settings
