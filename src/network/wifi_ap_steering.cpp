// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_ap_steering.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace helix {

int WifiApSteering::silences(const Bssid& bssid, int64_t now_ms) const {
    for (const History& h : history_) {
        if (h.bssid == bssid) {
            const float half_lives = static_cast<float>(now_ms - h.at_ms) / kHistoryHalfLifeMs;
            return static_cast<int>(std::lround(h.silences * std::exp2(-half_lives)));
        }
    }
    return 0;
}

void WifiApSteering::add_silences(const Bssid& bssid, int count, int64_t now_ms) {
    const int before = silences(bssid, now_ms);
    // Whatever has faded to nothing goes, and with it the entry the new count replaces.
    history_.erase(std::remove_if(history_.begin(), history_.end(),
                                  [&](const History& h) {
                                      return h.bssid == bssid || silences(h.bssid, now_ms) == 0;
                                  }),
                   history_.end());
    history_.push_back({bssid, static_cast<float>(before + count), now_ms});
}

void WifiApSteering::avoid_saved(const std::vector<Bssid>& saved, int64_t now_ms) {
    for (const Bssid& b : saved) {
        add_silences(b, std::max(0, kStalls - silences(b, now_ms)), now_ms);
    }
}

bool WifiApSteering::is_avoided(const Bssid& bssid, int64_t now_ms) const {
    return silences(bssid, now_ms) > 0;
}

void WifiApSteering::on_associated(const Bssid& bssid) {
    if (!associated_ || bssid != current_) {
        stalled_drops_ = 0;
        stalls_ms_.clear();
    }
    current_ = bssid;
    associated_ = true;
}

void WifiApSteering::on_stall(int64_t now_ms, int router_replies) {
    if (!associated_) {
        return;
    }
    if (router_replies >= kRouterPings - kMaxGoodPathLosses) {
        printer_blamed_ms_ = now_ms;
        return;
    }
    stalls_ms_.erase(std::remove_if(stalls_ms_.begin(), stalls_ms_.end(),
                                    [&](int64_t t) { return now_ms - t > kStallWindowMs; }),
                     stalls_ms_.end());
    stalls_ms_.push_back(now_ms);
    add_silences(current_, 1, now_ms);
}

void WifiApSteering::on_link_drop(int64_t now_ms, int64_t silence_ms) {
    if (!associated_ || silence_ms < kLinkStallSilenceMs) {
        return;
    }
    if (printer_blamed_ms_ && *printer_blamed_ms_ >= now_ms - silence_ms) {
        return;
    }
    if (stalled_drops_ == 0 || now_ms - first_drop_ms_ > kLinkStallWindowMs) {
        stalled_drops_ = 0;
        first_drop_ms_ = now_ms;
    }
    ++stalled_drops_;
    add_silences(current_, 1, now_ms);
}

WifiApSteering::Decision WifiApSteering::decide(const std::vector<Candidate>* seen, bool busy,
                                                int64_t now_ms) const {
    // Evidence gathered during a hold or while busy goes stale like any other. What asked for
    // the scan still holds when its result arrives.
    const int64_t slack = seen ? kScanRequestTtlMs : 0;
    const auto recent = std::count_if(stalls_ms_.begin(), stalls_ms_.end(), [&](int64_t t) {
        return now_ms - t <= kStallWindowMs + slack;
    });
    const bool wants_away =
        recent >= kStalls || (stalled_drops_ >= kLinkStallDrops &&
                              now_ms - first_drop_ms_ <= kLinkStallWindowMs + slack);
    if (!associated_ || !wants_away || busy || (hold_until_ms_ && now_ms < *hold_until_ms_)) {
        return {};
    }
    if (!seen) {
        return {Step::Scan, {}};
    }

    int floor = kMinRssi;
    for (const Candidate& c : *seen) {
        if (c.bssid == current_) {
            floor = std::max(floor, c.rssi - kMaxRssiLossDb);
        }
    }
    const Candidate* best = nullptr;
    int fewest = silences(current_, now_ms);
    for (const Candidate& c : *seen) {
        if (c.bssid == current_ || c.rssi < floor) {
            continue;
        }
        const int n = silences(c.bssid, now_ms);
        if (n < fewest || (best && n == fewest && c.rssi > best->rssi)) {
            fewest = n;
            best = &c;
        }
    }
    return best ? Decision{Step::Move, *best} : Decision{};
}

void WifiApSteering::settle(const Decision& decision, int64_t now_ms) {
    if (stalled_drops_ == 0 && stalls_ms_.empty()) {
        return; // the station joined another access point while the scan ran
    }
    stalled_drops_ = 0;
    stalls_ms_.clear();
    const bool clean = decision.step == Step::Move && !is_avoided(decision.target.bssid, now_ms);
    const bool quiet = hold_until_ms_ && now_ms - *hold_until_ms_ > kMaxHoldMs;
    if (clean || quiet) {
        next_hold_ms_ = kHoldMs;
    }
    hold_until_ms_ = now_ms + next_hold_ms_;
    if (!clean) {
        next_hold_ms_ = std::min(2 * next_hold_ms_, kMaxHoldMs);
    }
}

