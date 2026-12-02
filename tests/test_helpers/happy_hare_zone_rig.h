// tests/test_helpers/happy_hare_zone_rig.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The production Happy Hare backend with its per-gate heater and sensor lists set
// by hand: the configuration that gives a box its own climate zone and a lane its
// own, which no other backend reports.
#pragma once

#include "ams_backend_happy_hare.h"
#include "ams_types.h"
#include "test_helpers/happy_hare_test_access.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace helix::test {

/// Happy Hare with the per-gate config lists its zone override consumes.
class HappyHareZoneRig : public AmsBackendHappyHare {
  public:
    HappyHareZoneRig() : AmsBackendHappyHare(nullptr, nullptr) {}

    AmsSystemInfo& mutable_info() {
        return system_info_;
    }
    void set_per_gate(std::vector<std::string> heaters, std::vector<std::string> sensors) {
        HappyHareTestAccess::filament_heaters(*this) = std::move(heaters);
        HappyHareTestAccess::environment_sensors(*this) = std::move(sensors);
    }
    void set_gate_states(std::vector<std::string> states) {
        HappyHareTestAccess::gate_drying_states(*this) = std::move(states);
    }
    void set_dryer(DryerInfo d) {
        HappyHareTestAccess::dryer_info(*this) = d;
    }
    void set_heater_temp(const std::string& heater, float temp_c) {
        HappyHareTestAccess::heater_temp(*this)[heater] = temp_c;
    }

    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }
};

/// A Happy Hare unit named @p name with @p slot_count gates from global gate @p first_global.
inline AmsUnit zone_rig_unit(int index, const std::string& name, int slot_count, int first_global) {
    AmsUnit u;
    u.unit_index = index;
    u.name = name;
    u.slot_count = slot_count;
    u.first_slot_global_index = first_global;
    for (int i = 0; i < slot_count; ++i) {
        SlotInfo s;
        s.slot_index = i;
        s.global_index = first_global + i;
        u.slots.push_back(s);
    }
    return u;
}

/// A QuattroBox whose one heater and chamber sensor serve its four gates, beside a
/// two-lane EMU with a sensor in each lane: a heated zone on unit 0 and a passive zone
/// per lane on unit 1.
inline std::unique_ptr<HappyHareZoneRig> heated_box_beside_emu() {
    auto rig = std::make_unique<HappyHareZoneRig>();
    auto& info = rig->mutable_info();
    info.type_name = "Happy Hare";
    info.total_slots = 6;
    info.units = {zone_rig_unit(0, "QuattroBox", 4, 0), zone_rig_unit(1, "EMU", 2, 4)};
    rig->set_per_gate({"heater_generic MMU_heater", "heater_generic MMU_heater",
                       "heater_generic MMU_heater", "heater_generic MMU_heater", "", ""},
                      {"temperature_sensor MMU_Chamber", "temperature_sensor MMU_Chamber",
                       "temperature_sensor MMU_Chamber", "temperature_sensor MMU_Chamber",
                       "temperature_sensor Lane_0", "temperature_sensor Lane_1"});
    return rig;
}

} // namespace helix::test
