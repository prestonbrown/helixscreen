// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_boxturtle_multimap_labels.cpp
 * @brief A remapped tool keeps the lane_data record of the lane it LEFT off the lane it joined.
 *
 * Capture: AFC 1.3.1 with virtual tools (multiple_tool_mapping) on a Box Turtle "Turtle 1"
 * plus a toolchanger lane `e1`, six units, 23 lanes. AFC keys its lane_data namespace by
 * T(n), one record per mapped tool, so the record under "T0" describes whichever lane held
 * T0 when AFC wrote it. Lanes that map several tools leave keys no tracked lane claims
 * (T20, T9, T21), and those keep the payload parked for replay.
 *
 * At boot T0 sat on `e1` (Watts Kraken Black CF, ASA-CF, spool 29). At print start AFC
 * moved T0 to Turtle 1's lane2 (West3D Supernova Black, ASA, spool 70). The lane2 card,
 * its label and the mounted-tool card all read ASA-CF / spool 29 from then on.
 */

#include "ams_backend_afc.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "test_helpers/afc_test_access.h"

#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

nlohmann::json load_capture() {
    const std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string dir =
        pos != std::string::npos ? src.substr(0, pos) + "/tests/fixtures/" : "tests/fixtures/";
    const std::string path = dir + "afc_boxturtle_toolchanger_multimap.json";
    std::ifstream f(path);
    INFO("fixture missing or unreadable: " << path);
    REQUIRE(f.is_open());
    nlohmann::json j;
    f >> j;
    return j;
}

class AfcCaptureHelper : public AmsBackendAfc {
  public:
    AfcCaptureHelper() : AmsBackendAfc(nullptr, nullptr) {}
    // The frames queue main-thread work, which must run while the backend is alive.
    ~AfcCaptureHelper() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const nlohmann::json& status) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({status, 0.0});
        handle_status_update(notification);
    }

    void lane_data(const nlohmann::json& value) {
        nlohmann::json response;
        response["result"]["namespace"] = "lane_data";
        response["result"]["value"] = value;
        REQUIRE(AfcTestAccess::apply_lane_data_response(*this, response));
    }
};

const SlotInfo* find_slot(const AmsSystemInfo& info, const std::string& unit_name, int index) {
    for (const auto& unit : info.units) {
        if (unit.name == unit_name && index < static_cast<int>(unit.slots.size()))
            return &unit.slots[static_cast<size_t>(index)];
    }
    return nullptr;
}

/// The capture as it stood at boot, before AFC moved T0 from e1 to lane2: lane2 maps
/// T2 and T20 (the backend's own boot log says so), e1 holds T0, and lane_data's T0
/// record is e1's.
struct BootState {
    nlohmann::json status;
    nlohmann::json lane_data;
};

BootState boot_state(const nlohmann::json& cap) {
    BootState boot{cap["status"], cap["lane_data"]};
    boot.status["AFC_stepper lane2"]["map"] = {"T2", "T20"};
    boot.status["AFC_stepper lane2"]["current_map"] = "T2";
    boot.status["AFC_lane e1"]["map"] = {"T0"};
    boot.status["AFC_lane e1"]["current_map"] = "T0";

    const auto& e1 = cap["status"]["AFC_lane e1"];
    auto& t0 = boot.lane_data["T0"];
    t0["material"] = e1["material"];
    t0["vendor_name"] = e1["spool_vendor"];
    t0["name"] = e1["filament_name"];
    t0["color"] = e1["color"];
    t0["colors"] = nlohmann::json::array({e1["color"]});
    t0["spool_id"] = e1["spool_id"];
    t0["weight"] = e1["weight"];
    return boot;
}

/// The print-start remap: only the two lanes whose maps changed, as a delta.
nlohmann::json remap_delta() {
    nlohmann::json delta;
    delta["AFC_stepper lane2"]["map"] = {"T2", "T20", "T0"};
    delta["AFC_stepper lane2"]["current_map"] = "T0";
    delta["AFC_lane e1"]["map"] = nlohmann::json::array();
    delta["AFC_lane e1"]["current_map"] = "";
    return delta;
}

} // namespace

TEST_CASE("AFC virtual tools: a tool moving lanes does not carry its old lane's lane_data along",
          "[ams][afc][lane_data][virtual_tools]") {
    const auto cap = load_capture();
    const auto boot = boot_state(cap);

    PrinterDiscovery discovery;
    discovery.parse_objects(cap["object_list"]);
    AfcCaptureHelper afc;
    afc.set_discovery(discovery);
    // start() builds the registry from discovery before the subscription's first frame.
    AfcTestAccess::initialize_slots(afc, discovery.afc_lane_names());

    // The DB query and the subscription race at startup; either may land first.
    SECTION("lane_data answered before the first status frame") {
        afc.lane_data(boot.lane_data);
        afc.feed(boot.status);
    }
    SECTION("lane_data answered after the first status frame") {
        afc.feed(boot.status);
        afc.lane_data(boot.lane_data);
    }

    const AmsSystemInfo at_boot = afc.get_system_info();
    const SlotInfo* booted = find_slot(at_boot, "Box_Turtle Turtle_1", 1);
    REQUIRE(booted != nullptr);
    REQUIRE(booted->spoolman_id == 70); // precondition: boot state reads right

    afc.feed(remap_delta());

    const AmsSystemInfo info = afc.get_system_info();

    // Turtle 1 as AFC reports it in the capture, lane by lane.
    struct Expect {
        const char* material;
        int spool;
        int tool;
    };
    const Expect turtle[] = {{"ASA", 73, 16}, {"ASA", 70, 0}, {"PLA", 12, 4}, {"", 0, 10}};
    for (int i = 0; i < 4; ++i) {
        const SlotInfo* slot = find_slot(info, "Box_Turtle Turtle_1", i);
        REQUIRE(slot != nullptr);
        INFO("Turtle 1 lane index " << i);
        CHECK(slot->material == turtle[i].material);
        CHECK(slot->spoolman_id == turtle[i].spool);
        CHECK(slot->mapped_tool == turtle[i].tool);
    }

    const SlotInfo* e1 = find_slot(info, "Toolchanger Tools", 0);
    REQUIRE(e1 != nullptr);
    CHECK(e1->material == "ASA-CF");
    CHECK(e1->spoolman_id == 29);
}