void WifiApSteering::scan_started(int64_t now_ms) {
    scan_requested_ms_ = now_ms;
}

bool WifiApSteering::take_scan_request(int64_t now_ms) {
    const bool answered = scan_requested_ms_ && now_ms - *scan_requested_ms_ <= kScanRequestTtlMs;
    scan_requested_ms_.reset();
    return answered;
}

std::optional<WifiApSteering::Candidate>
WifiApSteering::pick_initial(const std::vector<Candidate>& seen, int64_t now_ms) const {
    const bool any_avoided = std::any_of(history_.begin(), history_.end(), [&](const History& h) {
        return is_avoided(h.bssid, now_ms);
    });
    if (!any_avoided) {
        return std::nullopt;
    }
    int floor = kMinRssi;
    for (const Candidate& c : seen) {
        if (is_avoided(c.bssid, now_ms)) {
            floor = std::max(floor, c.rssi - kMaxRssiLossDb);
        }
    }
    std::optional<Candidate> best;
    for (const Candidate& c : seen) {
        if (is_avoided(c.bssid, now_ms) || c.rssi < floor) {
            continue;
        }
        if (!best || c.rssi > best->rssi) {
            best = c;
        }
    }
    return best;
}

std::string format_bssid(const WifiApSteering::Bssid& b) {
    char buf[18];
    std::snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4],
                  b[5]);
    return buf;
}

namespace {

int hex_digit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

// "aa:bb:cc:dd:ee:ff=N" with 1 <= N <= kApAvoidStarts.
std::optional<ApAvoidRecord> parse_ap_avoid_record(const std::string& entry) {
    constexpr size_t kBssidChars = 17;
    if (entry.size() < kBssidChars + 2 || entry[kBssidChars] != '=') {
        return std::nullopt;
    }
    ApAvoidRecord record;
    for (size_t i = 0; i < record.bssid.size(); ++i) {
        const size_t at = i * 3;
        const int hi = hex_digit(entry[at]);
        const int lo = hex_digit(entry[at + 1]);
        const bool separator_ok = i + 1 == record.bssid.size() || entry[at + 2] == ':';
        if (hi < 0 || lo < 0 || !separator_ok) {
            return std::nullopt;
        }
        record.bssid[i] = static_cast<uint8_t>(hi * 16 + lo);
    }
    const std::string count = entry.substr(kBssidChars + 1);
    if (count.size() > 2) {
        return std::nullopt;
    }
    int starts = 0;
    for (char c : count) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        starts = starts * 10 + (c - '0');
    }
    if (starts < 1 || starts > kApAvoidStarts) {
        return std::nullopt;
    }
    record.starts = starts;
    return record;
}

} // namespace

std::vector<ApAvoidRecord> parse_ap_avoid_records(const std::string& text) {
    std::vector<ApAvoidRecord> records;
    size_t begin = 0;
    while (begin <= text.size() && records.size() < kMaxApAvoidRecords) {
        size_t end = text.find(',', begin);
        if (end == std::string::npos) {
            end = text.size();
        }
        if (auto record = parse_ap_avoid_record(text.substr(begin, end - begin))) {
            records.push_back(*record);
        }
        begin = end + 1;
    }
    return records;
}

std::string format_ap_avoid_records(const std::vector<ApAvoidRecord>& records) {
    std::string text;
    for (const ApAvoidRecord& r : records) {
        if (!text.empty()) {
            text += ',';
        }
        text += format_bssid(r.bssid) + '=' + std::to_string(r.starts);
    }
    return text;
}

std::vector<ApAvoidRecord> remember_avoided_ap(std::vector<ApAvoidRecord> records,
                                               const WifiApSteering::Bssid& bssid) {
    records.erase(std::remove_if(records.begin(), records.end(),
                                 [&](const ApAvoidRecord& r) { return r.bssid == bssid; }),
                  records.end());
    records.insert(records.begin(), ApAvoidRecord{bssid, kApAvoidStarts});
    if (records.size() > kMaxApAvoidRecords) {
        records.resize(kMaxApAvoidRecords);
    }
    return records;
}

std::vector<ApAvoidRecord> age_ap_avoid_records(std::vector<ApAvoidRecord> records) {
    for (ApAvoidRecord& r : records) {
        --r.starts;
    }
    records.erase(std::remove_if(records.begin(), records.end(),
                                 [](const ApAvoidRecord& r) { return r.starts <= 0; }),
                  records.end());
    return records;
}

} // namespace helix
