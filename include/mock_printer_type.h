// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The mock persona selector alone, without the persona tables in
// mock_persona.h, so a header that only names a persona stays independent of
// the tables' contents.

namespace helix::mock {

enum class PrinterType {
    VORON_24,                 // Voron 2.4 (CoreXY, chamber heating)
    VORON_TRIDENT,            // Voron Trident (3Z, CoreXY)
    CREALITY_K1,              // Creality K1/K1C (bed slinger style)
    CREALITY_K1_MAX,          // Creality K1 Max (the #1282 CFS capture machine)
    FLASHFORGE_AD5M,          // FlashForge Adventurer 5M (enclosed)
    FLASHFORGE_CREATOR5,      // FlashForge Creator 5 Pro (4-head tool changer)
    FLASHFORGE_CREATOR5_ZMOD, // FlashForge Creator 5 Pro on Z-Mod (no klipper-toolchanger)
    GENERIC_COREXY,           // Generic CoreXY printer
    GENERIC_BEDSLINGER,       // Generic i3-style printer
    MULTI_EXTRUDER,           // Multi-extruder test case (2 extruders)
    DELTA,                    // Generic linear delta (every axis homes together)
    ELEGOO_CC1,               // Elegoo Centauri Carbon on COSMOS (load-cell probe)
    FLASHFORGE_AD5X,          // FlashForge Adventurer 5X (native Z-Mod IFS, mock hardware)
    CREALITY_K2_PLUS,         // Creality K2 Plus (CFS box, chamber heater)
    SNAPMAKER_U1,             // Snapmaker U1 (4 independent extruders, SnapSwap mock hardware)
    FLASHFORGE_CREATOR5_AFC,  // FlashForge Creator 5 Pro on Reforge with AFC over its changer
    ELEGOO_CC2,               // Elegoo Centauri Carbon 2 Combo on COSMOS (CANVAS through AFC)
    SOVOL_M1D,                // Sovol M1D Essential: a fixed head and six docked nozzles
    SOVOL_M1D_ADVANCED,       // Sovol M1D Advanced: enclosed, chamber heater
};

} // namespace helix::mock
