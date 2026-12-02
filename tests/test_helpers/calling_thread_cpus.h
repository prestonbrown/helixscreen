// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if defined(__linux__)

#include <sched.h>
#include <set>

namespace helix::test {

/// The cores the calling thread may run on; empty when the mask cannot be read.
inline std::set<int> calling_thread_cpus() {
    cpu_set_t set;
    CPU_ZERO(&set);
    std::set<int> cpus;
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        for (int c = 0; c < CPU_SETSIZE; c++) {
            if (CPU_ISSET(c, &set)) {
                cpus.insert(c);
            }
        }
    }
    return cpus;
}

} // namespace helix::test

#endif // __linux__
