// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_next_spool.h
 * @brief Capability of a filament system that assigns a Spoolman spool to
 *        whichever lane is loaded next
 *
 * Reached with AmsBackend::as<INextSpoolAssign>(). Happy Hare
 * (MMU_GATE_MAP NEXT_SPOOLID=) and AFC (SET_NEXT_SPOOL_ID) implement it. A
 * backend that reports the pending assignment publishes it as
 * AmsSystemInfo::pending_spool_id / pending_spool_expires_at.
 */

#pragma once

#include "ams_error.h"

namespace helix {

class INextSpoolAssign {
  public:
    /**
     * @brief Why an assignment would be refused right now, or nullptr when it
     *        would be accepted. An untranslated TR_NOOP string.
     */
    [[nodiscard]] virtual const char* next_spool_refusal() const = 0;

    /**
     * @brief Assign Spoolman spool @p spool_id to the next lane loaded; 0
     *        cancels a pending assignment.
     */
    virtual AmsError assign_next_spool(int spool_id) = 0;

    /**
     * @brief The backend reports the pending assignment (pending_spool_id).
     *        False means a sent assignment cannot be shown or confirmed.
     */
    [[nodiscard]] virtual bool reports_pending_next_spool() const = 0;

  protected:
    ~INextSpoolAssign() = default;
};

} // namespace helix
