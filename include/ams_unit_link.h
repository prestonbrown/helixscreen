// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_unit_link.h
 * @brief Capability of a filament system that reports whether its unit answers
 *
 * Reached with AmsBackend::as<IUnitLink>(). The AD5X IFS implements it: Z-Mod
 * publishes whether the IFS answers on its serial link. Happy Hare implements it
 * for MMU ENABLE=0, which refuses every command until the user enables it again.
 * A backend without it always answers.
 *
 * One answer with two readers: the backend's op gate refuses with it, and every
 * action surface greys its actions and shows its user_msg, so the refusal and
 * the buttons cannot disagree.
 */

#pragma once

#include "ams_capability.h"
#include "ams_error.h"

namespace helix {

class IUnitLink {
  public:
    /// Success while the unit answers, else the refusal every lane action gets.
    /// Must not take the backend's mutex: the op gate asks it with the mutex held.
    [[nodiscard]] virtual AmsError link_refusal() const = 0;

    /// Whether enable_unit() would bring a refusing unit back: true only while it
    /// refuses because it was switched off. A unit off its link has nothing to send.
    /// Must not take the backend's mutex.
    [[nodiscard]] virtual bool unit_enable_offered() const {
        return false;
    }

    /// Switch a unit the user disabled back on.
    virtual AmsError enable_unit() {
        return AmsErrorHelper::not_supported("Enable unit");
    }

  protected:
    ~IUnitLink() = default;
};

/// @p host's link refusal; success for a backend that does not report its link.
[[nodiscard]] inline AmsError unit_link_refusal(const AmsCapabilityHost& host) {
    const IUnitLink* link = host.as<IUnitLink>();
    return link ? link->link_refusal() : AmsErrorHelper::success();
}

} // namespace helix
