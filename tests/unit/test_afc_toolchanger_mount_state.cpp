// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_toolchanger_mount_state.cpp
 * @brief AFC multi-unit toolchanger state derivation (#1229).
 *
 * Drives the real backend with a scrubbed capture from a Voron 2.4 StealthChanger
 * running AFC 1.2.1 — three heterogeneous units (HTLF selector, OpenAMS, AFC
 * Toolchanger), 10 lanes, 6 extruders, 5 Klipper tool objects. Nothing else in
 * tests/fixtures/ resembles it: the existing AFC fixtures are a single Box Turtle
 * with one unit, four lanes and one extruder, which is why none of the defects in
 * #1229 were caught.
 *
 * The machine was idle at capture. AFC.current_lane and current_load are both
 * null, toolchanger.tool is null with tool_number -1, every AFC_extruder reports
 * on_shuttle false, and Klipper's own log line reads "Tool unselected". Nothing
 * was mounted. One lane (lane1, ASA) held filament in a *parked* toolhead and one
 * (lane5, ABS) was staged at its hub — neither of which makes a tool current.
 *
 * The fixture carries objects/list as well as the status blob, because slot
 * indices are assigned from lane discovery order and a status-only capture cannot
 * reproduce a slot-numbering defect.
 */

#include "ui_bypass_spool_widget.h"

#include "ams_backend_afc.h"
#include "ams_bypass_policy.h"
#include "ams_types.h"
#include "settings_manager.h"

#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Resolve tests/fixtures/ from __FILE__ so the test does not depend on cwd.
std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/";
    }
    return "tests/fixtures/";
}

nlohmann::json load_fixture(const std::string& name) {
    const std::string path = fixture_dir() + name;
    std::ifstream f(path);
    INFO("fixture missing or unreadable: " << path);
    REQUIRE(f.is_open());
    nlohmann::json j;
    f >> j;
    return j;
}

/// Drives AmsBackendAfc the way production does: discovery first (which fixes the
/// slot ordering), then a status frame.
class AfcToolchangerHelper : public AmsBackendAfc {
  public:
    AfcToolchangerHelper() : AmsBackendAfc(nullptr, nullptr) {}

    /// Mirror PrinterDiscovery: walk objects/list in order, in the same order the
    /// real discovery does (printer_discovery.h:351).
    void discover(const nlohmann::json& object_list) {
        for (const auto& entry : object_list) {
            const std::string name = entry.get<std::string>();
            if (name.rfind("AFC_lane ", 0) == 0) {
                lane_names_.push_back(name.substr(9));
            } else if (name.rfind("AFC_hub ", 0) == 0) {
                hub_names_seen_.push_back(name.substr(8));
            }
        }
        // Only the discovery half. The backend initializes its own slots on the
        // first status frame (ams_backend_afc.cpp:1872, :2892) — going through
        // that path rather than calling initialize_slots() directly keeps the
        // slot ordering whatever production would actually produce, which is the
        // entire point of the exercise.
        set_discovered_lanes(lane_names_, hub_names_seen_);
    }

    void feed(const nlohmann::json& params_inner) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params_inner, 0.0});
        handle_status_update(notification);
    }

    /// A real subscription delivers many frames. The first one is what creates
    /// the slots, and per-lane data parsed during that same frame lands before
    /// the slots exist — so a single frame leaves every slot blank and any
    /// assertion about elected state passes vacuously. Feed until the lane data
    /// has actually populated.
    void feed_until_settled(const nlohmann::json& params_inner, int frames = 3) {
        for (int i = 0; i < frames; ++i) {
            feed(params_inner);
        }
    }

  private:
    std::vector<std::string> lane_names_;
    std::vector<std::string> hub_names_seen_;
};

/// The capture has exactly two lanes carrying filament. If neither shows up in
/// the derived slots, the lane data never reached them and every assertion about
/// elected state below would pass vacuously.
void require_lane_data_landed(const AmsSystemInfo& info) {
    bool saw_asa = false;
    bool saw_abs = false;
    for (int g = 0; g < info.total_slots; ++g) {
        const SlotInfo* s = info.get_slot_global(g);
        if (s == nullptr) {
            continue;
        }
        if (s->spoolman_id == 66 || s->material == "ASA") {
            saw_asa = true;
        }
        if (s->spoolman_id == 53 || s->material == "ABS") {
            saw_abs = true;
        }
    }
    INFO("lane1 (ASA, spool 66) never reached a slot — the harness is not exercising "
         "the parse path and any state assertion would be vacuous");
    REQUIRE(saw_asa);
    INFO("lane5 (ABS, spool 53) never reached a slot — same problem");
    REQUIRE(saw_abs);
}

} // namespace

