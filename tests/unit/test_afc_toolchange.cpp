// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_tool_text.h"

#include "../ui_test_utils.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/zero_lane_numbering.h"
#include "tool_state.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

// Test helper — inherits from AmsBackendAfc to call protected parse methods
class AfcToolchangeTestHelper : public AmsBackendAfc {
  public:
    AfcToolchangeTestHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void initialize_test_lanes(int count) {
        std::vector<std::string> names;
        for (int i = 0; i < count; ++i) {
            names.push_back("lane" + std::to_string(i + 1));
        }
        AfcTestAccess::initialize_slots(*this, names);
    }

    void feed_afc_state(const nlohmann::json& afc_data) {
        nlohmann::json notification;
        nlohmann::json params;
        params["AFC"] = afc_data;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    const AmsSystemInfo& info() const {
        return system_info_;
    }

    void age_toolchange_hold(std::chrono::seconds elapsed) {
        std::lock_guard<std::mutex> lock(mutex_);
        AfcTestAccess::toolchange_hold_since(*this) = std::chrono::steady_clock::now() - elapsed;
    }

    bool latched() {
        std::lock_guard<std::mutex> lock(mutex_);
        return AfcTestAccess::timed_out_state(*this).has_value();
    }
};
} // namespace helix

// AFC publishes current_toolchange as a 1-based count of changes started (its -1
// sentinel clamped to 0); AmsSystemInfo stores a 0-based index, -1 for none.
TEST_CASE("AFC backend parses toolchange fields from status update", "[afc][toolchange]") {
    struct Frame {
        const char* json;
        int current, total;
    };
    struct Row {
        const char* name;
        std::vector<Frame> frames;
    };
    const Row rows[] = {
        {"fields missing", {{R"({"current_state":"Idle"})", -1, 0}}},
        {"count of 2", {{R"({"current_toolchange":2,"number_of_toolchanges":5})", 1, 5}}},
        {"before the first", {{R"({"current_toolchange":0,"number_of_toolchanges":5})", -1, 5}}},
        {"a raw -1", {{R"({"current_toolchange":-1,"number_of_toolchanges":5})", -1, 5}}},
        {"the last, then print complete",
         {{R"({"current_toolchange":5,"number_of_toolchanges":5})", 4, 5},
          {R"({"current_toolchange":0,"number_of_toolchanges":0})", -1, 0}}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        AfcToolchangeTestHelper afc;
        afc.initialize_test_lanes(4);
        for (const Frame& frame : row.frames) {
            afc.feed_afc_state(nlohmann::json::parse(frame.json));
            CHECK(afc.info().current_toolchange == frame.current);
            CHECK(afc.info().number_of_toolchanges == frame.total);
        }
    }
}

// AFC + toolchanger lane tracking (#379)

namespace helix {

/// Adds toolchanger updates and a multi-extruder setup.
class AfcToolchangerLaneHelper : public AmsBackendAfc {
  public:
    AfcToolchangerLaneHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void feed_status_update(const nlohmann::json& params_inner) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params_inner, 0.0});
        handle_status_update(notification);
    }

    void initialize_test_lanes(int count) {
        std::vector<std::string> names;
        for (int i = 0; i < count; ++i) {
            names.push_back("lane" + std::to_string(i + 1));
        }
        AfcTestAccess::initialize_slots(*this, names);
    }

    /// T0 to slot 0, T1 to slot 1, ...
    void set_tool_map(int count) {
        system_info_.tool_to_slot_map.clear();
        for (int i = 0; i < count; ++i) {
            system_info_.tool_to_slot_map.push_back(i);
        }
    }

    // Set extruder names via AFC state (same path as production code)
    void setup_extruder_names(const std::vector<std::string>& names) {
        nlohmann::json afc_data;
        afc_data["extruders"] = names;
        afc_data["current_state"] = "Idle";
        nlohmann::json params;
        params["AFC"] = afc_data;
        feed_status_update(params);
    }

    const AmsSystemInfo& info() const {
        return system_info_;
    }
};
} // namespace helix

