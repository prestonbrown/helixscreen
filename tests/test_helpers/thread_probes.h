// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if defined(__linux__)

#include <chrono>
#include <dirent.h>
#include <fstream>
#include <sched.h>
#include <set>
#include <string>
#include <thread>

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

/// threads_named(@p prefix) once it reads @p expected, or what it reads at
/// @p timeout_ms. pthread_join() returns when the kernel clears the thread's
/// id, a step before it drops the task from /proc/self/task, so a thread just
/// joined can still be listed for a moment on a loaded host.
inline int threads_named_settled(const std::string& prefix, int expected, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    int n = threads_named(prefix);
    while (n != expected && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        n = threads_named(prefix);
    }
    return n;
}

} // namespace helix::test

#endif // __linux__