// Which lane and tool are current. Klipper's toolchanger numbers the HEADS (tool
// T2 is extruder2); AFC numbers its LANES (lane4 maps to T4, AFC's T2 is the
// extruder4 lane). lane1 (ASA) sits on `extruder` as global slot 0.
TEST_CASE("AFC toolchanger: what is mounted decides the current lane and tool",
          "[ams][afc][1229][2158][toolchanger]") {
    using Edit = void (*)(nlohmann::json&);
    const Edit none = [](nlohmann::json&) {};
    const Edit no_klipper_toolchanger = [](nlohmann::json& s) {
        s.erase("toolchanger");
        for (const char* t : {"tool T0", "tool T1", "tool T2", "tool T3", "tool T4"}) {
            s.erase(t);
        }
    };
    // Older AFC omits on_shuttle entirely.
    const Edit no_on_shuttle = [](nlohmann::json& s) {
        for (auto& item : s.items()) {
            if (item.key().rfind("AFC_extruder ", 0) == 0) {
                item.value().erase("on_shuttle");
            }
        }
    };
    const Edit mount_extruder = [](nlohmann::json& s) {
        s["AFC_extruder extruder"]["on_shuttle"] = true;
    };
    constexpr int kUnchecked = -2;
    struct Row {
        const char* name;
        Edit base;  ///< applied to the captured frame
        Edit mount; ///< applied on top of it
        /// true: the first frame of a connection is the mounted one. false: it
        /// arrives after the idle one, and the tool is then dropped again.
        bool fresh;
        int slot;
        int tool;
    };
    const Row rows[] = {
        {"idle machine", none, none, true, -1, -1},
        {"mounted then dropped", none, mount_extruder, false, 0, kUnchecked},
        // AFC maps T0 to the extruder5 lane, global slot 5.
        {"Klipper's toolchanger without on_shuttle", no_on_shuttle,
         [](nlohmann::json& s) {
             s["toolchanger"]["tool_number"] = 0;
             s["toolchanger"]["tool"] = "tool T0";
         },
         false, 5, 0},
        {"no toolchanger object, empty carriage", no_klipper_toolchanger, none, true, -1,
         kUnchecked},
        {"on_shuttle alone", no_klipper_toolchanger, mount_extruder, true, 0, kUnchecked},
        {"head named by its seated lane", none,
         [](nlohmann::json& s) {
             s["AFC_extruder extruder2"]["on_shuttle"] = true;
             s["AFC_extruder extruder2"]["lane_loaded"] = "lane4";
             s["AFC"]["current_load"] = "lane4";
             s["toolchanger"]["tool_number"] = 2;
             s["toolchanger"]["tool"] = "tool T2";
         },
         true, kUnchecked, 4},
        // Its lanes carry T6 and T4: the lowest, never Klipper's head number.
        {"empty mounted head", none,
         [](nlohmann::json& s) {
             s["AFC_extruder extruder2"]["on_shuttle"] = true;
             s["toolchanger"]["tool_number"] = 2;
             s["toolchanger"]["tool"] = "tool T2";
         },
         true, -1, 4},
        {"a mounted head no lane feeds", none,
         [](nlohmann::json& s) {
             s["AFC_lane lane2"]["extruder"] = "extruder"; // extruder1's only lane
             s["AFC_extruder extruder1"]["on_shuttle"] = true;
             s["toolchanger"]["tool_number"] = 1;
             s["toolchanger"]["tool"] = "tool T1";
         },
         true, kUnchecked, -1},
    };
    const auto fixture = load_fixture("afc_toolchanger_multiunit.json");
    for (const Row& row : rows) {
        INFO(row.name);
        nlohmann::json base = fixture["status"];
        row.base(base);
        nlohmann::json mounted = base;
        row.mount(mounted);

        AfcToolchangerHelper afc;
        afc.discover(fixture["object_list"]);
        if (row.fresh) {
            afc.feed_until_settled(mounted);
        } else {
            afc.feed_until_settled(base);
            afc.feed(mounted);
        }

        const AmsSystemInfo info = afc.get_system_info();
        require_lane_data_landed(info);
        if (row.slot != kUnchecked) {
            CHECK(info.current_slot == row.slot);
        }
        if (row.tool != kUnchecked) {
            CHECK(info.current_tool == row.tool);
        }
        if (row.slot == -1) {
            CHECK_FALSE(info.filament_loaded);
        }
        if (!row.fresh) {
            afc.feed(base);
            const AmsSystemInfo dropped = afc.get_system_info();
            CHECK(dropped.current_slot == -1);
            CHECK(dropped.current_tool == -1);
            CHECK_FALSE(dropped.filament_loaded);
        }
    }
}

