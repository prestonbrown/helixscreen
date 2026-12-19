// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_one_lane_per_spool.h
 * @brief Capability of a filament system whose firmware refuses a spool another lane holds
 *
 * Reached with AmsBackend::as<IOneLanePerSpool>(). A spool moving between lanes leaves its
 * old lane before the new one is written there; on every other backend it leaves once the
 * new lane holds it. AFC implements it: its SET_SPOOL_ID logs an error and changes nothing
 * for a spool another lane holds (AFC_spool.py#cmd_SET_SPOOL_ID).
 */

#pragma once

#include <string>

namespace helix {

class IOneLanePerSpool {
  public:
    /// Why no Spoolman spool can be linked to any lane now, or empty. Asked before the old
    /// lane is emptied; the edit itself is refused with the same words.
    [[nodiscard]] virtual std::string link_spool_refusal() const = 0;

  protected:
    ~IOneLanePerSpool() = default;
};

} // namespace helix