// Klipper's toolchanger.tool_number is the one source of the current tool; AFC
// never publishes one. It must win over whichever extruder's loaded lane arrives
// first (#379).
TEST_CASE("AFC backend parses toolchanger.tool_number from Klipper status (#379)",
          "[afc][toolchange][regression]") {
    struct Row {
        const char* name;
        bool tool_map;
        std::vector<const char*> frames;
        int tool, slot; ///< slot -2 = not checked
    };
    const char* loaded = R"({"AFC_extruder extruder":{"lane_loaded":"lane1"},
                            "AFC_extruder extruder1":{"lane_loaded":"lane3"}})";
    const Row rows[] = {
        {"selected", false, {R"({"toolchanger":{"tool_number":1}})"}, 1, -2},
        {"then dropped",
         false,
         {R"({"toolchanger":{"tool_number":2}})", R"({"toolchanger":{"tool_number":-1}})"},
         -1,
         -2},
        {"with a tool map", true, {R"({"toolchanger":{"tool_number":1}})"}, 1, 1},
        {"its extruder's lane wins", false, {R"({"toolchanger":{"tool_number":1}})", loaded}, 1, 2},
        {"no tool known: the first loaded lane", false, {loaded}, -1, 0},
        {"an AFC current_tool key is not a source",
         false,
         {R"({"toolchanger":{"tool_number":1}})",
          R"({"AFC":{"current_tool":0,"current_state":"Idle"}})"},
         1,
         -2},
        {"not an object", false, {R"({"toolchanger":"invalid"})"}, -1, -2},
        {"no tool_number", false, {R"({"toolchanger":{"status":"ready"}})"}, -1, -2},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        AfcToolchangerLaneHelper afc;
        afc.initialize_test_lanes(4);
        if (row.tool_map) {
            afc.set_tool_map(4);
        }
        afc.setup_extruder_names({"extruder", "extruder1"});
        for (const char* frame : row.frames) {
            afc.feed_status_update(nlohmann::json::parse(frame));
        }
        CHECK(afc.info().current_tool == row.tool);
        if (row.slot != -2) {
            CHECK(afc.info().current_slot == row.slot);
        }
        if (row.tool_map) {
            CHECK(afc.info().filament_loaded);
        }
    }
}

namespace helix {

// Test helper for HH toolchange — reuses the pattern from test_ams_backend_happy_hare.cpp
class HHToolchangeTestHelper : public AmsBackendHappyHare {
  public:
    HHToolchangeTestHelper() : AmsBackendHappyHare(nullptr, nullptr) {}

    void feed_mmu_state(const nlohmann::json& mmu_data) {
        nlohmann::json notification;
        nlohmann::json params;
        params["mmu"] = mmu_data;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    const AmsSystemInfo& info() const {
        return system_info_;
    }
};
} // namespace helix

// num_toolchanges counts swaps done, so the 0-based index is one less.
TEST_CASE("Happy Hare backend parses toolchange fields", "[hh][toolchange]") {
    struct Row {
        const char* mmu;
        int current, total;
    };
    const Row rows[] = {
        {R"({"num_toolchanges":3,"slicer_tool_map":{"total_toolchanges":8}})", 2, 8},
        {R"({"num_toolchanges":0,"slicer_tool_map":{"total_toolchanges":5}})", -1, 5},
        {R"({"num_toolchanges":2,"slicer_tool_map":{"total_toolchanges":null}})", 1, 0},
        {R"({"num_toolchanges":2})", 1, 0},
        {R"({"action":"Idle"})", -1, 0},
    };
    for (const Row& row : rows) {
        INFO(row.mmu);
        HHToolchangeTestHelper hh;
        hh.feed_mmu_state(nlohmann::json::parse(row.mmu));
        CHECK(hh.info().current_toolchange == row.current);
        CHECK(hh.info().number_of_toolchanges == row.total);
    }
}

// Rendered toolchange text — the AFC wire value all the way to the label

// Drives the formatter observers from src/ui/filament/ui_ams_tool_text.cpp over the
// real AmsState subjects, fed by the real AFC parser. Nothing here reimplements
// the format string, so the assertions break if either half of the 1-based /
// 0-based contract moves.
struct AfcToolchangeRenderFixture {
    AfcToolchangeRenderFixture() {
        lv_init_safe();
        auto& state = AmsState::instance();
        state.init_subjects(false);
        // init_ams_tool_text_observers() also observes ToolState's tool badge.
        ToolState::instance().init_subjects(false);
        helix::ui::init_ams_tool_text_observers();

        auto backend = std::make_unique<AfcToolchangeTestHelper>();
        backend->initialize_test_lanes(4);
        afc_ = backend.get();
        state.set_backend(std::move(backend));
    }

    ~AfcToolchangeRenderFixture() {
        // Release the formatter observers before the subjects they watch die,
        // and clear the file-static "already initialized" latch for the next
        // section. deinit_one() rather than deinit_all(): the test binary's
        // registry also holds entries from earlier fixtures.
        StaticSubjectRegistry::instance().deinit_one("AmsToolTextObservers");
        AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        helix::ui::UpdateQueue::instance().shutdown();
    }

    /// Feed an AFC status frame exactly as the printer publishes it (1-based
    /// count) and let AmsState push it into the subjects the formatter observes.
    void feed_afc(int afc_count, int total) {
        afc_->feed_afc_state({{"current_toolchange", afc_count},
                              {"number_of_toolchanges", total},
                              {"current_state", "Idle"}});
        AmsState::instance().sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
    }

