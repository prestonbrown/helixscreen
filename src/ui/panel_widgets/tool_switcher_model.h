// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lvgl.h>

namespace helix::tool_switcher_model {

/// What every tool switcher copy and the tool picker show identically: whether
/// a head change is refused now (tool_switcher_change_blocked: a print that
/// refuses it, or spools on the bed) and which action cells the connected
/// backend offers (tool_switcher_park_supported, tool_switcher_feeder_supported).
/// Each is a read of shared state, so whichever copy refreshes writes the same.
///
/// The rail's and the detail block's slot counts are the shared <repeat> counts
/// every copy's tree expands over (tool_switcher_rail_heads,
/// tool_switcher_detail_slots). Both follow from the head count alone; a copy
/// hides the slots its own box has no room for.

/// Create and publish the subjects. Idempotent.
void init_subjects();

void set_change_blocked(bool blocked);
/// Re-read tool_switcher_actions_offered() onto the two support subjects.
void refresh_action_support();

/// Publish the slot counts: @p rail_heads cells, @p detail_slots detail rows.
void set_slots(int rail_heads, int detail_slots);
[[nodiscard]] int rail_heads();

[[nodiscard]] bool park_supported();
[[nodiscard]] bool feeder_supported();

} // namespace helix::tool_switcher_model
