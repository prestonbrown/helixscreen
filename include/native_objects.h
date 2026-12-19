// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Which Klipper objects this screen serves itself. A plugin written for one of them asks
// (helix.printer.native, a widget's hidden_when_native) and stands down when it is.

#include <string_view>

namespace helix::native_objects {

/// Whether this screen does the job of Klipper object @p object natively for the printer
/// it is connected to now: a dryer it drives, a spool tag reader it prompts for.
[[nodiscard]] bool handled_natively(std::string_view object);

} // namespace helix::native_objects
