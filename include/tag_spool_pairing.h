// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "spool_tag_pairings.h"

#include <optional>
#include <string>
#include <unordered_map>

namespace helix::ams {

/// One frame of one lane, as the pairing policy reads it.
struct TagPairingSighting {
    /// The UID of the tag on the lane's reader now; empty when none is present,
    /// and for a lane whose tag names its spool itself (TagReading::spoolman_id).
    std::string uid;
    /// The spool the lane is linked to now, 0 for none.
    int lane_spoolman_id = 0;
};

/// Which Spoolman spool a seated tag's UID is paired with, and when a link the
/// user makes while the tag is seated becomes its pairing.
///
/// A paired UID resolves to its spool, which AmsState hands to
/// TagSpoolLinkTracker as the tag's spool id, so a paired tag links its lane
/// under the same rules as a tag that names its spool.
///
/// A UID is paired with the spool the lane is linked to when that link changes
/// while the tag stays seated, replacing the spool it was paired with: the
/// user's pick says which spool carries the tag. The link the lane had when the
/// tag appeared describes whatever was there before, so it is never taken as a
/// pairing, and unlinking the lane leaves the pairing alone.
///
/// The UID answers are cached for the session. Pure bookkeeping, no I/O; main
/// thread only.
class SpoolTagPairingTracker {
  public:
    /// The spool @p uid (spoolman_tags::normalize_uid()'s spelling) is paired with,
    /// nullopt when it is unpaired or not yet looked up.
    [[nodiscard]] std::optional<int> paired_spool(const std::string& uid) const;

    /// Whether @p uid has no answer yet and no lookup running for it.
    [[nodiscard]] bool needs_lookup(const std::string& uid) const;

    void begin_lookup(const std::string& uid);

    /// A lookup ended. One the store did not answer leaves the UID unknown, and
    /// needs_lookup() offers it again after kLookupRetryFrames frames that
    /// sight it.
    void finish_lookup(const std::string& uid, const TagPairingLookup& lookup);

    /// Feed one frame. Returns the spool to pair the lane's tag with now, else
    /// nullopt; the caller stores it and calls paired().
    [[nodiscard]] std::optional<int> observe(int slot_index, const TagPairingSighting& sighting);

    /// @p uid is now paired with @p spool_id.
    void paired(const std::string& uid, int spool_id);

    /// The store refused to pair @p uid: its answer is no longer known, and the
    /// pick is not offered again.
    void pair_failed(const std::string& uid);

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
        /// The lane's link last seen while uid was seated and its answer known.
        int base_link = 0;
    };
    std::unordered_map<std::string, Uid> uids_;
    std::unordered_map<int, Lane> lanes_;
};

} // namespace helix::ams
