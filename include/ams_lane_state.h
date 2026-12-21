// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"

namespace helix::ui {

/**
 * @brief What a lane fundamentally is, for every surface that draws one.
 *
 * Three states, not five. "Loaded" and "error" are NOT here: a blocked lane
 * still has filament and an active lane is still Present, so they are
 * decorations laid over a base state, driven by their own subjects
 * (slot_active_loaded, slot.error) and applied by the chrome.
 */
enum class LaneState {
    /// Has filament. Draw it at lane_fill_level().
    Present,
    /// Not confirmed present, but the lane still carries data worth keeping
    /// on screen: an identity that survives ejection (#1071 keeps the
    /// override) or a configured weight. Draw it at its last known fill with
    /// the WHOLE cell dimmed - the dimming is the disclaimer.
    Ghosted,
    /// No filament and no identity. The spool rendering shows a placeholder
    /// and "Empty"; the bar rendering draws nothing and leaves the gap.
    Empty,
};

/**
 * @brief The lane state of a slot already classified elsewhere: one that a mapping
 * row carries as an empty flag plus a ghost flag (helix::AvailableSlot).
 *
 * A ghost is a slot that is empty but still shows the spool it remembers, so the
 * ghost flag outranks the empty one.
 */
[[nodiscard]] constexpr LaneState lane_state_of(bool is_empty, bool ghost) {
    return ghost ? LaneState::Ghosted : is_empty ? LaneState::Empty : LaneState::Present;
}

/// Fill level for a lane that has filament but no weight data.
inline constexpr float kAssumedFillLevel = 1.0f;

/**
 * @brief Does this lane still carry an identity after being ejected?
 *
 * Spoolman link, material, brand or spool name — deliberately NOT cleared on
 * eject (#1071), so a lane with one is "assigned, not present".
 */
[[nodiscard]] inline bool lane_has_identity(const SlotInfo& slot) {
    return has_tracked_spool(slot) || !slot.material.empty() || !slot.brand.empty() ||
           !slot.spool_name.empty();
}

/**
 * @brief Does this lane carry weight data the user or firmware configured?
 *
 * Distinct from identity: weights say how much filament there is, identity
 * says which spool it is. A lane can have either without the other.
 */
[[nodiscard]] inline bool lane_has_weights(const SlotInfo& slot) {
    return slot.total_weight_g > 0.0f;
}

/**
 * @brief Classify a lane. Pure — testable with no display.
 *
 * UNKNOWN is treated exactly as EMPTY. It is not a steady state on any backend:
 * every SlotStatus::UNKNOWN assignment is skeleton construction before firmware
 * data arrives (the QIDI, Snapmaker, Happy Hare, ACE and AFC backends), plus
 * one QIDI fallback for an unrecognised value.
 * Treating it as EMPTY lets it inherit the identity split, so a lane whose
 * material is already known dims rather than blanking during startup.
 *
 * One upgrade on top of that: UNKNOWN with configured weights is Ghosted, not
 * Empty. The scale is real data saying filament is there, and hiding a spool
 * the user weighed reads worse than showing it dimmed. EMPTY stays Empty even
 * with weights: an EMPTY status confirms absence and outranks the scale.
 */
[[nodiscard]] constexpr LaneState classify_lane(SlotStatus status, bool has_identity,
                                                bool has_weights) {
    if (status == SlotStatus::UNKNOWN && has_weights) {
        return LaneState::Ghosted;
    }
    const bool absent = (status == SlotStatus::EMPTY || status == SlotStatus::UNKNOWN);
    if (!absent) {
        return LaneState::Present;
    }
    return has_identity ? LaneState::Ghosted : LaneState::Empty;
}

/// SlotInfo form: reads the identity and weight signals off the slot itself.
[[nodiscard]] inline LaneState classify_lane(const SlotInfo& slot) {
    return classify_lane(slot.status, lane_has_identity(slot), lane_has_weights(slot));
}

/**
 * @brief How full to draw this lane, 0.0-1.0.
 *
 * A ghosted lane keeps its last known fill. Undimmed, an emptied lane drawn as
 * a full-strength 75% bar reads as loaded (#1071).
 * It is safe here ONLY because Ghosted dims the entire cell — the dimming is
 * the disclaimer. Do not reuse this value without the ghost.
 */
[[nodiscard]] inline float lane_fill_level(const SlotInfo& slot) {
    if (classify_lane(slot) == LaneState::Empty) {
        return 0.0f;
    }
    if (slot.total_weight_g > 0.0f && slot.remaining_weight_g >= 0.0f) {
        return slot.remaining_weight_g / slot.total_weight_g;
    }
    return kAssumedFillLevel;
}

} // namespace helix::ui
