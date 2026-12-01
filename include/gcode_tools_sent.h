// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <set>
#include <string>

namespace helix {
namespace gcode {

/// What a whole-file read of the lines a file sends says about its tools.
/// The fit check trusts `tools` over the filaments a file uses only when it
/// accounts for them: see fit_check.cpp#tools_judged and its Python twin in
/// moonraker-plugin/helix_fitcheck.py.
struct ToolsSent {
    std::set<int> tools; ///< the T<n> numbers sent
    /// The tools OrcaSlicer's manual filament change markers name
    /// (`; MANUAL_TOOL_CHANGE T<n>`, GCodeWriter::toolchange_prefix()): the
    /// slicer's own word that a person swaps to that filament. A pause line
    /// never counts, since any pause can sit beside a tool change macro.
    std::set<int> manual_change_tools;
    /// A tool is selected through a known macro (SELECT_TOOL, KTC_T<n>,
    /// ACTIVATE_EXTRUDER, MMU_CHANGE_TOOL): `tools` cannot say what is sent.
    bool tool_select_macros = false;

    bool operator==(const ToolsSent& o) const {
        return tools == o.tools && manual_change_tools == o.manual_change_tools &&
               tool_select_macros == o.tool_select_macros;
    }
};

/// Accumulates ToolsSent over a file's lines, in order.
class ToolsSentScanner {
  public:
    void line(const std::string& raw);
    [[nodiscard]] ToolsSent result() const;

  private:
    ToolsSent sent_;
};

/// ToolsSent of @p content, a whole file in memory.
[[nodiscard]] ToolsSent scan_tools_sent_from_content(const std::string& content);

/// ToolsSent of the file at @p filepath, read line by line. @p opened, when
/// non-null, says whether the file could be read at all.
[[nodiscard]] ToolsSent scan_tools_sent_from_file(const std::string& filepath, bool* opened);

} // namespace gcode
} // namespace helix
