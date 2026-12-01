// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The process environment as one value a test case can be compared against.
// The isolation listener (tests/unit/test_isolation_listener.cpp) keeps a
// snapshot from before each case, names what the case left changed, and puts
// it back.

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

extern char** environ; // the libc environment, read whole

namespace helix::test {

/// Every variable of the process as "NAME=VALUE", sorted.
inline std::vector<std::string> env_snapshot() {
    std::vector<std::string> out;
    if (environ != nullptr) {
        for (char** entry = environ; *entry != nullptr; ++entry) {
            out.emplace_back(*entry);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

/// The name of the variable in a "NAME=VALUE" entry.
inline std::string env_name(const std::string& entry) {
    return entry.substr(0, entry.find('='));
}

/// True when two entries name the same variable, whatever their values.
inline bool same_env_name(const std::string& a, const std::string& b) {
    return env_name(a) == env_name(b);
}

// Walks two sorted snapshots together, calling @p visit for each pair of
// entries that name the same variable (both set), for each entry only the
// first snapshot has (the second null) and for each only the second has (the
// first null). Entries of one variable sit side by side in a sorted
// snapshot, and two different names keep one order in both.
template <typename Visit>
void walk_env(const std::vector<std::string>& before, const std::vector<std::string>& now,
              Visit visit) {
    size_t b = 0;
    size_t n = 0;
    while (b < before.size() || n < now.size()) {
        if (b < before.size() && n < now.size() && same_env_name(before[b], now[n])) {
            visit(&before[b], &now[n]);
            ++b;
            ++n;
        } else if (n == now.size() || (b < before.size() && before[b] < now[n])) {
            visit(&before[b++], nullptr);
        } else {
            visit(nullptr, &now[n++]);
        }
    }
}

/// The variables that differ between two snapshots: a changed value, a
/// variable one snapshot has and the other lacks.
inline std::vector<std::string> env_changed(const std::vector<std::string>& before,
                                            const std::vector<std::string>& now) {
    std::vector<std::string> changed;
    walk_env(before, now, [&changed](const std::string* was, const std::string* is) {
        if (was == nullptr || is == nullptr || *was != *is) {
            changed.push_back(env_name(was != nullptr ? *was : *is));
        }
    });
    return changed;
}

/// setenv() from a "NAME=VALUE" entry. An entry without '=' is no variable
/// and is left alone.
inline void env_put_back(const std::string& entry) {
    const size_t eq = entry.find('=');
    if (eq != std::string::npos) {
        setenv(entry.substr(0, eq).c_str(), entry.c_str() + eq + 1, 1);
    }
}

/// Put the environment back to @p before, reading it as @p now: a changed
/// value is put back, a variable the case made is removed. What is already
/// as it was is not touched.
inline void env_restore(const std::vector<std::string>& before,
                        const std::vector<std::string>& now) {
    walk_env(before, now, [](const std::string* was, const std::string* is) {
        if (was != nullptr && is != nullptr && *was == *is) {
            return;
        }
        if (was != nullptr) {
            env_put_back(*was);
        } else {
            unsetenv(env_name(*is).c_str());
        }
    });
}

} // namespace helix::test
