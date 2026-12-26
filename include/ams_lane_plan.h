// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_lane_plan.h
 * @brief What a firmware says about one lane, and how a user's edit reaches it
 *
 * LaneReading goes from the printer to the screen, EditPlan from the screen to the printer.
 * The backend fills either one from its own state; AmsEngineBackend does everything else:
 * insert detection, the lane's sources, the lane record, the repaint, and what happens when
 * the printer refuses an edit.
 */

#pragma once

#include "ams_error.h"
#include "ams_types.h"
#include "lane_observation.h"

#include <cstdint>
#include <optional>
#include <string>

namespace helix::ams {

/// One frame's word on one lane, from the firmware alone. Never filled from SlotInfo, which
/// already holds the user's edits and the spool's own details.
struct LaneReading {
    std::optional<SlotStatus> status; ///< nullopt: this frame reads no sensor
    Observation identity{ObservationSource::Firmware};
    std::optional<Observation> metered; ///< weights the firmware counts down itself
    std::optional<int> nozzle_min;      ///< temperatures: 0 clears, nullopt says nothing
    std::optional<int> nozzle_max;
    std::optional<int> bed;
    /// Names the spool in the slot by what a reader found on it. A change means another
    /// spool. Empty when the hardware reads no tag, or has not read this one yet.
    std::string fingerprint;
    /// The firmware asked what was inserted, so the app does not ask again.
    bool insert_vouched = false;
    /// The firmware drops the spool when the lane empties, so the app does too.
    bool forget_on_eject = false;
};

/// Which temperatures an edit sets have no home but our record. The firmware's own number for
/// such a field comes from its material table, so the record's stands over it.
struct RecordTemps {
    bool nozzle = true;
    bool bed = true;
};

/// What HelixScreen's own lane record keeps of an edit.
enum class RecordPolicy : uint8_t {
    Whole,          ///< all of it
    BesideFirmware, ///< only what the firmware's copy cannot hold
    None,           ///< the firmware's side keeps the whole spool
};

/// How one user edit reaches one firmware. Plain data, computed under mutex_.
struct EditPlan {
    /// Set: the edit cannot be stored, and nothing is written anywhere.
    std::optional<AmsError> refusal;
    /// The edit as firmware and record will hold it, where the firmware's list has another
    /// name for the material or another shade of the color.
    SlotInfo stored;
    RecordPolicy record = RecordPolicy::Whole;
    /// What send_edit() sends, one script so Klipper takes all of it or stops at the refused
    /// line. Empty: the record is the only store, and the edit is done once it is written.
    std::string script;
    /// A material the firmware has no name for. The rest is saved and the user is told.
    std::string unsent_material;
};

} // namespace helix::ams
