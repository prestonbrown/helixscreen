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
        REQUIRE(getrlimit(RLIMIT_NOFILE, &held_.saved) == 0);
        const rlim_t needed = static_cast<rlim_t>(floor) + 64;
        if (held_.saved.rlim_cur < needed) {
            REQUIRE(held_.saved.rlim_max >= needed);
            rlimit raised = held_.saved;
            raised.rlim_cur = needed;
            REQUIRE(setrlimit(RLIMIT_NOFILE, &raised) == 0);
            held_.restore = true;
        }
        int fd = -1;
        do {
            fd = dup(STDERR_FILENO);
            if (fd >= 0) {
                held_.fds.push_back(fd);
            }
        } while (fd >= 0 && fd < floor - 1);
        REQUIRE(fd >= floor - 1);
    }
    FdFloor(const FdFloor&) = delete;
    FdFloor& operator=(const FdFloor&) = delete;

  private:
    /// A member, so a REQUIRE that throws out of the constructor still closes the
    /// descriptors and restores the limit.
    struct Held {
        rlimit saved{};
        bool restore = false;
        std::vector<int> fds;
        ~Held() {
            for (int fd : fds) {
                close(fd);
            }
            if (restore) {
                setrlimit(RLIMIT_NOFILE, &saved);
            }
        }
    };
    Held held_;
};

} // namespace helix::test
