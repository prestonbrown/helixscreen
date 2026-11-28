// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where HelixScreen remembers which Spoolman spool a tag UID belongs to, for
// tags that name no spool themselves (a factory tag, a blank sticker). A tag
// reader reports only the UID (lane_tags::LaneTag); a pairing turns it into
// the spool the user linked while that tag was seated (prestonbrown/helixscreen#1861).
//
// The interface is what the lane logic depends on, so the storage behind it can
// be Spoolman's own tag table or a record of HelixScreen's without the callers
// changing. A UID belongs to at most one spool; a spool may carry several UIDs.

#pragma once

#include <functional>
#include <optional>
#include <string>

namespace helix::ams {

/// What a pairing lookup found.
struct TagPairingLookup {
    /// The store answered. False when it could not be reached, which is not the
    /// same as knowing the UID belongs to no spool.
    bool answered = false;
    /// The Spoolman spool the UID is paired with; nullopt for an unpaired UID.
    std::optional<int> spool_id;
};

class ISpoolTagPairings {
  public:
    using LookupCallback = std::function<void(const TagPairingLookup&)>;
    /// @p error is empty on success.
    using DoneCallback = std::function<void(bool ok, const std::string& error)>;

    virtual ~ISpoolTagPairings() = default;

    /// The spool @p uid is paired with. The callback may run on any thread;
    /// the caller marshals to the main thread.
    virtual void lookup(const std::string& uid, LookupCallback on_done) = 0;

    /// Pair @p uid with @p spool_id, replacing any spool it was paired with.
    virtual void pair(const std::string& uid, int spool_id, DoneCallback on_done) = 0;

    /// Forget @p uid's pairing; a UID with none succeeds.
    virtual void unpair(const std::string& uid, DoneCallback on_done) = 0;
};

} // namespace helix::ams
