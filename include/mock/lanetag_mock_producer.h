// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// lanetag-klipper's screen contract (lane-status-spec REFERENCE.md Part D §1) as a
// producer: the `lanetag_klipper` status object, the per-client screen lease and the
// endpoints a screen calls. The mock printer serves it under HELIX_MOCK_LANETAG, and
// the contract vectors replay against it. Time is handed in, never read.

#include <map>
#include <string>
#include <string_view>

#include "hv/json.hpp" // JSON_HPP_OK: json members held by value

namespace helix::mock {

class LanetagMockProducer {
  public:
    /// The client id whose lease wins over every other while it lasts.
    static constexpr const char* kNativeClient = "helixscreen-native";
    /// A lease the seed gives a client its `screen` names.
    static constexpr double kSeedLeaseS = 300.0;
    static constexpr double kMaxLeaseS = 3600.0;

    struct Reply {
        bool ok = true;
        nlohmann::json result = nlohmann::json::object();
        std::string error;
    };

    /// Four slots, lane1 to lane4, nothing pending and no lease.
    LanetagMockProducer();

    /// Replace the state with @p object's fields (a `lanetag_klipper` status object);
    /// a named `screen` holds a kSeedLeaseS lease from now.
    void seed(const nlohmann::json& object);

    /// Run @p endpoint ("screen", "assign", ...) with @p params, as the JSON-RPC
    /// method printer.lanetag_klipper.<endpoint> does.
    Reply call(std::string_view endpoint, const nlohmann::json& params);

    /// Move the producer's clock on by @p seconds; leases lapse with it.
    void advance(double seconds);

    /// A tag read: @p last becomes the pending scan, offered to every slot.
    void scan(const nlohmann::json& last);

    void set_pa_override(bool on) {
        pa_override_ = on;
    }

    /// The whole `lanetag_klipper` status object as it stands.
    [[nodiscard]] nlohmann::json status() const;

    /// Whether an assign wrote lane_data records since the last seed.
    [[nodiscard]] bool lane_data_written() const {
        return lane_data_written_;
    }

  private:
    struct Lease {
        double expires;
        long order;
    };

    [[nodiscard]] std::string screen() const;
    void drop_lapsed();
    void close_pending();

    double now_ = 0.0;
    long lease_count_ = 0;
    std::map<std::string, Lease> leases_;
    bool pending_ = false;
    nlohmann::json last_ = nullptr;
    nlohmann::json slots_ = nlohmann::json::array();
    bool pa_override_ = false;
    bool lane_data_written_ = false;
    int next_spool_id_ = 100;
};

} // namespace helix::mock
