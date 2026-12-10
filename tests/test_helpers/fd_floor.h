// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <sys/resource.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace helix::test {

/// Holds descriptors until the next one the process opens is numbered at least @p floor,
/// raising the soft descriptor limit for the scope when it is lower. Fails, never skips,
/// when the hard limit cannot reach @p floor.
class FdFloor {
  public:
    explicit FdFloor(int floor) {
        REQUIRE(getrlimit(RLIMIT_NOFILE, &saved_) == 0);
        const rlim_t needed = static_cast<rlim_t>(floor) + 64;
        if (saved_.rlim_cur < needed) {
            REQUIRE(saved_.rlim_max >= needed);
            rlimit raised = saved_;
            raised.rlim_cur = needed;
            REQUIRE(setrlimit(RLIMIT_NOFILE, &raised) == 0);
            restore_ = true;
        }
        int fd = -1;
        do {
            fd = dup(STDERR_FILENO);
            if (fd >= 0) {
                held_.push_back(fd);
            }
        } while (fd >= 0 && fd < floor - 1);
        REQUIRE(fd >= floor - 1);
    }
    ~FdFloor() {
        for (int fd : held_) {
            close(fd);
        }
        if (restore_) {
            setrlimit(RLIMIT_NOFILE, &saved_);
        }
    }
    FdFloor(const FdFloor&) = delete;
    FdFloor& operator=(const FdFloor&) = delete;

  private:
    rlimit saved_{};
    bool restore_ = false;
    std::vector<int> held_;
};

} // namespace helix::test
