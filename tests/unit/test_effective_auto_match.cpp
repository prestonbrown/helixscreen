// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_state.h"

// A pre-print-send backend (Snapmaker U1) is held at auto-match while this is false. Flipping it
// makes such a backend follow the persisted auto-color setting.
static_assert(!helix::kPreprintSeedFollowsUserSetting,
              "kPreprintSeedFollowsUserSetting flipped: the pre-print seed now follows the user");
