// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tag_spool_pairing.h"

namespace helix::ams {

std::optional<int> SpoolTagPairingTracker::paired_spool(const std::string& uid) const {
    const auto it = uids_.find(uid);
    if (it == uids_.end() || !it->second.spool || *it->second.spool <= 0) {
        return std::nullopt;
    }
    return it->second.spool;
}

bool SpoolTagPairingTracker::needs_lookup(const std::string& uid) const {
    if (uid.empty()) {
        return false;
    }
    const auto it = uids_.find(uid);
    return it == uids_.end() ||
           (!it->second.in_flight && !it->second.spool && it->second.retry_wait == 0);
}

void SpoolTagPairingTracker::begin_lookup(const std::string& uid) {
    uids_[uid].in_flight = true;
}

void SpoolTagPairingTracker::finish_lookup(const std::string& uid, const TagPairingLookup& lookup) {
    Uid& entry = uids_[uid];
    entry.in_flight = false;
    if (!lookup.answered) {
        entry.retry_wait = kLookupRetryFrames;
        return;
    }
    entry.spool = lookup.spool_id.value_or(0);
}

std::optional<int> SpoolTagPairingTracker::observe(int slot_index,
                                                   const TagPairingSighting& sighting) {
    if (sighting.uid.empty()) {
        lanes_.erase(slot_index);
        return std::nullopt;
    }
    if (auto it = uids_.find(sighting.uid); it != uids_.end() && it->second.retry_wait > 0) {
        --it->second.retry_wait;
    }
    const auto lane = lanes_.find(slot_index);
    if (lane == lanes_.end() || lane->second.uid != sighting.uid) {
        // What the lane was linked to when the tag appeared is not a pick.
        lanes_[slot_index] = Lane{sighting.uid, sighting.lane_spoolman_id};
        return std::nullopt;
    }
    const auto known = uids_.find(sighting.uid);
    // A pick made before the answer is in waits for it.
    if (known == uids_.end() || !known->second.spool) {
        return std::nullopt;
    }
    if (sighting.lane_spoolman_id == lane->second.base_link) {
        return std::nullopt;
    }
    lane->second.base_link = sighting.lane_spoolman_id;
    // Unlinking the lane says nothing about which spool the tag is on, and a
    // link to the spool it is paired with already agrees.
    if (sighting.lane_spoolman_id <= 0 || *known->second.spool == sighting.lane_spoolman_id) {
        return std::nullopt;
    }
    return sighting.lane_spoolman_id;
}

void SpoolTagPairingTracker::paired(const std::string& uid, int spool_id) {
    Uid& entry = uids_[uid];
    entry.in_flight = false;
    entry.retry_wait = 0;
    entry.spool = spool_id;
}

void SpoolTagPairingTracker::pair_failed(const std::string& uid) {
    Uid& entry = uids_[uid];
    entry.spool.reset();
    entry.retry_wait = kLookupRetryFrames;
}

} // namespace helix::ams
