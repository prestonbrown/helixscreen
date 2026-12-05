// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// ACEPRO mock hardware under --test (HELIX_MOCK_AMS=ace): the manager and one
// ACE Pro unit the driver publishes, and the ACE_* commands that change them
// (moonraker_client_mock_ace.cpp). Impl owns one and forwards its ACE entry
// points here. Only src/mock includes this header, so a change to it rebuilds
// the ACE mock and Impl's constructor, not every test of the mock.

#include "mock/moonraker_client_mock_impl.h"

#include <array>
#include <mutex>
#include <string>

#include "hv/json.hpp"

// NAMESPACE_OK: a nested class of the global MoonrakerClientMock
struct MoonrakerClientMock::Impl::AceProUnit {
    explicit AceProUnit(Impl& owner) : owner_(owner) {}
    AceProUnit(const AceProUnit&) = delete;
    AceProUnit& operator=(const AceProUnit&) = delete;

    /// The mock whose status, timers and console these commands use.
    Impl& owner_;

    // HELIX_MOCK_AMS=ace: the manager and one unit in the #1069 capture's shape,
    // so real discovery builds the production AmsBackendAce on its object path.
    /// One slot of the unit's inventory, as `ace_instance_0.slots[]` states it.
    struct AceMockSlot {
        std::string status;
        std::array<int, 3> color;
        std::string material;
        int temp;
    };
    /// The manager's seat and swap target, its two path sensors, the unit's
    /// inventory, feed assist and dryer. Guarded by ace_mutex_.
    int ace_current_index_{0};
    int ace_target_index_{-1};
    bool ace_rdm_sensor_{true};
    bool ace_toolhead_sensor_{true};
    int ace_feed_assist_slot_{0};
    std::array<AceMockSlot, 4> ace_slots_{};
    std::string ace_dryer_status_{"stop"};
    int ace_dryer_target_{0};
    int ace_dryer_duration_min_{0};
    double ace_dryer_remain_s_{0.0};
    double ace_unit_temp_{34.0};
    mutable std::mutex ace_mutex_;
    /// Caller holds ace_mutex_.
    [[nodiscard]] nlohmann::json ace_manager_json_locked() const;
    [[nodiscard]] nlohmann::json ace_instance_json_locked() const;

    // Impl's entry points, which forward here.
    void init_ace();
    void service_ace_dryer(double dt_s);
    nlohmann::json ace_status_json() const;
    GcodeResult gcode_ace(const std::string& gcode);
};
