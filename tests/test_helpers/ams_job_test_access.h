// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_job.h"

namespace helix {

/// Ages the action the firmware reports and names the job under way.
struct AmsJobTestAccess {
    static AmsJob::Clock::time_point& since(AmsJob& job) {
        return job.since_;
    }
    static uint64_t id(const AmsJob& job) {
        return job.id_;
    }
};

} // namespace helix
