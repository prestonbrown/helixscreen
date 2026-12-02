// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if defined(__linux__)

#include <dirent.h>
#include <fstream>
#include <sched.h>
#include <set>
#include <string>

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

/// Threads of this process whose name starts with `prefix`.
inline int threads_named(const std::string& prefix) {
    int n = 0;
    if (DIR* dir = opendir("/proc/self/task")) {
        while (const dirent* entry = readdir(dir)) {
            if (entry->d_name[0] == '.') {
                continue;
            }
            std::ifstream comm(std::string("/proc/self/task/") + entry->d_name + "/comm");
            std::string name;
            if (std::getline(comm, name) && name.rfind(prefix, 0) == 0) {
                n++;
            }
        }
        closedir(dir);
    }
    return n;
}

} // namespace helix::test

#endif // __linux__
