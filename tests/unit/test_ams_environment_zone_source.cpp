// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_environment_zone.h"
#include "ams_types.h"
#include "test_helpers/happy_hare_zone_rig.h"

#include <map>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

namespace {

/// AFC has no per-gate heater lists, so it exercises the generic default.
class ZoneSourceHelper : public AmsBackendAfc {
  public:
    ZoneSourceHelper() : AmsBackendAfc(nullptr, nullptr) {}

    AmsSystemInfo& mutable_info() {
        return system_info_;
    }

    void set_dryer(int unit, DryerInfo d) {
        dryers_[unit] = d;
    }

    DryerInfo get_dryer_info(int unit = 0) const override {
        auto it = dryers_.find(unit);
        return it == dryers_.end() ? DryerInfo{} : it->second;
    }
    AmsError start_drying(float, int, int, int) override {
        return AmsErrorHelper::success();
    }
    AmsError stop_drying(int) override {
        return AmsErrorHelper::success();
    }

    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }

  private:
    std::map<int, DryerInfo> dryers_;
};

/// A unit with @p slot_count lanes starting at @p first_global.
AmsUnit make_unit(int index, const std::string& name, int slot_count, int first_global) {
    AmsUnit u;
    u.unit_index = index;
    u.name = name;
    u.slot_count = slot_count;
    u.first_slot_global_index = first_global;
    for (int i = 0; i < slot_count; ++i) {
        SlotInfo s;
        s.slot_index = i;
        u.slots.push_back(s);
    }
    return u;
}

} // namespace

TEST_CASE("A unit-level sensor makes the whole unit one zone", "[ams][zones][source]") {
    ZoneSourceHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "AFC";
    info.units = {make_unit(0, "Box_Turtle_1", 4, 0)};
    info.units[0].environment =
        EnvironmentData{.temperature_c = 24.5f, .humidity_pct = 42.0f, .has_humidity = true};

    const auto zones = backend.get_environment_zones();

    REQUIRE(zones.size() == 1);
    CHECK(zones[0].gates == std::vector<int>{0, 1, 2, 3});
    CHECK(zones[0].unit_index == 0);
    CHECK(zones[0].env.humidity_pct == Catch::Approx(42.0f));
    CHECK_FALSE(zones[0].dryer.supported);
}

TEST_CASE("Per-lane sensors make one zone per lane that has one", "[ams][zones][source]") {
    ZoneSourceHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "AFC";
    // Second unit so the global gate offset is exercised: slot_index is unit-relative,
    // the zone's gates are global. The middle lane has no sensor.
    info.units = {make_unit(0, "Box_Turtle_1", 2, 0), make_unit(1, "EMU", 3, 2)};
    for (size_t lane : {0, 2}) {
        info.units[1].slots[lane].environment =
            EnvironmentData{.temperature_c = 23.0f, .humidity_pct = 31.0f, .has_humidity = true};
    }

    const auto zones = backend.get_environment_zones(1);

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].gates == std::vector<int>{2});
    CHECK(zones[1].gates == std::vector<int>{4});
    CHECK(zones[0].unit_index == 1);
}

TEST_CASE("A dryer with no sensor still makes a zone", "[ams][zones][source]") {
    ZoneSourceHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "Happy Hare";
    info.units = {make_unit(0, "MMU", 4, 0)};
    DryerInfo d;
    d.supported = true;
    d.active = true;
    backend.set_dryer(0, d);

    const auto zones = backend.get_environment_zones();

    REQUIRE(zones.size() == 1);
    CHECK(zones[0].dryer.supported);
    CHECK(zones[0].state == ZoneDryingState::Active);
}

TEST_CASE("Scoping to a unit drops the others", "[ams][zones][source]") {
    ZoneSourceHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "AFC";
    info.units = {make_unit(0, "A", 2, 0), make_unit(1, "B", 2, 2)};
    info.units[0].environment = EnvironmentData{};
    info.units[1].environment = EnvironmentData{};

    CHECK(backend.get_environment_zones(-1).size() == 2);
    const auto scoped = backend.get_environment_zones(1);
    REQUIRE(scoped.size() == 1);
    CHECK(scoped[0].unit_index == 1);
    // Pins the unit-level branch's own global-offset conversion, distinct from the
    // per-slot branch's: unit 1 starts at global gate 2.
    CHECK(scoped[0].gates == std::vector<int>{2, 3});
}

using HHZoneHelper = helix::test::HappyHareZoneRig;

TEST_CASE("A capped Happy Hare rig reports a queued zone", "[ams][zones][source]") {
    HHZoneHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "Happy Hare";
    info.units = {make_unit(0, "MMU", 2, 0)};
    backend.set_per_gate({"heater_generic Box_A", "heater_generic Box_B"},
                         {"temperature_sensor Chamber_A", "temperature_sensor Chamber_B"});
    backend.set_gate_states({"active", "queued"});
    backend.set_heater_temp("heater_generic Box_A", 45.0f);
    backend.set_heater_temp("heater_generic Box_B", 30.0f);

    const auto zones = backend.get_environment_zones();

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].state == ZoneDryingState::Active);
    CHECK(zones[1].state == ZoneDryingState::Queued);
    // Each box reports its own heater, not the global dryer's single reading.
    CHECK(zones[0].dryer.current_temp_c == Catch::Approx(45.0f));
    CHECK(zones[1].dryer.current_temp_c == Catch::Approx(30.0f));
    CHECK(zones[0].dryer.active);
    CHECK_FALSE(zones[1].dryer.active);
}

TEST_CASE("A scalar Happy Hare config still falls through to the generic default",
          "[ams][zones][source]") {
    HHZoneHelper backend;
    auto& info = backend.mutable_info();
    info.type_name = "Happy Hare";
    info.units = {make_unit(0, "MMU", 4, 0)};
    // Shared-enclosure form: no per-gate lists, so the override must defer to
    // AmsBackend::get_environment_zones() rather than collapse an empty pair of lists.
    info.units[0].environment =
        EnvironmentData{.temperature_c = 24.0f, .humidity_pct = 40.0f, .has_humidity = true};
    DryerInfo d;
    d.supported = true;
    backend.set_dryer(d);

    const auto zones = backend.get_environment_zones();

    REQUIRE(zones.size() == 1);
    CHECK(zones[0].gates == std::vector<int>{0, 1, 2, 3});
    CHECK(zones[0].dryer.supported);
}
