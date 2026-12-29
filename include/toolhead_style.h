// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string_view>

namespace helix {

/** @brief Toolhead rendering style (Auto=detect from printer type, or force) */
enum class ToolheadStyle : int8_t {
    AUTO = 0,
    DEFAULT = 1,
    A4T = 2,
    ANTHEAD = 3,
    JABBERWOCKY = 4,
    STEALTHBURNER = 5,
    CREALITY_K1 = 6,
    CREALITY_K2 = 7,
    DRAGONBURNER = 8,
    MINI_STEALTHBURNER = 9,
    BAMBU = 10,
    ENDER3 = 11,
    XOL = 12,
    SNAPMAKER_U1 = 13,
    FLASHFORGE_AD5 = 14,
    FLASHFORGE_CREATOR5 = 15,
    ELEGOO_CENTAURI = 16,
    ARTILLERY_M1 = 17,
    QIDI = 18,
    SOVOL_SV08 = 19,
    MEDUSAHC = 20,
    SOVOL_ZERO = 21,
    ANYCUBIC_KOBRA_S1 = 22,
    EVA = 23,
    QIDI_X3 = 24,
    CREALITY_CR10 = 25,
    EVA3 = 26,
    RATRIG_VCORE4 = 27,
    PRUSA_MK4 = 28,
    ELEGOO_NEPTUNE4 = 29,
    SOVOL_SV06 = 30,
    SOVOL_SV07 = 31,
    SOVOL_M1D = 32
};

/// The highest ToolheadStyle value, the upper bound of the stored setting. The settings
/// dropdown lists every style in enum order, so a style's value is its dropdown index.
inline constexpr int kLastToolheadStyle = static_cast<int>(ToolheadStyle::SOVOL_M1D);

/// Maps a printer-database toolhead_style string to its style; AUTO means "no opinion".
inline ToolheadStyle toolhead_style_from_name(std::string_view name) {
    struct Entry {
        std::string_view name;
        ToolheadStyle style;
    };
    static constexpr Entry kNames[] = {
        {"stealthburner", ToolheadStyle::STEALTHBURNER},
        {"mini_stealthburner", ToolheadStyle::MINI_STEALTHBURNER},
        {"dragonburner", ToolheadStyle::DRAGONBURNER},
        {"a4t", ToolheadStyle::A4T},
        {"jabberwocky", ToolheadStyle::JABBERWOCKY},
        {"bambu", ToolheadStyle::BAMBU},
        {"xol", ToolheadStyle::XOL},
        {"creality_k1", ToolheadStyle::CREALITY_K1},
        {"creality_k2", ToolheadStyle::CREALITY_K2},
        {"anthead", ToolheadStyle::ANTHEAD},
        {"snapmaker_u1", ToolheadStyle::SNAPMAKER_U1},
        {"flashforge_ad5", ToolheadStyle::FLASHFORGE_AD5},
        {"flashforge_creator5", ToolheadStyle::FLASHFORGE_CREATOR5},
        {"elegoo_centauri", ToolheadStyle::ELEGOO_CENTAURI},
        {"artillery_m1", ToolheadStyle::ARTILLERY_M1},
        {"qidi", ToolheadStyle::QIDI},
        {"sovol_sv08", ToolheadStyle::SOVOL_SV08},
        {"medusahc", ToolheadStyle::MEDUSAHC},
        {"sovol_zero", ToolheadStyle::SOVOL_ZERO},
        {"anycubic_kobra_s1", ToolheadStyle::ANYCUBIC_KOBRA_S1},
        {"eva", ToolheadStyle::EVA},
        {"qidi_x3", ToolheadStyle::QIDI_X3},
        {"creality_cr10", ToolheadStyle::CREALITY_CR10},
        {"eva3", ToolheadStyle::EVA3},
        {"ratrig_vcore4", ToolheadStyle::RATRIG_VCORE4},
        {"prusa_mk4", ToolheadStyle::PRUSA_MK4},
        {"elegoo_neptune4", ToolheadStyle::ELEGOO_NEPTUNE4},
        {"sovol_sv06", ToolheadStyle::SOVOL_SV06},
        {"sovol_sv07", ToolheadStyle::SOVOL_SV07},
        {"sovol_m1d", ToolheadStyle::SOVOL_M1D},
        {"ender3", ToolheadStyle::ENDER3},
        {"default", ToolheadStyle::DEFAULT},
    };
    for (const Entry& entry : kNames) {
        if (entry.name == name)
            return entry.style;
    }
    return ToolheadStyle::AUTO;
}

} // namespace helix
