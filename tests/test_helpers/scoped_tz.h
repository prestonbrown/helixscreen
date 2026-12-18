// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>
#include <ctime>
#include <string>

namespace helix::test {

/// Runs the scope in time zone @p zone (an IANA name such as "America/New_York")
/// and puts the previous TZ back after, re-reading it both times.
struct ScopedTz {
    explicit ScopedTz(const char* zone) {
        if (const char* v = ::getenv("TZ")) {
            saved_ = v;
            was_set_ = true;
        }
        ::setenv("TZ", zone, 1);
        ::tzset();
    }
    ~ScopedTz() {
        if (was_set_)
            ::setenv("TZ", saved_.c_str(), 1);
        else
            ::unsetenv("TZ");
        ::tzset();
    }
    ScopedTz(const ScopedTz&) = delete;
    ScopedTz& operator=(const ScopedTz&) = delete;

  private:
    std::string saved_;
    bool was_set_ = false;
};

} // namespace helix::test
