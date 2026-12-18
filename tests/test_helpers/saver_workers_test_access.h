// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_workers.h"

#include <cstddef>
#include <cstdint>

namespace helix::ui {

class SaverWorkersTestAccess {
  public:
    static void set_first_failing_lane(size_t lane) {
        SaverWorkers::s_first_failing_lane = lane;
    }
};

} // namespace helix::ui

namespace helix::test {

/// For its lifetime, every SaverWorkers fails to start lanes from `first` on.
class SaverWorkersFailingThreads {
  public:
    explicit SaverWorkersFailingThreads(size_t first) {
        helix::ui::SaverWorkersTestAccess::set_first_failing_lane(first);
    }
    ~SaverWorkersFailingThreads() {
        helix::ui::SaverWorkersTestAccess::set_first_failing_lane(SIZE_MAX);
    }
    SaverWorkersFailingThreads(const SaverWorkersFailingThreads&) = delete;
    SaverWorkersFailingThreads& operator=(const SaverWorkersFailingThreads&) = delete;
};

} // namespace helix::test

#endif // HELIX_ENABLE_SCREENSAVER
