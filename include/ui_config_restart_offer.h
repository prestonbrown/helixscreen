// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <functional>
#include <string>

namespace helix::ui {

/// What the screen does after the plugin changed printer.cfg: toast the
/// plugin's @p message (a warning when @p restart_required, which means a
/// SAVE_CONFIG before Klipper restarts would overwrite the edit), then offer
/// the Klipper restart behind its own confirmation. The PLR Settings action
/// and the companion sync's repair both end here. Main thread.
///
/// The offer never outlives the moment it is safe: it closes when a job takes
/// the machine (a slicer or Mainsail started a print), and its Restart button
/// refuses while a job holds it.
void announce_config_edit(const std::string& message, bool restart_required,
                          bool offer_restart = true);

/// Replace the restart the offer's button runs (a test seam; an empty function
/// restores Klipper's restart).
void set_config_edit_restart_action(std::function<void()> action);

/// Test-only: close any open offer, then forget the restart action and the
/// lifecycle watch, so one test's offer never stays on screen for the next.
void reset_config_restart_offer_for_test();

} // namespace helix::ui
