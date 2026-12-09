// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/**
 * @brief Decides when to move the station off an access point whose link keeps
 * stalling, on an SSID that several access points serve.
 *
 * A Moonraker connection that drops after a long silence points at the path
 * through the current access point, not at Moonraker: the association stays up
 * while nothing gets through. After kLinkStallDrops such drops on one access
 * point, the caller scans and pick_alternative() names the strongest other
 * access point for the SSID. The abandoned one is skipped for kAvoidMs only, so
 * an access point that recovers is used again. With no alternative the station
 * stays where it is and keeps reconnecting. Access points a previous run
 * abandoned (avoid_saved()) are skipped by both the first join and steering
 * for the whole run.
 *
 * Pure: the WiFi backend feeds it events and applies its answers.
 */
class WifiApSteering {
  public:
    using Bssid = std::array<uint8_t, 6>;

    struct Candidate {
        Bssid bssid{};
        int rssi = 0;
        int channel = 0; ///< 0 = unknown
    };

    /// A drop counts against the access point when nothing arrived for this long before it.
    static constexpr int64_t kLinkStallSilenceMs = 15'000;
    /// Stalled drops on one access point before leaving it.
    static constexpr int kLinkStallDrops = 3;
    /// The drops must fall within this window; an older first drop starts the count again.
    static constexpr int64_t kLinkStallWindowMs = 5 * 60'000;
    /// How long an abandoned access point is skipped.
    static constexpr int64_t kAvoidMs = 30 * 60'000;
    /// An alternative weaker than this is not worth moving to.
    static constexpr int kMinRssi = -85;
    /// An alternative may be at most this much weaker than the current access
    /// point. Stalls on the printer's side count too, so this keeps a run of
    /// printer restarts from moving a strong link to a marginal one.
    static constexpr int kMaxRssiLossDb = 10;
    /// A steering scan that has not completed within this long is abandoned.
    static constexpr int64_t kScanRequestTtlMs = 30'000;

    /// Skips @p saved for the rest of this run, at the first join and when
    /// steering picks an alternative. Replaces the previous saved set.
    void avoid_saved(const std::vector<Bssid>& saved);

    /// @return true when @p bssid is skipped at @p now_ms.
    bool is_avoided(const Bssid& bssid, int64_t now_ms) const;

    void on_associated(const Bssid& bssid);

    /// @return true when the current access point should be abandoned: scan and
    ///         call pick_alternative() with what the scan saw.
    bool on_link_drop(int64_t now_ms, int64_t silence_ms);

    /// The scan on_link_drop() asked for has started.
    void scan_started(int64_t now_ms);

    /// @return true when a completed scan answers a pending steering request,
    ///         which it then clears. Any other scan steers nothing.
    bool take_scan_request(int64_t now_ms);

    /// Marks the current access point avoided and returns the strongest other
    /// candidate that is not avoided, clears kMinRssi and is within
    /// kMaxRssiLossDb of the current access point when the scan saw it;
    /// nullopt means stay.
    std::optional<Bssid> pick_alternative(const std::vector<Candidate>& seen, int64_t now_ms);

    /// The access point to join at station start, from a scan of the SSID: with
    /// an access point avoided, the strongest candidate not avoided, held to the
    /// same kMinRssi and kMaxRssiLossDb limits against the strongest avoided one
    /// the scan saw. nullopt means join by signal: always with nothing avoided,
    /// and otherwise even when that lands on an avoided access point, which is
    /// still better than no network.
    std::optional<Candidate> pick_initial(const std::vector<Candidate>& seen, int64_t now_ms) const;

    int stalled_drops() const {
        return stalled_drops_;
    }
    const Bssid& current() const {
        return current_;
    }

  private:
    struct Avoided {
        Bssid bssid{};
        int64_t until_ms = 0;
    };

    Bssid current_{};
    bool associated_ = false;
    int stalled_drops_ = 0;
    int64_t first_drop_ms_ = 0;
    std::optional<int64_t> scan_requested_ms_;
    std::vector<Avoided> avoided_;
};

/// "aa:bb:cc:dd:ee:ff"
std::string format_bssid(const WifiApSteering::Bssid& bssid);

/**
 * @brief Access points steering abandoned, kept across restarts so the next
 * station start does not join one of them again by signal.
 *
 * Each record counts the station starts it still applies to. Starts, not
 * time: the panel has no clock before it reaches Moonraker. An access point
 * that recovers is joined again once its count runs out.
 */
struct ApAvoidRecord {
    WifiApSteering::Bssid bssid{};
    int starts = 0;

    bool operator==(const ApAvoidRecord& other) const {
        return bssid == other.bssid && starts == other.starts;
    }
};

/// Station starts an abandoned access point is skipped for.
constexpr int kApAvoidStarts = 10;
/// Records kept; remembering one more forgets the oldest.
constexpr size_t kMaxApAvoidRecords = 4;

/// "aa:bb:cc:dd:ee:ff=N,..." as stored. Malformed entries are skipped.
std::vector<ApAvoidRecord> parse_ap_avoid_records(const std::string& text);
std::string format_ap_avoid_records(const std::vector<ApAvoidRecord>& records);

/// @p records with @p bssid first at kApAvoidStarts, at most kMaxApAvoidRecords.
std::vector<ApAvoidRecord> remember_avoided_ap(std::vector<ApAvoidRecord> records,
                                               const WifiApSteering::Bssid& bssid);

/// What a station start leaves for the next one: every count one lower, spent
/// records dropped. The start itself avoids every record it was given.
std::vector<ApAvoidRecord> age_ap_avoid_records(std::vector<ApAvoidRecord> records);

} // namespace helix
