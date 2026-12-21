// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace helix::ui {

/// What the screen does after the plugin changed printer.cfg: toast the
/// plugin's @p message (a warning when @p restart_required, which means a
/// SAVE_CONFIG before Klipper restarts would overwrite the edit), then offer
/// the Klipper restart behind its own confirmation. The PLR Settings action
/// and the companion sync's repair both end here. Main thread.
void announce_config_edit(const std::string& message, bool restart_required,
                          bool offer_restart = true);

} // namespace helix::ui
