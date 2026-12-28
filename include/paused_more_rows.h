// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "config.h"
#include "quick_action_buttons.h"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

namespace helix {

/// Printer-relative (Config::df()) keys of the two macros the user picks for the
/// print screen's More menu while paused. Empty or absent shows nothing.
inline constexpr std::array<const char*, 2> kPausedMacroKeys = {"macros/paused_menu_1",
                                                                "macros/paused_menu_2"};

inline std::string read_paused_macro(size_t i) {
    Config* config = Config::get_instance();
    return config->get<std::string>(config->df() + kPausedMacroKeys[i], "");
}

/// The rows the More menu adds to a paused print.
struct PausedMoreRows {
    std::array<bool, 3> filament{};    ///< Load, Unload, Purge
    std::array<std::string, 2> macros; ///< The picked macro each row runs; empty hides it

    [[nodiscard]] int count() const {
        return static_cast<int>(std::count(filament.begin(), filament.end(), true) +
                                std::count_if(macros.begin(), macros.end(),
                                              [](const std::string& m) { return !m.empty(); }));
    }
};

/// Nothing unless @p paused. A filament system loads by lane or tool, so
/// @p filament_backend drops the three filament rows. A picked macro shows only
/// while @p printer_macros lists it.
inline PausedMoreRows decide_paused_more_rows(bool paused, bool filament_backend,
                                              const std::array<MacroButtonState, 3>& slots,
                                              const std::array<std::string, 2>& picked,
                                              const std::vector<std::string>& printer_macros) {
    PausedMoreRows rows;
    if (!paused) {
        return rows;
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        rows.filament[i] = !filament_backend && slots[i] == MacroButtonState::Ready;
    }
    for (size_t i = 0; i < picked.size(); ++i) {
        if (std::find(printer_macros.begin(), printer_macros.end(), picked[i]) !=
            printer_macros.end()) {
            rows.macros[i] = picked[i];
        }
    }
    return rows;
}

} // namespace helix
