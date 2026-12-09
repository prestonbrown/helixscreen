// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_eyes.h"

#include <spdlog/spdlog.h>

void helix::ui::EyesScreensaver::on_frame(uint32_t dt_ms, std::vector<DirtyRect>& dirty) {
    const uint32_t swaps = sim_.swaps();
    step_sim(dt_ms, dirty);
    if (sim_.swaps() != swaps) {
        spdlog::debug("[Screensaver] Eyes style: {}", kEyesStyles[sim_.style()].name);
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
