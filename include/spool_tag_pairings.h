// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where HelixScreen remembers which Spoolman spool a tag UID belongs to, for
// tags that name no spool themselves (a factory tag, a blank sticker). A tag
// reader reports only the UID (lane_tags::LaneTag); a pairing turns it into
// the spool the user linked while that tag was seated (prestonbrown/helixscreen#1861).
//
// The interface is what the lane logic depends on. make_spool_tag_pairings()
// builds the store the app uses: Spoolman's own tag table on a Spoolman that
// has one (0.27.0 and later), else a HelixScreen namespace in Moonraker's
// database keyed the way Spoolman stores a UID, so its pairings can move to
// the tag table unchanged. A UID belongs to at most one spool; a spool may
// carry several UIDs.

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace helix {
class IMoonrakerAPI;
}

namespace helix::ams {

/// What a pairing lookup found.
struct TagPairingLookup {
    /// The store answered. False when it could not be reached, which is not the
    /// same as knowing the UID belongs to no spool.
    bool answered = false;
    /// The Spoolman spool the UID is paired with; nullopt for an unpaired UID.
    std::optional<int> spool_id;
};

/// How a pair or unpair ended.
enum class PairResult {
    Done,
    /// The store refused because something else holds the UID that a pairing
    /// cannot move, such as a Spoolman filament the tag is linked to. Retrying
    /// gets the same answer.
    Conflict,
    /// Not written: the store was unreachable or failed.
    Failed,
};

class ISpoolTagPairings {
  public:
    using LookupCallback = std::function<void(const TagPairingLookup&)>;
    /// @p error is empty for PairResult::Done.
    using DoneCallback = std::function<void(PairResult result, const std::string& error)>;

    virtual ~ISpoolTagPairings() = default;

    /// The spool @p uid is paired with. The callback may run on any thread;
    /// the caller marshals to the main thread.
    virtual void lookup(const std::string& uid, LookupCallback on_done) = 0;

    /// Pair @p uid with @p spool_id, replacing any spool it was paired with.
    /// Every @p uid a store is handed is spoolman_tags::normalize_uid()'s.
    virtual void pair(const std::string& uid, int spool_id, DoneCallback on_done) = 0;

    /// Forget @p uid's pairing; a UID with none succeeds.
    virtual void unpair(const std::string& uid, DoneCallback on_done) = 0;
};

/// The Moonraker database namespace pairings are kept in below Spoolman
/// 0.27.0: key the UID as spoolman_tags::normalize_uid() spells it, value
/// `{"spool_id": <id>}`.
inline constexpr const char* kSpoolTagPairingNamespace = "helix-screen-spool-tags";

/// The store the app uses over @p api (not owned; outlives the store).
///
/// A call first needs Spoolman's version (GET /v1/info, one read shared by the
/// calls waiting on it). 0.27.0 and later use the tag table; a lookup the
/// table misses also reads the database namespace, and a pairing found there
/// is moved into the table. An older version uses the database namespace. Both
/// answers are kept for the session; a version that is empty or not a version
/// number is read again on the next call, the database serving meanwhile.
/// Callbacks run on whatever thread the API answers on.
[[nodiscard]] std::shared_ptr<ISpoolTagPairings> make_spool_tag_pairings(helix::IMoonrakerAPI* api);

} // namespace helix::ams
