// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_load_head_choice.h
 * @brief Capability of a filament system whose lane can load into more than one head
 *
 * Reached with AmsBackend::as<ILoadHeadChoice>(). AFC implements it for a lane behind
 * a filament switch. The sidebar's Load asks which head when a slot offers two.
 */

#pragma once

#include "ams_error.h"

#include <vector>

namespace helix {

class ILoadHeadChoice {
  public:
    /**
     * @brief The heads a load of @p slot can feed, the one head_for_slot() names first
     *
     * @note Implementations take the backend's own `mutex_`; callers must NOT hold it.
     * @return Empty where the slot feeds that one head only: its load needs no choice.
     */
    [[nodiscard]] virtual std::vector<int> load_heads_for_slot(int slot) const = 0;

    /**
     * @brief AmsBackend::load_filament() of @p slot into @p head, one of
     *        load_heads_for_slot(@p slot)
     *
     * The head is part of this one load: refused or not, no later load follows it.
     */
    virtual AmsError load_into_head(int slot, int head) = 0;

  protected:
    ~ILoadHeadChoice() = default;
};

} // namespace helix
