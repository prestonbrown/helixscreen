// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "filament_slot_override_store.h"

#include <functional>
#include <string>
#include <unordered_map>

namespace helix {
class IMoonrakerAPI;
}

/**
 * @file lane_record_home.h
 * @brief Moves a backend's lane records between lane_data and its private
 *        namespace, for a backend whose driver can start or stop writing
 *        lane_data itself.
 *
 * One key in kHelixKeysNamespace, `<backend_id>_lane_records`, names the
 * namespace that holds the records; no key means lane_data, and `moving` that a
 * move into the private one was begun, so either may hold the only good copy.
 * It names a namespace only after every record is in it, so a move cut short
 * anywhere is done again whole by the next one.
 *
 * Once the key says lane_data, the private copies are deleted: a slot cleared
 * in lane_data must not get its old spool back at the next move. One that could
 * not be deleted goes at the next open, or before the next move. lane_data is never cleaned: the
 * driver writes over it.
 */
namespace helix::ams {

struct LaneRecordMove {
    std::string backend_id;
    std::string to;   ///< The namespace the backend is about to open
    std::string from; ///< The one it opens otherwise
    /// What a record in the private one of the two keeps.
    ExtrasFields fields;
    /// Where the external spool's record goes: one past the lanes.
    int bypass_index = 0;
    /// Records of ours that stood in lane_data before the driver could write
    /// over them. They also go back to lane_data when a move into the private
    /// namespace never ended; empty once one has.
    std::unordered_map<int, LaneDataRecord> remembered;
};

/// Bring the records HelixScreen wrote in @p move.from to @p move.to, unless
/// they are there already. @p done hears whether they are, on the main thread,
/// and nothing once @p token expires. No store may be writing either namespace.
/// Main thread.
void bring_lane_records(IMoonrakerAPI* api, LaneRecordMove move, LifetimeToken token,
                        std::function<void(bool ok)> done);

} // namespace helix::ams
