// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// An AFC rig under --test (HELIX_MOCK_AMS=afc and the multi-unit modes): the
// state AFC publishes for its units, lanes and extruders, and the commands that
// change it (moonraker_client_mock_afc.cpp). Impl owns one and forwards its AFC
// entry points here; the fields sit behind afc_mutex_. Only src/mock includes
// this header, so a change to the rig rebuilds the AFC mock and Impl's
// constructor, not every test of the mock.

#include "json_fwd.h"
#include "mock/moonraker_client_mock_impl.h"

#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace helix::mock {
/// The toolhead an AFC rig names outright: its sensors, distances and speeds, and whether
/// [AFC] cuts at the toolhead.
struct AfcToolhead {
    std::string tool_start;
    std::string tool_end; ///< "" = no post-gear sensor
    double tool_stn = 0.0;
    double tool_stn_unload = 0.0;
    double tool_load_speed = 0.0;
    double tool_unload_speed = 0.0;
    bool tool_cut = false;
};
} // namespace helix::mock

// NAMESPACE_OK: a nested class of the global MoonrakerClientMock
struct MoonrakerClientMock::Impl::AfcRig {
    explicit AfcRig(Impl& owner) : owner_(owner) {}
    AfcRig(const AfcRig&) = delete;
    AfcRig& operator=(const AfcRig&) = delete;

    /// The mock whose status, timers and console the rig's commands use.
    Impl& owner_;

