// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_status_field_adoption.cpp
 * @brief AFC status-object fields: `extruder_temp`, and `AFC.version`, which must stay
 *        inert until upstream ships it.
 *
 * AFC_lane.get_status() publishes `extruder_temp` from Spoolman's
 * `settings_extruder_temp`: the spool's one recommended print temperature. Writing it to
 * both ends of SlotInfo's nozzle pair makes the recommended preheat exactly that.
 *
 * `AFC.version` exists only on upstream DEV, so its absence must not clobber what the
 * database lookup found.
 */

#include "active_material_provider.h"
#include "ams_backend_afc.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "test_helpers/afc_test_access.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

namespace helix {

/// Drives the real status parser with no client, the way the fixture-contract
/// test does, and exposes the version member the readers under test write.
class AfcStatusFieldHelper : public AmsBackendAfc {
  public:
    // A message frame queues its toast decision for the main thread.
    ~AfcStatusFieldHelper() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    AfcStatusFieldHelper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> names{"lane1", "lane2"};
        AfcTestAccess::initialize_slots(*this, names);
    }

    void feed_lane(const json& data) {
        json params;
        params["AFC_stepper lane1"] = data;
        json notification;
        notification["params"] = json::array({params, 0.0});
        handle_status_update(notification);
    }

    void feed_afc(const json& data) {
        json params;
        params["AFC"] = data;
        json notification;
        notification["params"] = json::array({params, 0.0});
        handle_status_update(notification);
    }

    bool apply_db_version(const json& response) {
        return AfcTestAccess::apply_afc_version_response(*this, response);
    }

    std::string version() const {
        return AfcTestAccess::afc_version(*this);
    }
};
} // namespace helix

namespace {

/// The envelope Moonraker sends for server.database.get_item.
json db_envelope(const json& value) {
    return {{"jsonrpc", "2.0"},
            {"id", 1},
            {"result", {{"namespace", "afc-install"}, {"value", value}}}};
}

/// A clean AFC status object shaped like the live v1.1.0 capture — note it
/// carries no "version" key, because no released AFC emits one.
json pre_807_state() {
    return json{{"current_load", "lane1"},
                {"current_lane", nullptr},
                {"current_state", "Idle"},
                {"error_state", false},
                {"bypass_state", false},
                {"lanes", json::array({"lane1", "lane2"})},
                {"message", {{"message", ""}, {"type", ""}}}};
}

} // namespace

// #1149 — extruder_temp

TEST_CASE("AFC's per-lane extruder_temp is what the slot preheats to", "[ams][afc][1149]") {
    AfcStatusFieldHelper afc;

    // The DB value this must displace is not already 250.
    auto db = filament::find_material("PETG");
    REQUIRE(db.has_value());
    REQUIRE(db->nozzle_recommended() != 250);

    afc.feed_lane({{"material", "PETG"}, {"extruder_temp", 250.0}});
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 250);
    CHECK(afc.get_slot_info(0).nozzle_temp_max == 250);
    CHECK(build_active_material(afc.get_slot_info(0)).material_info.nozzle_recommended() == 250);

    // Status updates are deltas: an omitted key means unchanged.
    afc.feed_lane({{"weight", 812.5}});
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 250);
    CHECK(afc.get_slot_info(0).nozzle_temp_max == 250);

    afc.feed_lane({{"extruder_temp", 244.6}}); // rounds, not truncates
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 245);

    // AFC_spool.clear_values() sets it to None on eject.
    afc.feed_lane({{"extruder_temp", nullptr}});
    CHECK(afc.get_slot_info(0).nozzle_temp_min == 0);
    CHECK(afc.get_slot_info(0).nozzle_temp_max == 0);
}

// #1175 — AFC.version, which no released AFC publishes

TEST_CASE("AFC version survives frames without one and follows a frame that has it",
          "[ams][afc][1175]") {
    AfcStatusFieldHelper afc;
    // detect_afc_version() reads the afc-install database namespace.
    REQUIRE(afc.apply_db_version(db_envelope({{"version", "1.0.40"}})));
    REQUIRE(afc.version() == "1.0.40");

    afc.feed_afc(pre_807_state());
    CHECK(afc.version() == "1.0.40");

    // An empty string is upstream saying nothing, not saying "".
    json state = pre_807_state();
    state["version"] = "";
    afc.feed_afc(state);
    CHECK(afc.version() == "1.0.40");

    state["version"] = "1.2.1";
    afc.feed_afc(state);
    CHECK(afc.version() == "1.2.1");
}
