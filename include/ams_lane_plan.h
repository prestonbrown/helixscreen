// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_lane_plan.h
 * @brief How a user's edit of one lane reaches the printer
 *
 * The backend fills an EditPlan from its own state; AmsEngineBackend does everything else:
 * the lane record, the repaint, and what happens when the printer refuses the edit.
 */

#pragma once

#include "ams_error.h"

#include <optional>
#include <string>

namespace helix::ams {

/// How one user edit is stored. Plain data, computed under mutex_.
struct EditPlan {
    /// Set: the edit cannot be stored, and nothing is written anywhere.
    std::optional<AmsError> refusal;
    /// HelixScreen's own lane record keeps the edit. False where the printer's side holds the
    /// whole spool; the record is then neither written nor put back.
    bool record = true;
    /// What send_edit() sends, in whatever form the backend's printer takes. Empty: nothing
    /// is sent.
    std::string command;
};

} // namespace helix::ams
