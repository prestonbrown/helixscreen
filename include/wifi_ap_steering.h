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
 * stalling, on an SSID that several access points serve, and where to.
 *
 * A Moonraker connection that goes silent with requests waiting points at the
 * path through the current access point: the association stays up while little
 * gets through. Two patterns ask for a move: kStalls silences within
 * kStallWindowMs, or kLinkStallDrops connections that dropped after a long
 * silence within kLinkStallWindowMs. A silence during which the router answered
 * large pings through the same access point is the printer's and counts for
 * neither.
 *
 * Every counted silence also goes into the access point's history, which halves
 * every kHistoryHalfLifeMs. decide() ranks by history first and signal second,
 * since a strong signal can still lose most large packets. An access point with
 * history left is "avoided": joined only when nothing better answers. History
 * lives in memory; an access point a previous run abandoned (avoid_saved())
 * starts with enough of it to be avoided.
 *
 * After a move the station stays at least kHoldMs. When only access points with
 * history are left it settles on the least bad one, and each such answer doubles
 * the wait before the next scan, up to kMaxHoldMs. With a single access point
 * the answer is always to stay.
 *
 * Pure: the WiFi backend feeds it events and the time, and applies its answers.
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
    /// Silences on one access point before leaving it, and the window they must fall within.
    static constexpr int kStalls = 3;
    static constexpr int64_t kStallWindowMs = 3 * 60'000;
    /// Large pings sent to the router during a silence, and how many may be lost while the
    /// path through the access point still counts as good.
    static constexpr int kRouterPings = 10;
    static constexpr int kMaxGoodPathLosses = 1;
    /// An access point's history halves in this time.
    static constexpr int64_t kHistoryHalfLifeMs = 30 * 60'000;
    /// Shortest stay after a move, and the longest wait the doubling reaches.
    static constexpr int64_t kHoldMs = 10 * 60'000;
    static constexpr int64_t kMaxHoldMs = 16 * kHoldMs;
    /// An alternative weaker than this is not worth moving to.
    static constexpr int kMinRssi = -85;
    /// An alternative may be at most this much weaker than the current access
    /// point. Stalls on the printer's side can count too, so this keeps a run of
    /// printer restarts from moving a strong link to a marginal one.
    static constexpr int kMaxRssiLossDb = 10;
    /// A steering scan that has not completed within this long is abandoned.
    static constexpr int64_t kScanRequestTtlMs = 30'000;

    enum class Step {
        Stay,
        Scan, ///< look for other access points, then ask again with what was seen
        Move, ///< join Decision::target
    };
    struct Decision {
        Step step = Step::Stay;
        Candidate target{};
    };

    /// Gives @p saved the history of an access point abandoned at @p now_ms.
    void avoid_saved(const std::vector<Bssid>& saved, int64_t now_ms);

    /// @return true when @p bssid still has history at @p now_ms.
    bool is_avoided(const Bssid& bssid, int64_t now_ms) const;

    void on_associated(const Bssid& bssid);

    /// Nothing has arrived for a while with requests waiting. Report one silence once, with
    /// how many of kRouterPings the router answered meanwhile (0 when it was not asked).
    void on_stall(int64_t now_ms, int router_replies);

    /// The connection dropped @p silence_ms after the last byte arrived.
    void on_link_drop(int64_t now_ms, int64_t silence_ms);

    /// What to do now. @p seen is what a steering scan saw, null before one. @p busy holds
    /// the station where it is without forgetting why it wanted to leave.
    Decision decide(const std::vector<Candidate>* seen, bool busy, int64_t now_ms) const;

    /// The answer decide() gave for a completed scan is being applied: the counts start
    /// over and the next wait begins.
    void settle(const Decision& decision, int64_t now_ms);

    /// The scan decide() asked for has started.
    void scan_started(int64_t now_ms);

    /// @return true when a completed scan answers a pending steering request,
    ///         which it then clears. Any other scan steers nothing.
    bool take_scan_request(int64_t now_ms);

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
    int stalls() const {
        return static_cast<int>(stalls_ms_.size());
    }
    const Bssid& current() const {
        return current_;
    }

  private:
    struct History {
        Bssid bssid{};
        float silences = 0; ///< as of at_ms
        int64_t at_ms = 0;
    };

    int silences(const Bssid& bssid, int64_t now_ms) const;
    void add_silences(const Bssid& bssid, int count, int64_t now_ms);

    Bssid current_{};
    bool associated_ = false;
    int stalled_drops_ = 0;
    int64_t first_drop_ms_ = 0;
    std::vector<int64_t> stalls_ms_; ///< counted silences on current_, within kStallWindowMs
    std::optional<int64_t> printer_blamed_ms_;
    std::optional<int64_t> scan_requested_ms_;
    std::optional<int64_t> hold_until_ms_;
    int64_t next_hold_ms_ = kHoldMs;
    std::vector<History> history_;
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
