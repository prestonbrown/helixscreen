// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_aqua_sim.h"

namespace helix::ui {

class AquaSimTestAccess {
  public:
    /// Moves an AquaSim's clocks, for runs far longer than a test can step through.
    static void skip_to(AquaSim& sim, double t_sim) {
        sim.t_sim_ = t_sim;
        sim.water_.t_ = t_sim;
        sim.water_.next_impulse_ = t_sim + 0.6;
        sim.water_.impulses_.clear();
    }
    /// Picks the water's shading path: every column, or only the wanted ones, whichever the
    /// target builds by default.
    static void set_shade_every_column(AquaSim& sim, bool every) {
        sim.shade_every_column_ = every;
    }
};

} // namespace helix::ui

#endif // HELIX_ENABLE_SCREENSAVER
