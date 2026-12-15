// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Bondtech INDX mock hardware under --test (HELIX_MOCK_AMS=indx): the macro
// state Bondtech's upstream macros publish and the T<n> / CHANGE_TOOL /
// PARK_TOOL commands that change it (moonraker_client_mock_indx.cpp). Impl owns
// one and forwards its INDX entry points here. Only src/mock includes this
// header, so a change to it rebuilds the INDX mock and Impl's constructor, not
// every test of the mock.

#include "mock/moonraker_client_mock_impl.h"

#include <array>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: indx_published_ is held by value

// NAMESPACE_OK: a nested class of the global MoonrakerClientMock
struct MoonrakerClientMock::Impl::IndxRig {
    explicit IndxRig(Impl& owner) : owner_(owner) {}
    IndxRig(const IndxRig&) = delete;
    IndxRig& operator=(const IndxRig&) = delete;

    /// The mock whose status, timers and console these commands use.
    Impl& owner_;

    // The macro state Bondtech's upstream macros publish (save_variables and
    // gcode_macro variables), driven by T<n> / CHANGE_TOOL / PARK_TOOL.
    // Written from gcode_script(), read by the RPC handlers and the
    // simulation thread: all behind indx_mutex_.
    struct IndxMockState {
        int tool_count = 6;
        int active_tool = 0;
        int toolchange_count = 0;
        int seat_suspect = -1;
        int toolhead_state = 0; ///< 0 locked, 2 open
        bool docks_calibrated = true;
        std::vector<int> no_heat_tools{5};
        bool spool_macros = false;   ///< T<n> declares spool_id and sets the active spool
        bool kalico = false;         ///< [indx] in configfile only, not in the objects list
        bool unrecognized = false;   ///< CHANGE_TOOL missing
        bool refuse_unhomed = false; ///< A custom CHANGE_TOOL that refuses rather than homes
        /// The INDX Suite: publishes indx_api.screen, and TOOL_POSITIONS.docks_calibrated
        /// is its trust-the-config option, left off.
        bool screen_api = false;
        std::vector<int> spool_ids;      ///< Per tool, with spool_macros
        std::map<int, int> saved_spools; ///< save_variables t<n>_spool, from INDX_SET_SPOOL
        std::string mode = "normal";     ///< _TOOLCHANGE_VARS.mode
        /// Per tool: the X, Y, Z offset its calibration measured.
        std::vector<std::array<double, 3>> offsets;
        double global_z = -0.05; ///< save_variables global_z_offset
        /// Per tool, the Suite's record (indx_api.tools): material, empty for
        /// none, and color as six hex digits, empty for none. INDX_SET_MATERIAL writes it.
        std::vector<std::pair<std::string, std::string>> tool_records;
        /// A restart cut a tool change off: the tool on the head needs attention.
        bool change_cut = false;
        /// indx_api.stop, null for none.
        nlohmann::json stop;
        /// A pickup of this tool fails its seat check and stops INDX (Suite only); -1 none.
        int stop_on_pickup = -1;
    };
    mutable std::mutex indx_mutex_;
    IndxMockState indx_;
    /// The INDX frame last sent, so a change sends only what moved.
    nlohmann::json indx_published_;

    /// indx_api.screen for the Suite mode. Caller holds indx_mutex_.
    nlohmann::json indx_screen_json() const;
    /// Send the INDX objects when they differ from the last frame sent.
    void publish_indx_if_changed();
    /// Park the mounted tool, then pick up @p tool (none for -1) and heat it
    /// to @p target_c when it has a hotend: the end of every change macro.
    void run_indx_change(int tool, double target_c);

    // Impl's entry points, which forward here.
    void read_indx_knobs();
    void append_indx_objects(nlohmann::json& objects) const;
    nlohmann::json indx_config_sections() const;
    nlohmann::json indx_status_json() const;
    GcodeResult gcode_indx(const std::string& gcode);
};
