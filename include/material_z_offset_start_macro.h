// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Where the print start macro calls HELIX_MATERIAL_OFFSET, worked out from the printer's own
// config files, so the Z Offset by Material page can add the line itself, tell the user to
// put one line in the slicer, or say why it can do neither.
//
// A line goes in only where it is certain: at the top level of the start macro, after the
// last homing, leveling or probing and ahead of a mesh the macro measures, with nothing after
// it that homes, probes, touches the bed, changes tools or restores a saved state. A macro
// that sets a Z offset of its own is left alone. Unsure means no edit. No LVGL, no network.

#include "macro_edit.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::material_zoffset::start_macro {

/// Ends the line written, so a later read finds it again. Klipper cuts the comment off.
inline constexpr const char* kLineMark = "  # HelixScreen Z offset by material";

enum class Kind {
    Calls,   ///< the start macro already reaches the helper: nothing to do
    Add,     ///< a file the user owns: the line can be added from the screen
    Managed, ///< the firmware keeps the macro's file and puts it back: the slicer calls the helper
    ByHand,  ///< neither; @c why says so
};

enum class Why {
    None,
    NoConfig,      ///< printer.cfg could not be read
    NoMacro,       ///< the printer has no start macro
    OutsideConfig, ///< loaded, but defined outside the config folder
    ReadOnly,      ///< Moonraker or the supervising firmware will not write the file
    StagedValues,  ///< SAVE_CONFIG values wait, and the restart would drop them
    NoSafePlace,   ///< no spot in the macro is certain
    OwnZOffset,    ///< the macro sets a Z offset of its own, which the helper would replace
};

struct Plan {
    Kind kind = Kind::ByHand;
    Why why = Why::None;
    std::string macro; ///< the start macro, uppercased; empty for none
    std::string file;  ///< the file its definition is in
    /// Add only: the whole-file change and the line as the preview shows it.
    std::vector<system::FileRewrite> files;
    std::optional<macro_edit::MacroEdit> edit;
};

/// What to do about the start macro of @p config so that it runs @p helper. @p line is the
/// full line to add, mark excluded.
[[nodiscard]] Plan plan(const macro_edit::PrinterConfig& config, const std::string& helper,
                        const std::string& line);

} // namespace helix::material_zoffset::start_macro
