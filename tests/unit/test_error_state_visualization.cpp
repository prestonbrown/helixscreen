// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/happy_hare_test_access.h"

#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsUnit;
using helix::SlotError;
using helix::SlotInfo;
using helix::SlotStatus;

namespace helix {

class AfcErrorStateHelper : public AmsBackendAfc {
  public:
    // A message frame queues its toast decision for the main thread.
    ~AfcErrorStateHelper() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    AfcErrorStateHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void initialize_test_lanes_with_slots(int count) {
        system_info_.units.clear();
        std::vector<std::string> names;

        AmsUnit unit;
        unit.unit_index = 0;
        unit.name = "Box Turtle 1";
        unit.slot_count = count;
        unit.first_slot_global_index = 0;

        for (int i = 0; i < count; ++i) {
            std::string name = "lane" + std::to_string(i + 1);
            names.push_back(name);

            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = SlotStatus::AVAILABLE;
            slot.mapped_tool = i;
            slot.color_rgb = kAmsDefaultSlotColor;
            unit.slots.push_back(slot);
        }

        system_info_.units.push_back(unit);
        system_info_.total_slots = count;
        AfcTestAccess::slots(*this).initialize("Box Turtle 1", names);
    }

    void feed_status_update(const nlohmann::json& params_inner) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params_inner, 0.0});
        handle_status_update(notification);
    }

    void feed_afc_stepper(const std::string& lane_name, const nlohmann::json& data) {
        nlohmann::json params;
        params["AFC_stepper " + lane_name] = data;
        feed_status_update(params);
    }

    const SlotInfo* get_slot(int idx) const {
        const auto* entry = AfcTestAccess::slots(*this).get(idx);
        return entry ? &entry->info : nullptr;
    }
};
} // namespace helix

TEST_CASE_METHOD(HelixTestFixture, "AFC lane error: cleared when status leaves Error",
                 "[ams][afc][error_state]") {
    helix::AfcErrorStateHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    // Put lane into error
    nlohmann::json lane_error;
    lane_error["status"] = "Error";
    helper.feed_afc_stepper("lane1", lane_error);

    const auto* slot = helper.get_slot(0);
    REQUIRE(slot->error.has_value());

    // Lane recovers to normal
    nlohmann::json lane_ready;
    lane_ready["status"] = "Ready";
    lane_ready["prep"] = true;
    helper.feed_afc_stepper("lane1", lane_ready);

    REQUIRE_FALSE(slot->error.has_value());
}

namespace helix {

class HappyHareErrorStateHelper : public AmsBackendHappyHare {
  public:
    HappyHareErrorStateHelper() : AmsBackendHappyHare(nullptr, nullptr) {}

    void initialize_test_gates(int count) {
        system_info_.units.clear();

        AmsUnit unit;
        unit.unit_index = 0;
        unit.name = "Happy Hare MMU";
        unit.slot_count = count;
        unit.first_slot_global_index = 0;

        for (int i = 0; i < count; ++i) {
            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = SlotStatus::AVAILABLE;
            slot.mapped_tool = i;
            slot.color_rgb = kAmsDefaultSlotColor;
            unit.slots.push_back(slot);
        }

        system_info_.units.push_back(unit);
        system_info_.total_slots = count;

        // Initialize SlotRegistry to match
        std::vector<std::string> slot_names;
        for (int i = 0; i < count; ++i) {
            slot_names.push_back(std::to_string(i));
        }
        HappyHareTestAccess::slots(*this).initialize("MMU", slot_names);
        for (int i = 0; i < count; ++i) {
            auto* entry = HappyHareTestAccess::slots(*this).get_mut(i);
            if (entry) {
                entry->info.status = SlotStatus::AVAILABLE;
                entry->info.color_rgb = kAmsDefaultSlotColor;
            }
        }
    }

    void feed_status_update(const nlohmann::json& params_inner) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params_inner, 0.0});
        handle_status_update(notification);
    }

    void feed_mmu_state(const nlohmann::json& mmu_data) {
        nlohmann::json params;
        params["mmu"] = mmu_data;
        feed_status_update(params);
    }

    const SlotInfo* get_slot(int idx) const {
        const auto* entry = HappyHareTestAccess::slots(*this).get(idx);
        return entry ? &entry->info : nullptr;
    }

    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }
};
} // namespace helix

// Happy Hare's fault shape: print_state pause_locked with reason_for_pause set,
// and "" once the pause ends. It publishes no Error action.
namespace {
nlohmann::json hh_fault(const char* reason) {
    return {{"print_state", "pause_locked"}, {"reason_for_pause", reason}};
}
nlohmann::json hh_pause_ended() {
    return {{"print_state", "printing"}, {"reason_for_pause", ""}};
}
} // namespace

TEST_CASE("Happy Hare error: a fault marks only the current gate until the pause ends",
          "[ams][happy_hare][error_state]") {
    helix::HappyHareErrorStateHelper helper;
    helper.initialize_test_gates(4);
    const auto faulted = [&helper] {
        std::vector<int> gates;
        for (int i = 0; i < 4; ++i) {
            if (helper.get_slot(i)->error.has_value()) {
                gates.push_back(i);
            }
        }
        return gates;
    };

    // No gate selected: nothing to mark.
    helper.feed_mmu_state(hh_fault("Failed to home the selector"));
    CHECK(faulted().empty());
    helper.feed_mmu_state(hh_pause_ended());

    helper.feed_mmu_state({{"gate", 2}, {"action", "Idle"}});
    helper.feed_mmu_state(hh_fault("Filament not detected at extruder after load"));
    REQUIRE(faulted() == std::vector<int>{2});
    CHECK(helper.get_slot(2)->error->severity == SlotError::ERROR);
    CHECK(helper.get_slot(2)->error->message == "Filament not detected at extruder after load");

    helper.feed_mmu_state(hh_pause_ended());
    CHECK(faulted().empty());
}