    /// One unit of the rig init_afc_rig() chose, with the Klipper names AFC gives it.
    struct AfcUnit {
        std::string name;                ///< the unit's instance name
        std::string type;                ///< AFC.units' type token
        std::string object_prefix;       ///< the unit object's Klipper prefix
        std::string lane_prefix;         ///< the lanes' Klipper prefix
        std::string hub;                 ///< its hub's name
        bool hub_switch = false;         ///< the hub has a switch, `<hub>_Hub`
        bool has_buffer = false;         ///< a buffer named after the unit sits on its path
        double fault_distance_mm = -1.0; ///< the buffer's fault detection, off when negative
        double error_sensitivity = 0.0;
        std::string buffer_state;      ///< "" takes HELIX_MOCK_BUFFER_STATE
        double hub_bowden_mm = 1285.0; ///< its hub's afc_bowden_length
        double dist_hub_mm = 194.57;   ///< each lane's dist_hub
        /// The unit type's own lane class (`AFC_canvas_lane `), "" for none. A lane under
        /// one is also published as its `AFC_lane` and `AFC_stepper` aliases.
        std::string lane_class_prefix;
    };
    std::vector<AfcUnit> afc_units_;
    using AfcToolhead = helix::mock::AfcToolhead;
    /// Unset: the one-unit rigs' Box Turtle toolhead, or one toolboard per extruder.
    std::optional<AfcToolhead> afc_toolhead_;
    /// A one-unit rig (afc, afc_ace, ...): its extruder has a tool_end sensor and its
    /// ACE reads RFID tags.
    bool afc_one_unit_ = true;
    struct AfcLane {
        std::string lane;     ///< AFC's lane name
        int unit = 0;         ///< index into the rig's units
        std::string extruder; ///< the AFC_extruder the lane feeds
        bool direct = false;  ///< runs straight to its extruder, not through its unit's hub
        std::string name;     ///< filament_name, "" when unlinked
        std::string material;
        std::string color;
        int spool_id = 0;     ///< 0 = not linked
        double weight = -1.0; ///< < 0 = unknown
        int map = -1;         ///< T number, -1 = none
        std::vector<int>
            extra_tools;       ///< further T numbers the lane carries (multiple tool mapping)
        bool present = false;  ///< prep/load sensors see filament
        bool tooled = false;   ///< in its extruder's toolhead
        std::string vendor;    ///< spool_vendor, from SET_FILAMENT_INFO
        int extruder_temp = 0; ///< 0 = none, from AFC_SET_SPOOL_TEMP
        int bed_temp = 0;      ///< 0 = none
        int fault = 0; ///< 1 = ran out at its prep sensor, 2 = short of its load sensor, 3 = of
                       ///< the toolhead's post-gear
        bool staged = true; ///< present filament reaches the load sensor at the hub inlet
        /// How far LANE_MOVE has fed an empty lane of a unit with no prep switch. The load
        /// sensor reads filament once it reaches kFeedToLoadSensorMm.
        double fed_mm = 0.0;
        std::string status_word; ///< AFC's lane status while a scenario sets it; "" = derived
    };
    mutable std::mutex afc_mutex_;
    std::vector<AfcLane> afc_lanes_;
    int afc_loaded_ = -1; ///< lane index AFC.current_load names, -1 = none
    /// HELIX_MOCK_AMS_STATE=hubstrand: the hub sensor reads a strand no lane owns, and AFC
    /// refuses every load until it is cleared.
    bool afc_hub_strand_ = false;
    /// HELIX_MOCK_AMS_STATE=headstrand: the toolhead sensor reads filament no lane owns.
    bool afc_head_strand_ = false;
    /// HELIX_MOCK_AMS_STATE=hubjam: the next tool change unloads the loaded lane but leaves
    /// its tip in the hub, so the new lane's load is refused with "Hub not clear".
    bool afc_hub_jam_ = false;
    /// The lane whose strand afc_hub_strand_ is, -1 when no lane owns it.
    int afc_hub_strand_lane_ = -1;
    /// HELIX_MOCK_AFC_SLOW_MOVES: a load reaches the hub after 2 s and the toolhead after 10 s,
    /// an unload takes 10 s; off by default, so a move completes in 1.5 s.
    bool afc_move_at_hub_ = false;
    std::string afc_state_ = "Idle";
    /// One ACE unit of the rig, as AFC_ACE.py reports it: its own dryer and what the unit
    /// is doing. Indexed by the unit's place in the rig; a unit that is no ACE keeps the
    /// idle defaults and publishes none of it.
    struct AfcAceUnit {
        std::string dryer = "stop";
        int target_c = 0;
        int duration_min = 0;
        int remain_min = 0;
        std::string status = "ready"; ///< ace_status
        std::string action;           ///< ace_action, "" when idle
    };
    std::vector<AfcAceUnit> afc_ace_units_;
    /// Sets the ace_status/ace_action of @p lane's ACE unit: @p action ("feeding",
    /// "rollback", ...) on that lane's slot, or idle for an empty one. False when the lane
    /// is in no ACE unit.
    bool set_afc_ace_action(int lane, const std::string& action);
    /// set_afc_ace_action() without publishing; afc_mutex_ held.
    bool set_afc_ace_action_locked(int lane, const std::string& action);
    /// Replays what a lane's drive does on its own, timed after a V0's ACE, a step a second:
    /// `stage` a spool pushed into @p lane fed to the hub inlet, `eject` the lane's filament
    /// wound back off it, or (ACE only) `rollback` the firmware's periodic rewind of the slot.
    /// An ACE lane also publishes what its unit does; a lane motor's carries only its sensors
    /// and status. Each step is published.
    void afc_lane_replay(const std::string& kind, int lane);
    /// Publishes `state`, then after a beat the lane (-1 = none) at rest in the toolhead.
    void afc_move(int lane, const char* state);
    /// HELIX_MOCK_AMS_STATE=hubjam's tool change to @p lane: unload, strand left in the hub,
    /// the load refused.
    void afc_hub_jam_change(int lane);

    // Impl's AFC entry points, which forward here.
    void init_afc_rig(int lanes);
    void append_afc_rig_objects(nlohmann::json& objects) const;
    int afc_rig_extruder_count() const;
    nlohmann::json afc_rig_config_sections() const;
    nlohmann::json afc_rig_status_json() const;
    GcodeResult gcode_afc_rig(const std::string& gcode);
};
