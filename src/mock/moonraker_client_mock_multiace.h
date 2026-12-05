// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// multiACE mock hardware under --test (HELIX_MOCK_AMS=multiace): the head
// routes, unit knobs and load state the engine-shaped `ace` frames report, and
// the ACE_* commands that change them (moonraker_client_mock_multiace.cpp). Impl
// owns one and forwards its multiACE entry points here. Only src/mock includes
// this header, so a change to it rebuilds the multiACE mock and Impl's
// constructor, not every test of the mock.

#include "mock/moonraker_client_mock_impl.h"

#include <array>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "hv/json.hpp"

// NAMESPACE_OK: a nested class of the global MoonrakerClientMock
struct MoonrakerClientMock::Impl::MultiAceRig {
    explicit MultiAceRig(Impl& owner) : owner_(owner) {}
    MultiAceRig(const MultiAceRig&) = delete;
    MultiAceRig& operator=(const MultiAceRig&) = delete;

    /// The mock whose status, timers and console these commands use.
    Impl& owner_;

    // HELIX_MOCK_AMS=multiace: pushes the U1's own objects plus a plain `ace`
    // so real discovery builds the PRODUCTION AmsBackendMultiAce and runs it
    // against the engine-shaped frames served here — try_create_mock()
    // declines this value, the same rule as the MedusaHC / IFS-module / CFS
    // modes. Pair with HELIX_MOCK_PRINTER=snapmaker_u1. HELIX_MOCK_MULTIACE_MODE
    // picks head|multi and HELIX_MOCK_MULTIACE_UNITS the connected unit count
    // (1-4); ACE_LOAD_HEAD / ACE_UNLOAD_HEAD answer by routing a head to its
    // bay (or clearing it) and walking the head's channel_state the way
    // multiACE's shadow filament_feed does.

    /// Routed bay per head ((ace idx, bay), none when the head is unloaded).
    std::array<std::pair<int, int>, 4> multiace_route_{{{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}}};
    /// The engine's swap phase word, walked while a routed load runs.
    std::string multiace_swap_phase_{"idle"};
    /// HELIX_MOCK_MULTIACE_UNITS, read once at start (1-4).
    int multiace_units_{1};
    /// HELIX_MOCK_MULTIACE_MODE, read once at start ("head" | "multi").
    std::string multiace_mode_{"head"};
    /// HELIX_MOCK_MULTIACE_KINDS, one engine `kind` per unit (v1, v2, ace2k,
    /// cfs); a unit past the list is a v1 ACE Pro.
    std::vector<std::string> multiace_kinds_;
    /// HELIX_MOCK_MULTIACE_FEEDER_HEADS: the heads switched to their own side
    /// feeder (head_feeder in head mode, head_manual in multi mode).
    std::array<bool, 4> multiace_side_feeder_{};
    /// Whether @p head is fed from the side feeder: switched to it, or in head
    /// mode past the unit count, since head mode wires one unit per head.
    /// Caller holds multiace_mutex_.
    [[nodiscard]] bool multiace_head_is_feeder(int head) const {
        return multiace_side_feeder_[static_cast<size_t>(head)] ||
               (multiace_mode_ != "multi" && head >= multiace_units_);
    }
    /// Per head: a load is running. Published as the engine's `head_loading` (1.99+).
    /// Guarded by multiace_mutex_.
    std::array<bool, 4> multiace_head_loading_{};
    /// False simulates an engine older than 1.99: no `head_loading` key in any frame.
    bool multiace_reports_head_loading_{true};
    /// Guards the fields above across the simulation and gcode threads.
    mutable std::mutex multiace_mutex_;

    // Impl's entry points, which forward here.
    bool apply_multiace_gcode(const std::string& gcode);
    void read_multiace_knobs();
    nlohmann::json multiace_status_json() const;
    nlohmann::json multiace_print_task_config_json() const;
};
