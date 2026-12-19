// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// lanetag-klipper's screen contract (lane-status-spec REFERENCE.md Part D §1) as a
// producer: the `lanetag_klipper` status object, the per-client screen lease, the
// endpoints a screen calls and, from contract 1.1, the local spool registry (REFERENCE.md
// Part D §1.5, SPEC.md §6.2) that lanetag-klipper owns. The mock printer serves it under
// HELIX_MOCK_LANETAG, and the contract vectors replay against it. Time is handed in,
// never read.

#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: json members held by value

namespace helix::mock {

class LanetagMockProducer {
  public:
    /// The client id whose lease wins over every other while it lasts.
    static constexpr const char* kNativeClient = "helixscreen-native";
    /// A lease the seed gives a client its `screen` names.
    static constexpr double kSeedLeaseS = 300.0;
    static constexpr double kMaxLeaseS = 3600.0;

    /// What `registry` says in the status (REFERENCE.md Part D §1.2).
    enum class RegistryMode { Off, Active, Spoolman, OtherOwner, Unavailable };

    /// The registry holds at most this many spools that are not archived.
    static constexpr int kMaxActiveSpools = 200;
    /// Past this many archived spools the longest unchanged is pruned.
    static constexpr int kMaxArchivedSpools = 100;
    /// Seconds one record takes to export to Spoolman.
    static constexpr double kExportStepS = 0.5;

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

    /// Replace the registry with @p db, the `local_spools` keys (`meta`, `lanes`,
    /// `spool_<id>`). The mode comes from `seed()`'s `registry` or set_registry_mode().
    void seed_registry(const nlohmann::json& db);

    void set_registry_mode(RegistryMode mode) {
        registry_mode_ = mode;
    }

    [[nodiscard]] RegistryMode registry_mode() const {
        return registry_mode_;
    }

    /// The `local_spools` keys as they stand.
    [[nodiscard]] const nlohmann::json& registry() const {
        return registry_;
    }

    /// A registry of six varied spools, two of them in lanes, for the mock printer.
    [[nodiscard]] static nlohmann::json demo_registry();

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

    // Registry (lanetag_mock_registry.cpp)
    [[nodiscard]] static bool is_registry_endpoint(std::string_view endpoint);
    Reply registry_call(std::string_view endpoint, const nlohmann::json& params);
    Reply assign_registry(const std::string& lane, Reply reply);
    Reply consumed_registry(const nlohmann::json& params, const std::string& uid);
    Reply create_registry_spool();
    Reply spool_set(const nlohmann::json& params);
    Reply export_spoolman(const nlohmann::json& params);
    Reply write(const nlohmann::json& params);
    [[nodiscard]] nlohmann::json spools_reply(const nlohmann::json& params) const;
    [[nodiscard]] std::string iso_now() const;
    [[nodiscard]] long revision() const;
    /// The id of the non-archived spool holding tag @p uid, "" for none.
    [[nodiscard]] std::string spool_with_tag(const std::string& uid) const;
    /// Raise `meta.revision`, log that spool @p id changed and stamp it `updated`.
    void bump(const std::string& id);
    void set_lane(const std::string& lane, const std::string& id);
    void link_tag(const std::string& uid, const std::string& format, const std::string& id);
    void drop_lane_entries(const std::string& id);
    void prune_archived(const std::string& keep);
    void step_export(double seconds);
    [[nodiscard]] int count_spools(bool archived) const;

    double now_ = 0.0;
    long lease_count_ = 0;
    std::map<std::string, Lease> leases_;
    bool pending_ = false;
    nlohmann::json last_ = nullptr;
    nlohmann::json slots_ = nlohmann::json::array();
    bool pa_override_ = false;
    bool lane_data_written_ = false;
    int next_spool_id_ = 100;

    bool slot_reader_ = false;
    bool slot_write_ = false;
    nlohmann::json write_ = nullptr;

    RegistryMode registry_mode_ = RegistryMode::Off;
    nlohmann::json registry_ = nlohmann::json::object();
    /// Each registry change as (revision, spool id; "" for a change to `lanes` alone).
    std::vector<std::pair<long, std::string>> changes_;
    /// The revision the change log starts after: an older `since` gets everything.
    long log_base_ = 0;
    nlohmann::json export_ = nullptr;
    std::vector<std::string> export_queue_;
    double export_clock_ = 0.0;
    int next_export_id_ = 1;
};

} // namespace helix::mock