// AFC publishes a virtual bypass whether or not one is wired, so its node shows
// only while engaged or on request. Another backend's bypass is a real position.
TEST_CASE("Bypass node visibility rule", "[ams][afc][1229][toolchanger][bypass]") {
    struct Row {
        bool supported, active, is_virtual, always_show, visible;
    };
    const Row rows[] = {
        {false, true, true, true, false},  {false, false, false, false, false},
        {true, false, true, false, false}, {true, false, true, true, true},
        {true, true, true, false, true},   {true, false, false, false, true},
    };
    for (const Row& r : rows) {
        CAPTURE(r.supported, r.active, r.is_virtual, r.always_show);
        CHECK(helix::ui::bypass_node_visible(r.supported, r.active, r.is_virtual, r.always_show) ==
              r.visible);
    }
}

// Happy Hare defaults has_bypass to 0 for mmu_vendor "Other" (a Qidi Box), so the
// user can override that report. A toolhead-per-lane system or a box-less one
// has no bypass to reach, so the override is neither offered nor honored.
TEST_CASE("Bypass override: where it is offered and what it turns on", "[ams][bypass][override]") {
    struct Row {
        const char* name;
        AmsType type;
        bool reports, external_only;
        bool offered, available_without, available_with;
    };
    const Row rows[] = {
        {"U1", AmsType::SNAPMAKER, false, false, false, false, false},
        {"CFS with no box", AmsType::CFS, false, true, false, false, false},
        {"Happy Hare reporting none", AmsType::HAPPY_HARE, false, false, true, false, true},
        {"Happy Hare reporting one", AmsType::HAPPY_HARE, true, false, false, true, true},
    };
    REQUIRE_FALSE(SettingsManager::instance().get_ams_force_bypass_controls());
    for (const Row& row : rows) {
        INFO(row.name);
        AmsSystemInfo info;
        info.type = row.type;
        info.supports_bypass = row.reports;
        info.external_spool_only = row.external_only;
        CHECK(helix::bypass_override_offered(info) == row.offered);
        CHECK(helix::bypass_available_for(info) == row.available_without);
        SettingsManager::instance().set_ams_force_bypass_controls(true);
        CHECK(helix::bypass_available_for(info) == row.available_with);
        SettingsManager::instance().set_ams_force_bypass_controls(false);
    }
}

TEST_CASE("AFC toolchanger: the captured machine hides its bypass node",
          "[ams][afc][1229][toolchanger][bypass]") {
    auto fixture = load_fixture("afc_toolchanger_multiunit.json");
    AfcToolchangerHelper afc;
    afc.discover(fixture["object_list"]);
    afc.feed_until_settled(fixture["status"]);

    // Bypass is off in the capture, and the backend still advertises support
    // because AFC's virtual_bypass sensor exists. No bypass node may be drawn then.
    REQUIRE_FALSE(afc.is_bypass_active());
    REQUIRE(afc.get_system_info().supports_bypass);
    REQUIRE(afc.bypass_is_virtual());

    INFO("the bypass node was drawn on a machine with bypass disengaged");
    CHECK_FALSE(helix::ui::bypass_node_visible_for(&afc));

    // Engaging bypass brings it back with no setting change.
    nlohmann::json engaged = fixture["status"];
    engaged["AFC"]["bypass_state"] = true;
    afc.feed(engaged);
    REQUIRE(afc.is_bypass_active());
    CHECK(helix::ui::bypass_node_visible_for(&afc));

    // No backend attached: nothing to draw.
    CHECK_FALSE(helix::ui::bypass_node_visible_for(nullptr));
}

TEST_CASE("AFC toolchanger: a lane with unknown routing does not split its unit",
          "[ams][afc][1229][toolchanger][topology]") {
    auto fixture = load_fixture("afc_toolchanger_multiunit.json");

    AfcToolchangerHelper afc;
    afc.discover(fixture["object_list"]);

    // Moonraker sends deltas, and nlohmann orders object keys so that unit
    // objects ("AFC_OpenAMS AMS_1") sort before per-lane ones ("AFC_lane …") —
    // uppercase precedes lowercase. A frame can therefore describe a unit while
    // some of its lanes have never been parsed. Dropping lane8 reproduces that
    // window deterministically.
    nlohmann::json partial = fixture["status"];
    partial.erase("AFC_lane lane8");
    REQUIRE_FALSE(partial.contains("AFC_lane lane8"));
    afc.feed_until_settled(partial);

    const AmsSystemInfo info = afc.get_system_info();

    int ams_index = -1;
    for (size_t i = 0; i < info.units.size(); ++i) {
        if (info.units[i].name.find("AMS_1") != std::string::npos) {
            ams_index = static_cast<int>(i);
        }
    }
    REQUIRE(ams_index >= 0);

    // Every AMS_1 lane is hub-routed in the capture. Three are known here and one
    // is unknown; counting the unknown as `direct` is what tipped this unit into
    // MIXED and drew a lane straight into a toolhead of its own.
    INFO("unknown lane routing was counted as direct and split the unit");
    CHECK(afc.get_unit_topology(ams_index) == PathTopology::HUB);
}
