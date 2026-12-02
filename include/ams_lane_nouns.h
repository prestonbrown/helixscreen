// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_lane_nouns.h
 * @brief Capability of a filament system whose positions are not all one kind
 *
 * Reached with AmsBackend::as<ILaneNouns>(). MultiACE implements it: a U1 head
 * is a toolhead while the engine feeds it, a feeder while it takes its own side
 * feeder, and an ACE bay is a slot. Generic code asks through lane_noun_for()
 * below, which answers for every backend.
 */

#pragma once

#include "display_numbering.h"

namespace helix {

class AmsBackend;

class ILaneNouns {
  public:
    /**
     * @brief The word for the one position at @p global_slot.
     *
     * Read without the backend's mutex and safe to call with it held: error
     * text composed under the lock names lanes too.
     */
    [[nodiscard]] virtual helix::ui::LaneNoun lane_noun_for(int global_slot) const = 0;

  protected:
    ~ILaneNouns() = default;
};

/// The word for the position at @p global_slot: the backend's ILaneNouns
/// answer, else its lane_noun(). Display code naming one particular lane asks
/// this; a surface naming the system's positions in general keeps lane_noun().
[[nodiscard]] helix::ui::LaneNoun lane_noun_for(const AmsBackend& backend, int global_slot);

} // namespace helix
