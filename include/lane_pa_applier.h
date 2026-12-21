// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "lane_pressure_advance.h"
#include "spoolman_types.h"

#include <functional>
#include <map>
#include <optional>
#include <string>

namespace helix {
struct SlotInfo;
}

namespace helix::lane_pa {

/**
 * @brief Sets an extruder's pressure advance when a lane's spool starts feeding it, at idle.
 *
 * What counts as "starts feeding": per extruder, the lane feeding its representative tool
 * (the active tool where it prints through the extruder) or that lane's spool link changes.
 * The first look after attach() only records what feeds each extruder: a reconnect must not
 * overwrite a K set by hand. Spoolman's notify_active_spool_set arrives through
 * on_spoolman_spool(). Never during a print: mid-print lane changes are the Klipper
 * companion's. The decision is decide_activation(). Main thread only.
 */
class LanePaApplier {
  public:
    /// Where the chosen K goes: (extruder name, K).
    using Sender = std::function<void(const std::string&, float)>;

    static LanePaApplier& instance();

    /// Observe the lanes and the active tool. Restarts the baseline.
    void attach();
    /// Drop the observers and any fetch still in flight.
    void detach();

    /// Compare what feeds each extruder with the last look and apply where it changed.
    void on_lanes_changed();

    /// Moonraker named @p spool the active spool: apply the K of the lane holding it, else the
    /// spool's filament K, to the extruder it feeds.
    void on_spoolman_spool(const SpoolInfo& spool);

    /// Replace where K goes; an empty function restores the Moonraker send. For tests.
    void set_sender(Sender sender);

  private:
    LanePaApplier() = default;

    /// What feeds one extruder: the representative tool and its lane's spool link.
    struct Feeding {
        int tool = -1;
        int slot = -1;
        int spoolman_id = 0;
        int local_spool_id = 0;
        bool operator==(const Feeding& o) const {
            return tool == o.tool && slot == o.slot && spoolman_id == o.spoolman_id &&
                   local_spool_id == o.local_spool_id;
        }
    };

    /// Decide and send. @p may_fetch lets a lane with a Spoolman spool and no K of its own
    /// fetch the filament's once.
    void apply(const std::string& extruder, const SlotInfo* lane, int slot,
               std::optional<float> filament_k, bool may_fetch, const std::string& why);
    void send(const std::string& extruder, float k);
    void fetch_filament_k_then_apply(const std::string& extruder, int slot, int spoolman_id,
                                     const std::string& why);

    ObserverGuard slots_observer_;
    ObserverGuard tool_observer_;
    std::map<std::string, Feeding> seen_;
    bool baselined_ = false;
    Sender sender_;
    AsyncLifetimeGuard lifetime_;
};

/// The one applier.
[[nodiscard]] LanePaApplier& applier();

} // namespace helix::lane_pa
