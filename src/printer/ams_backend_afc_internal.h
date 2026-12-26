// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_backend_afc.h"

#include <string>
#include <string_view>
#include <vector>

/// Helpers that more than one of the AFC backend's source files needs.
namespace helix::ams_backend_afc_detail {

/// What an AFC unit type differs in from AFC's defaults. A type with no row has none.
struct AfcUnitTypeRow {
    const char* type; ///< AFC.units' type token
    /// UNIT_CALIBRATION and the lane, bowden and TD-1 calibrations only answer that the
    /// unit has none.
    bool refuses_calibration;
    /// The unit prints its lanes 1 to N, as its lane names count them.
    bool lanes_count_from_one;
    /// Its lanes have no espooler motor, so AFC registers no AFC_RESET_MOTOR_TIME.
    bool no_lane_motor_timer;
    /// Its lanes have no prep switch (AFC_lane.py's ONLY_LOAD_TYPES): a lane's runout is
    /// raised from its load switch, in the same sentence a prep runout uses.
    bool no_prep_switch;
    /// A strand pushed in by hand can be fed to the lane: LANE_MOVE turns its drive and it has a
    /// load sensor. OpenAMS's lane_move moves nothing and an ACE lane has no load sensor.
    bool hand_feedable;
};

/// The row of an AFC.units type, or nullptr.
[[nodiscard]] const AfcUnitTypeRow* afc_unit_type_row(const std::string& type);

/// Whether an AFC.units type token names a unit AFC_ACE.py drives ("ACE", "ACE2").
[[nodiscard]] bool is_ace_unit_type(const std::string& type);

/// Whether @p lane sits in a unit whose lanes have a prep switch. A lane no unit lists has one.
[[nodiscard]] bool lane_has_prep_switch(const std::vector<AfcUnitInfo>& units,
                                        const std::string& lane);

/// Whether every unit in @p units is a type whose row says @p field.
[[nodiscard]] bool every_unit_type(const std::vector<AfcUnitInfo>& units,
                                   bool AfcUnitTypeRow::*field);

/// The number a name ends in, INT_MAX for none, so that such names sort last.
[[nodiscard]] int trailing_number(const std::string& s);

/// By trailing number, then by text: "lane2" before "lane10".
[[nodiscard]] bool natural_less(const std::string& a, const std::string& b);

/// Display text for one of AFC's states: an untranslated catalog key, which AmsState translates
/// when it shows it, or readable words for a state we do not know.
[[nodiscard]] std::string afc_state_detail(std::string_view raw);

} // namespace helix::ams_backend_afc_detail
