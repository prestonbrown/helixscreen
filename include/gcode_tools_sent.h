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
    /// Manual filament swaps: the larger of the pause lines (M600, M601,
    /// PAUSE, M0) and the slicer's `; MANUAL_TOOL_CHANGE T<n>` markers.
    int manual_swaps = 0;
    /// A tool is selected through a macro (SELECT_TOOL, KTC_T<n>,
    /// ACTIVATE_EXTRUDER, MMU_CHANGE_TOOL): `tools` cannot say what is sent.
    bool tool_select_macros = false;

    bool operator==(const ToolsSent& o) const {
        return tools == o.tools && manual_swaps == o.manual_swaps &&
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
    int pause_lines_ = 0;
    int markers_ = 0;
};

/// ToolsSent of @p content, a whole file in memory.
[[nodiscard]] ToolsSent scan_tools_sent_from_content(const std::string& content);

/// ToolsSent of the file at @p filepath, read line by line. @p opened, when
/// non-null, says whether the file could be read at all.
[[nodiscard]] ToolsSent scan_tools_sent_from_file(const std::string& filepath, bool* opened);

} // namespace gcode
} // namespace helix
