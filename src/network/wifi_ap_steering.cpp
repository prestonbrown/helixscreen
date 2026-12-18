// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_ap_steering.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace helix {

void WifiApSteering::avoid_saved(const std::vector<Bssid>& saved) {
    avoided_.erase(std::remove_if(avoided_.begin(), avoided_.end(),
                                  [](const Avoided& a) { return a.until_ms == INT64_MAX; }),
                   avoided_.end());
    for (const Bssid& b : saved) {
        avoided_.push_back({b, INT64_MAX});
    }
}

bool WifiApSteering::is_avoided(const Bssid& bssid, int64_t now_ms) const {
    return std::any_of(avoided_.begin(), avoided_.end(),
                       [&](const Avoided& a) { return a.bssid == bssid && a.until_ms > now_ms; });
}

void WifiApSteering::on_associated(const Bssid& bssid) {
    if (!associated_ || bssid != current_) {
        stalled_drops_ = 0;
    }
    current_ = bssid;
    associated_ = true;
}

bool WifiApSteering::on_link_drop(int64_t now_ms, int64_t silence_ms) {
    if (!associated_ || silence_ms < kLinkStallSilenceMs) {
        return false;
    }
    if (stalled_drops_ == 0 || now_ms - first_drop_ms_ > kLinkStallWindowMs) {
        stalled_drops_ = 0;
        first_drop_ms_ = now_ms;
    }
    return ++stalled_drops_ >= kLinkStallDrops;
}

void WifiApSteering::scan_started(int64_t now_ms) {
    scan_requested_ms_ = now_ms;
}

bool WifiApSteering::take_scan_request(int64_t now_ms) {
    const bool answered = scan_requested_ms_ && now_ms - *scan_requested_ms_ <= kScanRequestTtlMs;
    scan_requested_ms_.reset();
    return answered;
}

std::optional<WifiApSteering::Bssid>
WifiApSteering::pick_alternative(const std::vector<Candidate>& seen, int64_t now_ms) {
    stalled_drops_ = 0;
    avoided_.erase(std::remove_if(avoided_.begin(), avoided_.end(),
                                  [&](const Avoided& a) { return a.until_ms <= now_ms; }),
                   avoided_.end());
    avoided_.push_back({current_, now_ms + kAvoidMs});

    int floor = kMinRssi;
    for (const Candidate& c : seen) {
        if (c.bssid == current_) {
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
    if (!best) {
        return std::nullopt;
    }
    return best->bssid;
}

std::optional<WifiApSteering::Candidate>
WifiApSteering::pick_initial(const std::vector<Candidate>& seen, int64_t now_ms) const {
    const bool any_avoided = std::any_of(avoided_.begin(), avoided_.end(),
                                         [&](const Avoided& a) { return a.until_ms > now_ms; });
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