    std::string rendered() const {
        return std::string(
            lv_subject_get_string(AmsState::instance().get_toolchange_text_subject()));
    }

    AfcToolchangeTestHelper* afc_ = nullptr;
};

TEST_CASE_METHOD(AfcToolchangeRenderFixture, "AFC toolchange text renders AFC's own numbering",
                 "[afc][toolchange][format][render]") {
    // In order on one backend. The label is a count of changes accounted for,
    // so it reads 0 / N before the first one.
    struct Row {
        int count, total;
        const char* text;
    };
    const Row rows[] = {
        {0, 161, "0 / 161"},
        {1, 161, "1 / 161"}, // AFC's "Change 1 out of 161"
        {37, 161, "37 / 161"},
        // Below the ceiling first: at it, the clamp would hide a missing -1.
        {160, 161, "160 / 161"},
        {161, 161, "161 / 161"},
        {162, 161, "161 / 161"}, // over-reporting is clamped to the total
        {0, 0, ""},
    };
    ScopedZeroLaneNumbering zero; // a change count ignores the slot numbering base
    for (const Row& row : rows) {
        CAPTURE(row.count, row.total);
        feed_afc(row.count, row.total);
        CHECK(rendered() == row.text);
        CHECK(lv_subject_get_int(AmsState::instance().get_toolchange_visible_subject()) ==
              (row.total > 0 ? 1 : 0));
    }
}

// AFC drops current_state to Idle between the legs of one CHANGE_TOOL: at the
// end of TOOL_UNLOAD, across the next extruder's heat wait and between a
// toolchanger's dock and pickup. next_lane is set for that span (assigned at
// the top of CHANGE_TOOL; cleared in its finally block from AFC v1.2.0, only
// after a successful load before it).
TEST_CASE("AFC holds a toolchange's action across its mid-change Idle",
          "[afc][toolchange][toolchange_hold]") {
    AfcToolchangeTestHelper afc;
    afc.initialize_test_lanes(4);

    afc.feed_afc_state({{"current_state", "Unloading"}, {"next_lane", "lane2"}});
    REQUIRE(afc.info().action == AmsAction::UNLOADING);
    const std::string unload_detail = afc.info().operation_detail;

    SECTION("the Idle between unload and load keeps the unload running") {
        afc.feed_afc_state({{"current_state", "Idle"}});
        CHECK(afc.info().action == AmsAction::UNLOADING);
        CHECK(afc.info().operation_detail == unload_detail);

        afc.feed_afc_state({{"current_state", "Loading"}});
        CHECK(afc.info().action == AmsAction::LOADING);
    }

    SECTION("next_lane clearing ends the change on the reported Idle") {
        afc.feed_afc_state({{"current_state", "Loading"}});
        afc.feed_afc_state({{"current_state", "Idle"}, {"next_lane", nullptr}});
        CHECK(afc.info().action == AmsAction::IDLE);
    }

    SECTION("next_lane clearing on a frame without current_state releases a held Idle") {
        afc.feed_afc_state({{"current_state", "Idle"}});
        REQUIRE(afc.info().action == AmsAction::UNLOADING);
        afc.feed_afc_state({{"next_lane", nullptr}});
        CHECK(afc.info().action == AmsAction::IDLE);
    }

    SECTION("an AFC error mid change releases the hold") {
        afc.feed_afc_state({{"current_state", "Idle"}});
        REQUIRE(afc.info().action == AmsAction::UNLOADING);
        afc.feed_afc_state({{"error_state", true}});
        CHECK(afc.info().action == AmsAction::IDLE);

        // next_lane is still set until CHANGE_TOOL's finally runs; an Idle
        // reported under an error is not held either.
        afc.feed_afc_state({{"current_state", "Unloading"}});
        afc.feed_afc_state({{"current_state", "Idle"}});
        CHECK(afc.info().action == AmsAction::IDLE);
    }

    SECTION("a hold outliving its budget releases to Idle without latching ERROR") {
        afc.feed_afc_state({{"current_state", "Idle"}});
        REQUIRE(afc.info().action == AmsAction::UNLOADING);
        afc.age_toolchange_hold(std::chrono::seconds(10));
        (void)afc.get_system_info();
        CHECK(afc.info().action == AmsAction::UNLOADING);

        afc.age_toolchange_hold(std::chrono::seconds(10000));
        (void)afc.get_system_info();
        CHECK(afc.info().action == AmsAction::IDLE);
        CHECK_FALSE(afc.latched());
    }
}

TEST_CASE("AFC toolchange hold ignores a next_lane an earlier change left set",
          "[afc][toolchange][toolchange_hold]") {
    AfcToolchangeTestHelper afc;
    afc.initialize_test_lanes(4);

    SECTION("a change that found its lane already loaded") {
        afc.feed_afc_state({{"current_load", "lane1"}});
        afc.feed_afc_state({{"current_state", "Idle"}, {"next_lane", "lane1"}});
        // A plain unload afterwards ends on AFC's Idle.
        afc.feed_afc_state({{"current_state", "Unloading"}});
        afc.feed_afc_state({{"current_state", "Idle"}});
        CHECK(afc.info().action == AmsAction::IDLE);
    }
    SECTION("a change that failed") {
        afc.feed_afc_state({{"current_state", "Unloading"}, {"next_lane", "lane2"}});
        afc.feed_afc_state({{"error_state", true}});
        afc.feed_afc_state({{"error_state", false}, {"current_state", "Idle"}});
        // next_lane is still lane2; a plain load is not a change.
        afc.feed_afc_state({{"current_state", "Loading"}});
        afc.feed_afc_state({{"current_state", "Idle"}});
        CHECK(afc.info().action == AmsAction::IDLE);

        SECTION("a new change naming another lane holds again") {
            afc.feed_afc_state({{"current_state", "Unloading"}, {"next_lane", "lane3"}});
            afc.feed_afc_state({{"current_state", "Idle"}});
            CHECK(afc.info().action == AmsAction::UNLOADING);
        }
    }
    SECTION("a hold that ran out its budget") {
        afc.feed_afc_state({{"current_state", "Unloading"}, {"next_lane", "lane2"}});
        afc.feed_afc_state({{"current_state", "Idle"}});
        REQUIRE(afc.info().action == AmsAction::UNLOADING);
        afc.age_toolchange_hold(std::chrono::seconds(10000));
        (void)afc.get_system_info();
        REQUIRE(afc.info().action == AmsAction::IDLE);

        afc.feed_afc_state({{"current_state", "Loading"}});
        afc.feed_afc_state({{"current_state", "Idle"}});
        CHECK(afc.info().action == AmsAction::IDLE);
    }
}

TEST_CASE("AFC toolchange hold never invents an operation", "[afc][toolchange][toolchange_hold]") {
    AfcToolchangeTestHelper afc;
    afc.initialize_test_lanes(4);

    // CHANGE_TOOL has started (next_lane set) but AFC has not reported a busy
    // state yet: there is nothing in progress to hold.
    afc.feed_afc_state({{"current_state", "Idle"}, {"next_lane", "lane2"}});
    CHECK(afc.info().action == AmsAction::IDLE);

    // Without a change in progress, Idle ends an operation as always.
    afc.feed_afc_state({{"next_lane", nullptr}});
    afc.feed_afc_state({{"current_state", "Loading"}});
    afc.feed_afc_state({{"current_state", "Idle"}});
    CHECK(afc.info().action == AmsAction::IDLE);
}

TEST_CASE("AFC next_lane naming the lane in the toolhead lends a plain load no target",
          "[afc][toolchange][spool_spin]") {
    // Before AFC v1.2.0 a CHANGE_TOOL that found its lane already loaded left
    // next_lane set. That is no change, so the load that follows is a plain
    // one: its target stays what the dispatch named, never that stale lane.
    AfcToolchangeTestHelper afc;
    afc.initialize_test_lanes(4);

    afc.feed_afc_state(
        {{"current_state", "Loading"}, {"current_load", "lane1"}, {"next_lane", "lane1"}});
    REQUIRE(afc.info().action == AmsAction::LOADING);
    REQUIRE(afc.info().current_slot == 0);
    REQUIRE(afc.info().next_slot == 0);
    CHECK(afc.info().pending_target_slot == -1);
}

TEST_CASE("AFC names the incoming lane from a later frame once next_lane is subscribed",
          "[afc][toolchange][subscription]") {
    AfcToolchangeTestHelper afc;
    afc.initialize_test_lanes(4);

    // Moonraker forwards only the keys the subscription names.
    const nlohmann::json subscribed = AmsBackendAfc::required_status_objects({"AFC"})["AFC"];
    const auto as_moonraker_sends = [&subscribed](const nlohmann::json& full) {
        nlohmann::json out = nlohmann::json::object();
        for (const auto& key : subscribed) {
            if (full.contains(key.get<std::string>())) {
                out[key.get<std::string>()] = full[key.get<std::string>()];
            }
        }
        return out;
    };

    afc.feed_afc_state(as_moonraker_sends(
        {{"current_state", "Idle"}, {"current_load", "lane1"}, {"next_lane", nullptr}}));
    REQUIRE(afc.info().pending_target_slot == -1);

    afc.feed_afc_state(as_moonraker_sends(
        {{"current_state", "Unloading"}, {"current_load", "lane1"}, {"next_lane", "lane3"}}));
    REQUIRE(afc.info().action == AmsAction::UNLOADING);
    CHECK(afc.info().pending_target_slot == 2);
}
