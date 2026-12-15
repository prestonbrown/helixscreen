// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What sits in each spool place of a standalone dryer. No dryer reports it, so the
// user says: a place feeds a filament-system lane (and shows whatever that lane holds),
// holds a spool of its own, or is left unassigned. Kept per printer in Moonraker's
// database, one key per dryer.

#include "ams_types.h"
#include "json_fwd.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;
} // namespace helix

namespace helix::standalone_dryer {

/// The Moonraker database namespace the assignments live in, one key per dryer id.
/// Never lane_data: slicers read every value there as a lane.
inline constexpr const char* kSpoolPositionsNamespace = "helix_dryer_spools";

/// One spool place in a dryer.
struct SpoolPosition {
    enum class Kind { Unassigned, Lane, Spool };
    Kind kind = Kind::Unassigned;
    int lane = -1;  ///< Lane: the filament system's global slot index this place feeds
    SlotInfo spool; ///< Spool: the user's own spool
};

/// A dryer's places in order: its zones in order, each zone's places left to right.
using SpoolPositions = std::vector<SpoolPosition>;

/// The slot a filament-system lane holds now, or nullopt when there is no such lane.
using LaneReader = std::function<std::optional<SlotInfo>(int lane)>;

/// Whether the user has said anything about any place.
[[nodiscard]] bool any_assigned(const SpoolPositions& positions);

/// The spool @p position shows: what its lane holds now, its own spool, or nullopt for an
/// unassigned place or a lane the filament system no longer has.
[[nodiscard]] std::optional<SlotInfo> position_spool(const SpoolPosition& position,
                                                     const LaneReader& read_lane);

/// Dryer @p dryer_id's database key: one key segment whatever the id holds. Moonraker
/// reads "." as a path into the value, so every byte outside [A-Za-z0-9-] becomes "_XX"
/// (its hex code); "_" is escaped too, so two ids never share a key.
[[nodiscard]] std::string positions_key(const std::string& dryer_id);

/// The first place of zone @p zone_index, and how many it has, in a dryer whose
/// @p zone_count zones share @p places places evenly. {0, 0} when they cannot.
struct ZonePlaces {
    int first = 0;
    int count = 0;
};
[[nodiscard]] ZonePlaces zone_places(int zone_index, int zone_count, int places);

/// The database value for @p positions.
[[nodiscard]] nlohmann::json positions_to_json(const SpoolPositions& positions);

/// @p value read back as @p count places. A missing or malformed entry is unassigned.
[[nodiscard]] SpoolPositions positions_from_json(const nlohmann::json& value, int count);

/// Read dryer @p dryer_id's places. @p on_loaded runs on the reply's thread with
/// @p count places, all unassigned when the key is absent; a failed read calls nothing.
void load_positions(IMoonrakerAPI& api, const std::string& dryer_id, int count,
                    std::function<void(SpoolPositions)> on_loaded);

/// Write dryer @p dryer_id's places. @p done runs on the reply's thread.
void save_positions(IMoonrakerAPI& api, const std::string& dryer_id,
                    const SpoolPositions& positions, std::function<void(bool ok)> done);

} // namespace helix::standalone_dryer
