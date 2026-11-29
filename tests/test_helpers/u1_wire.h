// tests/test_helpers/u1_wire.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A Snapmaker U1 as its firmware reports it, for tests of what the UI does with
// one: status frames in the firmware's own shape, the real backend they drive,
// and what that backend sent back.
#pragma once

#include "ams_backend_snapmaker.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "test_helpers/backend_harness.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "hv/json.hpp"

namespace helix::test {

struct U1Head {
    const char* material;
    uint32_t rgb;
};

/// Four PLA spools in four distinct colors.
inline constexpr std::array<U1Head, 4> kU1FourPla{
    {{"PLA", 0x1E9E4A}, {"PLA", 0xC71585}, {"PLA", 0x19C3D6}, {"PLA", 0xF08000}}};

/// An idle U1: head 0 mounted and loaded to its nozzle, heads 1-3 parked with
/// their filament at the feeder, no print task configured. Each head's material
/// and color arrive in print_task_config, as the firmware reports an untagged
/// spool.
inline nlohmann::json u1_idle_frame(const std::array<U1Head, 4>& heads = kU1FourPla) {
    using nlohmann::json;
    auto extruder = [](const char* state, bool mounted) {
        return json{{"state", state},
                    {"park_pin", !mounted},
                    {"active_pin", mounted},
                    {"activating_move", false},
                    {"extruder_offset", json::array({0.0, 0.0, 0.0})}};
    };
    auto channel = [](const char* state) {
        return json{{"filament_detected", true},
                    {"channel_state", state},
                    {"channel_error", "ok"},
                    {"module_exist", true}};
    };
    json types = json::array();
    json colors = json::array();
    for (const U1Head& head : heads) {
        types.push_back(head.material);
        char rgba[9];
        std::snprintf(rgba, sizeof(rgba), "%06XFF", static_cast<unsigned>(head.rgb & 0xFFFFFF));
        colors.push_back(rgba);
    }
    json frame{
        {"toolhead", json{{"extruder", "extruder"}}},
        {"extruder", extruder("ACTIVE", true)},
        {"extruder1", extruder("PARKED", false)},
        {"extruder2", extruder("PARKED", false)},
        {"extruder3", extruder("PARKED", false)},
        {"filament_feed left",
         json{{"extruder0", channel("load_finish")}, {"extruder1", channel("preload_finish")}}},
        {"filament_feed right",
         json{{"extruder2", channel("preload_finish")}, {"extruder3", channel("preload_finish")}}},
        {"print_task_config", json{{"filament_exist", json::array({true, true, true, true})},
                                   {"filament_type", types},
                                   {"filament_color_rgba", colors},
                                   {"extruder_map_table", json::array({0, 1, 2, 3})},
                                   {"extruders_used", json::array({false, false, false, false})}}}};
    for (int i = 0; i < 4; ++i) {
        frame["filament_motion_sensor e" + std::to_string(i) + "_filament"] =
            json{{"enabled", true}, {"filament_detected", true}};
    }
    return frame;
}

/// A print task: logical tool i prints from head map[i]. @p used names the heads
/// the task prints from; all false is the firmware's own "no task configured".
/// The map is padded with head 0 to the firmware's 32 entries.
inline nlohmann::json make_task_routing(std::vector<int> map, std::vector<bool> used) {
    map.resize(32, 0);
    nlohmann::json map_arr = nlohmann::json::array();
    for (int head : map) {
        map_arr.push_back(head);
    }
    nlohmann::json used_arr = nlohmann::json::array();
    for (bool b : used) {
        used_arr.push_back(b);
    }
    return nlohmann::json{{"print_task_config", nlohmann::json{{"extruder_map_table", map_arr},
                                                               {"extruders_used", used_arr}}}};
}

/// A real U1 backend that AmsState owns, started and seeded with
/// u1_idle_frame(). AmsState's subjects are the caller's to initialize.
class RegisteredU1 : public RegisteredWired<AmsBackendSnapmaker> {
  public:
    explicit RegisteredU1(const nlohmann::json& frame = u1_idle_frame()) {
        (**this).fire_status(frame);
        helix::ui::UpdateQueue::instance().drain();
    }
};

/// A RegisteredU1 with AmsState's subjects brought up ahead of it and torn down
/// after it, as ScopedMockAms does for the mock.
class ScopedU1Ams {
    struct Subjects {
        Subjects() {
            AmsState::instance().init_subjects(true);
        }
        ~Subjects() {
            AmsState::instance().deinit_subjects();
        }
        Subjects(const Subjects&) = delete;
        Subjects& operator=(const Subjects&) = delete;
    };
    Subjects subjects_;

  public:
    RegisteredU1 u1;

    explicit ScopedU1Ams(const nlohmann::json& frame = u1_idle_frame()) : u1(frame) {}

    WiredBackend<AmsBackendSnapmaker>& backend() {
        return *u1;
    }
};

/// Every G-code script @p wire was asked to run, oldest first.
inline std::vector<std::string> sent_scripts(BackendHarness& wire) {
    std::vector<std::string> scripts;
    for (const auto& call : wire.fake_client().rpc_calls) {
        if (call.method == "printer.gcode.script" && call.params.contains("script") &&
            call.params["script"].is_string()) {
            scripts.push_back(call.params["script"].get<std::string>());
        }
    }
    return scripts;
}

} // namespace helix::test
