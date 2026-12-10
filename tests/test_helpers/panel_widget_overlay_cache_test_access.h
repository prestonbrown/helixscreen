// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "src/ui/panel_widgets/gcode_console_widget.h"

namespace helix {

// Friend access to GCodeConsoleWidget's tail state. Follows the
// tests/test_helpers/ TestAccess pattern ([L088]).
class GCodeConsoleWidgetTestAccess {
  public:
    /// Whether this copy holds gcode_console_model for its tail.
    static bool listening(const GCodeConsoleWidget& w) {
        return w.hold_id_ != 0;
    }
};

} // namespace helix
