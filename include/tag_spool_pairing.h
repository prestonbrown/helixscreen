// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "spool_tag_pairings.h"

#include <optional>
#include <string>
#include <unordered_map>

namespace helix::ams {

/// Which Spoolman spool a seated tag's UID is paired with, and when a spool the
/// user picks becomes its pairing.
///
/// Each lane resolves its seated UID once per insert: the first answer the
/// store gives while that UID stays seated, or a pick the user made before it
/// came, is what lane_spool() reports until the UID changes or the lane
/// empties. AmsState hands it to
/// TagSpoolLinkTracker as the tag's spool id, so a paired tag links its lane on
/// an insert under the same rules as a tag that names its spool. A pairing
/// that changes while the tag stays seated (a pick, a failed write) is no new
/// insert, and the lane keeps what it is linked to.
///
/// Only a spool the user picks in HelixScreen pairs a tag (user_picked()): it
/// replaces the spool the UID was paired with. A link from anywhere else, and
/// the link a lane holds when a tag appears, is never taken as a pairing.
///
/// UIDs are spoolman_tags::normalize_uid()'s spelling. The answers are cached
/// for the session. Pure bookkeeping, no I/O; main thread only.
class SpoolTagPairingTracker {
  public:
    /// The spool @p uid is paired with, nullopt when it is unpaired or not yet
    /// looked up.
    [[nodiscard]] std::optional<int> paired_spool(const std::string& uid) const;

    /// Whether @p uid has no answer yet and no lookup running for it.
    [[nodiscard]] bool needs_lookup(const std::string& uid) const;

    void begin_lookup(const std::string& uid);

    /// A lookup ended. One the store did not answer leaves the UID unknown, and
    /// needs_lookup() offers it again after kLookupRetryFrames frames that
    /// sight it.
    void finish_lookup(const std::string& uid, const TagPairingLookup& lookup);

    /// Feed one frame: @p uid is the tag seated on the lane, empty for none.
    /// Returns a pick to pair now: one made before the UID's answer was in,
    /// offered once that answer differs from it.
    [[nodiscard]] std::optional<int> observe(int slot_index, const std::string& uid);

    /// The spool the lane's seated tag resolved to on this insert; nullopt
    /// while unanswered, for an unpaired tag, and for a lane with no tag.
    [[nodiscard]] std::optional<int> lane_spool(int slot_index) const;

    /// The UID seated on the lane, empty for none.
    [[nodiscard]] std::string lane_uid(int slot_index) const;

    /// The user linked the lane to @p spool_id in HelixScreen. Returns the
    /// spool to pair the lane's seated tag with now, else nullopt: no tag, the
    /// pairing already says so, or the UID is still unanswered (the pick then
    /// waits for observe()).
    [[nodiscard]] std::optional<int> user_picked(int slot_index, int spool_id);

    /// @p uid is now paired with @p spool_id.
    void paired(const std::string& uid, int spool_id);

    /// The store did not write the pairing: the UID's answer is looked up
    /// again after kLookupRetryFrames frames.
    void pair_failed(const std::string& uid);

    /// The store refused the pairing for good (PairResult::Conflict): the UID
    /// reads as unpaired, and is not looked up again.
    void pair_conflict(const std::string& uid);

    /// Frames sighting a UID before a lookup that got no answer is offered again.
    static constexpr int kLookupRetryFrames = 30;

    void clear() {
        uids_.clear();
        lanes_.clear();
    }

  private:
    struct Uid {
        bool in_flight = false;
        /// Set once the store answered; 0 inside means unpaired.
        std::optional<int> spool;
        int retry_wait = 0;
    };
    struct Lane {
        std::string uid;
        /// The answer this insert resolved to, once it has; 0 inside means
        /// unpaired.
        std::optional<int> resolved;
        /// A pick made before the UID's answer was in.
        std::optional<int> pending_pick;
    };
    std::unordered_map<std::string, Uid> uids_;
    std::unordered_map<int, Lane> lanes_;
};

} // namespace helix::ams
