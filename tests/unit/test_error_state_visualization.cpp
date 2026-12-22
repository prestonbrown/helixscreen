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
using helix::BufferHealth;
using helix::SlotError;
using helix::SlotInfo;
using helix::SlotStatus;

TEST_CASE("AmsUnit::has_any_error follows the lanes' faults", "[ams][error_state]") {
    // One lane per letter: . fine, W warning, E error, B blocked.
    const std::pair<const char*, bool> rows[] = {
        {"", false}, {"....", false}, {"..E.", true}, {".W.E", true}, {"..B.", true},
    };
    for (const auto& [lanes, expected] : rows) {
        CAPTURE(lanes);
        AmsUnit unit;
        for (const char* c = lanes; *c; ++c) {
            SlotInfo slot;
            slot.status = *c == 'B' ? SlotStatus::BLOCKED : SlotStatus::AVAILABLE;
            if (*c == 'W') {
                slot.error = SlotError{"Warning", SlotError::WARNING};
            } else if (*c == 'E') {
                slot.error = SlotError{"Error", SlotError::ERROR};
            }
            unit.slots.push_back(slot);
        }
        CHECK(unit.has_any_error() == expected);
    }
}

TEST_CASE("A BLOCKED lane is an error-severity fault", "[ams][error_state]") {
    SlotInfo slot;
    slot.status = SlotStatus::BLOCKED;
    CHECK(slot.has_fault());
    CHECK(slot.fault_severity() == SlotError::ERROR);

    SECTION("even when it carries an info-level error") {
        slot.error = SlotError{"Jam", SlotError::INFO};
        CHECK(slot.fault_severity() == SlotError::ERROR);
    }
    SECTION("a carried error keeps its own severity on a lane that is not jammed") {
        slot.status = SlotStatus::AVAILABLE;
        slot.error = SlotError{"Slow", SlotError::WARNING};
        CHECK(slot.fault_severity() == SlotError::WARNING);
    }
}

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

    void feed_afc_state(const nlohmann::json& afc_data) {
        nlohmann::json params;
        params["AFC"] = afc_data;
        feed_status_update(params);
    }

    void feed_afc_stepper(const std::string& lane_name, const nlohmann::json& data) {
        nlohmann::json params;
        params["AFC_stepper " + lane_name] = data;
        feed_status_update(params);
    }

    void feed_afc_buffer(const std::string& buffer_name, const nlohmann::json& data) {
        nlohmann::json params;
        params["AFC_buffer " + buffer_name] = data;
        feed_status_update(params);
    }

    void set_buffer_names(const std::vector<std::string>& names) {
        AfcTestAccess::buffer_names(*this) = names;
    }

    const SlotInfo* get_slot(int idx) const {
        const auto* entry = AfcTestAccess::slots(*this).get(idx);
        return entry ? &entry->info : nullptr;
    }
};
} // namespace helix

TEST_CASE("AFC lane error: an Error status marks that lane with the system message",
          "[ams][afc][error_state]") {
    struct Row {
        const char* name;
        const char* message; ///< AFC.message.message, nullptr = none sent
        const char* type;
        bool prep;
        const char* shown;
        SlotError::Severity severity;
    };
    const Row rows[] = {
        {"no system message", nullptr, "", false, "Lane error", SlotError::ERROR},
        {"error message", "Lane 1 load failed: filament jam", "error", false,
         "Lane 1 load failed: filament jam", SlotError::ERROR},
        {"warning message", "Low filament detected", "warning", false, "Low filament detected",
         SlotError::WARNING},
        {"filament at the prep sensor", nullptr, "", true, "Lane error", SlotError::ERROR},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::AfcErrorStateHelper helper;
        helper.initialize_test_lanes_with_slots(4);
        if (row.message) {
            helper.feed_afc_state({{"message", {{"message", row.message}, {"type", row.type}}}});
        }
        helper.feed_afc_stepper("lane2",
                                {{"status", "Error"}, {"prep", row.prep}, {"load", false}});

        const auto* slot = helper.get_slot(1);
        REQUIRE(slot != nullptr);
        REQUIRE(slot->error.has_value());
        CHECK(slot->error->message == row.shown);
        CHECK(slot->error->severity == row.severity);
        if (row.prep) {
            // A jam must keep the lane present: there is still filament to clear.
            CHECK(slot->status == SlotStatus::AVAILABLE);
            CHECK(slot->is_present());
        }
        for (const int other : {0, 2, 3}) {
            CHECK_FALSE(helper.get_slot(other)->error.has_value());
        }
    }
}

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

