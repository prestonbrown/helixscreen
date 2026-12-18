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

std::optional<int> SpoolTagPairingTracker::observe(int slot_index, const std::string& uid) {
    if (uid.empty()) {
        lanes_.erase(slot_index);
        return std::nullopt;
    }
    if (auto it = uids_.find(uid); it != uids_.end() && it->second.retry_wait > 0) {
        --it->second.retry_wait;
    }
    Lane& lane = lanes_[slot_index];
    if (lane.uid != uid) {
        lane = Lane{uid, std::nullopt, std::nullopt};
    }
    const auto known = uids_.find(uid);
    if (known == uids_.end() || !known->second.spool) {
        return std::nullopt;
    }
    if (!lane.resolved) {
        // A pick made while the answer was out is what the lane holds now.
        lane.resolved = lane.pending_pick.value_or(*known->second.spool);
    }
    if (!lane.pending_pick) {
        return std::nullopt;
    }
    const int pick = *lane.pending_pick;
    lane.pending_pick.reset();
    if (pick == *known->second.spool) {
        return std::nullopt;
    }
    return pick;
}

std::optional<int> SpoolTagPairingTracker::lane_spool(int slot_index) const {
    const auto it = lanes_.find(slot_index);
    if (it == lanes_.end() || !it->second.resolved || *it->second.resolved <= 0) {
        return std::nullopt;
    }
    return it->second.resolved;
}

std::string SpoolTagPairingTracker::lane_uid(int slot_index) const {
    const auto it = lanes_.find(slot_index);
    return it == lanes_.end() ? std::string{} : it->second.uid;
}

std::optional<int> SpoolTagPairingTracker::user_picked(int slot_index, int spool_id) {
    const auto lane = lanes_.find(slot_index);
    if (spool_id <= 0 || lane == lanes_.end()) {
        return std::nullopt;
    }
    const auto known = uids_.find(lane->second.uid);
    if (known == uids_.end() || !known->second.spool) {
        lane->second.pending_pick = spool_id;
        return std::nullopt;
    }
    if (*known->second.spool == spool_id) {
        return std::nullopt;
    }
    return spool_id;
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

void SpoolTagPairingTracker::pair_conflict(const std::string& uid) {
    Uid& entry = uids_[uid];
    entry.in_flight = false;
    entry.retry_wait = 0;
    entry.spool = 0;
}

} // namespace helix::ams