TEST_CASE("AFC lane error: empty errored lane is EMPTY, not present", "[ams][afc][error_state]") {
    // A print that requests an empty lane (e.g. slicer assigned the model to a
    // tool whose AFC lane has no spool) leaves the live lane in status "Error"
    // with prep=false, load=false, spool_id=null. The AMS panel must show the
    // lane as empty, NOT as "filament present, not loaded": a catch-all in
    // apply_lane_status must not default unknown statuses (including "Error")
    // to AVAILABLE -> is_present() == true.
    helix::AfcErrorStateHelper helper;
    helper.initialize_test_lanes_with_slots(4); // slots start AVAILABLE

    nlohmann::json lane_data;
    lane_data["status"] = "Error";
    lane_data["prep"] = false;
    lane_data["load"] = false;
    lane_data["tool_loaded"] = false;
    lane_data["spool_id"] = nullptr;
    lane_data["material"] = "";
    lane_data["color"] = "";
    helper.feed_afc_stepper("lane3", lane_data);

    const auto* slot = helper.get_slot(2);
    REQUIRE(slot != nullptr);
    // No physical filament -> empty, and is_present() must be false.
    REQUIRE(slot->status == SlotStatus::EMPTY);
    REQUIRE_FALSE(slot->is_present());
    // The error badge is independent of presence and must still be set.
    REQUIRE(slot->error.has_value());
    REQUIRE(slot->error->severity == SlotError::ERROR);
}

// AFC buffer health sits on the unit, not on its slots.
TEST_CASE("AFC buffer health: parsed to unit level from buffer updates",
          "[ams][afc][buffer_health]") {
    using Motion = helix::BufferMotion;
    struct Row {
        const char* first;
        const char* then; ///< a second frame, or nullptr
        bool detection;
        float distance;    ///< < 0 = neither it nor detection sent
        float sensitivity; ///< < 0 = not sent
        const char* state;
        Motion motion;
    };
    const Row rows[] = {
        {R"({"fault_detection_enabled":true,"distance_to_fault":25.5,"state":"Advancing"})",
         nullptr, true, 25.5f, -1, "Advancing", Motion::Expanded},
        {R"({"fault_detection_enabled":true,"distance_to_fault":0,"state":"Advancing"})", nullptr,
         true, 0.0f, -1, "Advancing", Motion::Expanded},
        {R"({"fault_detection_enabled":false,"distance_to_fault":5,"state":"Trailing"})", nullptr,
         false, 5.0f, -1, "Trailing", Motion::Compressed},
        {R"({"fault_detection_enabled":true,"distance_to_fault":25,"error_sensitivity":7,
             "state":"Trailing"})",
         nullptr, true, 25.0f, 7.0f, "Trailing", Motion::Compressed},
        {R"({"state":"Advancing"})", R"({"state":"Idle"})", false, -1, -1, "Idle", Motion::Unknown},
    };
    for (const Row& row : rows) {
        CAPTURE(row.first);
        helix::AfcErrorStateHelper helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_buffer_names({"Turtle_1"});
        auto frame = nlohmann::json::parse(row.first, nullptr, false);
        frame["lanes"] = {"lane1", "lane2"};
        helper.feed_afc_buffer("Turtle_1", frame);
        if (row.then) {
            helper.feed_afc_buffer("Turtle_1", nlohmann::json::parse(row.then, nullptr, false));
        }

        const auto& info = helper.get_system_info();
        REQUIRE(info.units.size() == 1);
        REQUIRE(info.units[0].buffer_health.has_value());
        const BufferHealth& health = *info.units[0].buffer_health;
        if (row.distance >= 0) {
            CHECK(health.fault_detection_enabled == row.detection);
            CHECK(health.distance_to_fault == Catch::Approx(row.distance));
        }
        if (row.sensitivity >= 0) {
            CHECK(health.error_sensitivity == Catch::Approx(row.sensitivity));
        }
        CHECK(health.state == row.state);
        CHECK(health.motion == row.motion);
        CHECK_FALSE(helper.get_slot(0)->error.has_value());
    }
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

TEST_CASE("AFC clog meter: sensitivity and distance give threshold, danger and warning",
          "[ams][afc][clog_meter]") {
    // The threshold is (11 - sensitivity) * 10 mm with sensitivity held to AFC's 1-10, or 60 mm
    // when none is reported. A negative distance is a stopped fault timer's stale counter.
    struct Row {
        float sensitivity;
        float distance;
        float threshold;
        int danger;  ///< -1 = not pinned
        int warning; ///< -1 = not pinned
    };
    const Row rows[] = {
        {1, 100, 100, -1, -1}, {10, 10, 10, -1, -1}, {0, 30, 60, 50, -1}, {15, 5, 10, 50, -1},
        {7, -106, 40, 0, 0},   {7, 50, 40, 0, -1},   {7, 40, 40, 0, -1},  {7, 20, 40, 50, 0},
        {7, 2, 40, 95, 1},     {7, 0, 40, 100, 1},
    };
    for (const Row& row : rows) {
        CAPTURE(row.sensitivity, row.distance);
        BufferHealth h;
        h.error_sensitivity = row.sensitivity;
        h.distance_to_fault = row.distance;
        CHECK(h.fault_threshold() == Catch::Approx(row.threshold));
        if (row.danger >= 0) {
            CHECK(h.danger_value() == row.danger);
        }
        if (row.warning >= 0) {
            CHECK(h.is_warning() == (row.warning == 1));
        }
    }
}
