// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_printer.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "pa_result_store.h"
#include "printer_state.h"
#include "tool_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::pa;
using nlohmann::json;

namespace {

struct StoreFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPI api;

    StoreFixture() : api(client, get_printer_state()) {
        get_printer_state().init_subjects(false);
        client.connect("ws://mock/websocket", []() {}, []() {});
        client.set_mock_spoolman_enabled(true);
    }
    ~StoreFixture() override {
        client.disconnect();
    }

    /// Give spool `id` filament `filament_id`; mock spools carry none.
    void set_filament(int id, int filament_id) {
        for (auto& spool : client.spoolman_mock().get_mock_spools()) {
            if (spool.id == id) {
                spool.filament_id = filament_id;
            }
        }
    }

    int other_spool() {
        const int active = client.spoolman_mock().get_mock_active_spool_id();
        for (const auto& spool : client.spoolman_mock().get_mock_spools()) {
            if (spool.id != active) {
                return spool.id;
            }
        }
        return 0;
    }

    struct Found {
        bool called = false;
        SpoolLookup lookup = SpoolLookup::Unavailable;
        std::optional<SpoolInfo> spool;
    };

    Found find(int tool_spool) {
        auto out = std::make_shared<Found>();
        find_result_spool(api, tool_spool, [out](SpoolLookup l, const std::optional<SpoolInfo>& s) {
            out->called = true;
            out->lookup = l;
            out->spool = s;
        });
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::UpdateQueue::instance().drain();
        return *out;
    }
};

} // namespace

TEST_CASE("a saved K records whether it was tuned or measured", "[pa_tuning]") {
    SavedK tuned;
    tuned.k = 0.04f;
    tuned.filament_id = 7;
    CHECK(merge_moonraker_record(nullptr, tuned)["last"]["source"] == "tuned");

    SavedK measured = tuned;
    measured.source = measured_source("helix_gauge");
    const auto rec = merge_moonraker_record(nullptr, measured);
    CHECK(rec["last"]["source"] == "measured:helix_gauge");
    CHECK(rec["filaments"]["7"]["source"] == "measured:helix_gauge");
}

TEST_CASE("only a spool with a filament can hold a K", "[pa_tuning]") {
    CHECK(classify_spool(std::nullopt) == SpoolLookup::NoSpool);
    SpoolInfo spool;
    spool.id = 3;
    CHECK(classify_spool(spool) == SpoolLookup::NoSpool);
    spool.filament_id = 9;
    CHECK(classify_spool(spool) == SpoolLookup::Found);
}

TEST_CASE("with_spool names the spool and leaves the rest", "[pa_tuning]") {
    SavedK saved;
    saved.k = 0.05f;
    saved.extruder = "extruder";
    CHECK(with_spool(saved, std::nullopt).spool_id == 0);
    SpoolInfo spool;
    spool.id = 3;
    spool.filament_id = 9;
    const auto named = with_spool(saved, spool);
    CHECK(named.spool_id == 3);
    CHECK(named.filament_id == 9);
    CHECK(named.extruder == "extruder");
    CHECK(named.k == Catch::Approx(0.05f));
}

TEST_CASE_METHOD(StoreFixture, "a tool's own spool wins over Spoolman's active one",
                 "[pa_tuning][spoolman]") {
    const int tool_spool = other_spool();
    REQUIRE(tool_spool > 0);
    set_filament(tool_spool, 11);
    const auto found = find(tool_spool);
    REQUIRE(found.called);
    CHECK(found.lookup == SpoolLookup::Found);
    REQUIRE(found.spool);
    CHECK(found.spool->id == tool_spool);
}

TEST_CASE_METHOD(StoreFixture, "without a tool spool the active spool is the result's",
                 "[pa_tuning][spoolman]") {
    const int active = client.spoolman_mock().get_mock_active_spool_id();
    REQUIRE(active > 0);
    set_filament(active, 12);
    const auto found = find(0);
    REQUIRE(found.called);
    CHECK(found.lookup == SpoolLookup::Found);
    REQUIRE(found.spool);
    CHECK(found.spool->id == active);
}

TEST_CASE_METHOD(StoreFixture, "Spoolman switched off reads as no spool", "[pa_tuning][spoolman]") {
    client.set_mock_spoolman_enabled(false);
    const auto found = find(0);
    REQUIRE(found.called);
    CHECK(found.lookup == SpoolLookup::NoSpool);
    CHECK_FALSE(found.spool);
}

TEST_CASE_METHOD(StoreFixture, "publishing keeps the record's other filaments", "[pa_tuning]") {
    SavedK earlier;
    earlier.k = 0.03f;
    earlier.filament_id = 3;
    client.mock_db_set(kMoonrakerNamespace, kMoonrakerKey,
                       merge_moonraker_record(nullptr, earlier));

    SavedK now;
    now.k = 0.0812f;
    now.filament_id = 7;
    now.source = measured_source("helix_gauge");
    publish_result(api, now);
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::UpdateQueue::instance().drain();

    const json rec = client.mock_db_get(kMoonrakerNamespace, kMoonrakerKey);
    REQUIRE(rec.is_object());
    CHECK(rec["filaments"]["3"]["k"].get<double>() == Catch::Approx(0.03));
    CHECK(rec["filaments"]["7"]["k"].get<double>() == Catch::Approx(0.0812));
    CHECK(rec["last"]["source"] == "measured:helix_gauge");
}

namespace {

/// Three lanes into one extruder, over a database the lane records are written to.
struct LaneSaveFixture : StoreFixture {
    MockPrinter db;
    helix::ToolState& tools = helix::ToolState::instance();

    LaneSaveFixture() {
        AmsState::instance().clear_backends();
        AmsState::instance().set_moonraker_api(&db.api);
        tools.deinit_subjects();
        tools.init_subjects(false);
        auto mock = std::make_unique<AmsBackendMock>(3);
        mock->set_operation_delay(0);
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        helix::ToolTopology topology;
        topology.tool_count = 3;
        topology.active_tool = 0;
        topology.tool_to_slot = {0, 1, 2};
        topology.tool_extruder = {"extruder", "extruder", "extruder"};
        tools.set_ams_topology(topology);
    }
    ~LaneSaveFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().set_moonraker_api(nullptr);
        tools.deinit_subjects();
    }

    SlotInfo lane(int slot) {
        return AmsState::instance().get_backend()->get_slot_info(slot);
    }
};

} // namespace

TEST_CASE_METHOD(LaneSaveFixture, "a result saves to the lane feeding the tool",
                 "[pa_result_store][lane_pa]") {
    const auto target = lane_for_result(1);
    REQUIRE(target.has_value());
    CHECK(target->slot == 1);
    CHECK_FALSE(target->label.empty());

    const AmsError err = save_to_lane(*target, 0.0425f, 0.6, "calibration");
    REQUIRE(err.success());
    const SlotInfo saved = lane(1);
    CHECK(saved.pressure_advance == std::optional<float>(0.0425f));
    CHECK(saved.pressure_advance_nozzle_mm == std::optional<double>(0.6));
    CHECK(saved.pressure_advance_source == "calibration");
    // Only that lane.
    CHECK_FALSE(lane(0).pressure_advance.has_value());
    CHECK_FALSE(lane(2).pressure_advance.has_value());
}

TEST_CASE_METHOD(LaneSaveFixture,
                 "a run with no chosen head saves to the lane the active tool names",
                 "[pa_result_store][lane_pa]") {
    helix::ToolTopology topology;
    topology.tool_count = 3;
    topology.active_tool = 2;
    topology.tool_to_slot = {0, 1, 2};
    topology.tool_extruder = {"extruder", "extruder", "extruder"};
    tools.set_ams_topology(topology);

    CHECK(result_tool(-1) == 2);
    CHECK(result_tool(1) == 1);
    const auto target = lane_for_result(result_tool(-1));
    REQUIRE(target.has_value());
    CHECK(target->slot == 2);
}

TEST_CASE_METHOD(
    LaneSaveFixture,
    "Save to Spool writes the lane the result named, though another feeds the tool now",
    "[pa_result_store][lane_pa]") {
    // Resolved at RESULT, while lane 1 fed the extruder; then the user selects lane 3.
    const auto shown = lane_for_result(result_tool(-1));
    REQUIRE(shown.has_value());
    REQUIRE(shown->slot == 0);
    helix::ToolTopology topology;
    topology.tool_count = 3;
    topology.active_tool = 2;
    topology.tool_to_slot = {0, 1, 2};
    topology.tool_extruder = {"extruder", "extruder", "extruder"};
    tools.set_ams_topology(topology);

    bool saved = false;
    SaveCallbacks done;
    done.saved = [&saved](const std::string&) { saved = true; };
    save_result(nullptr, shown, 0.0425f, std::nullopt, std::nullopt, std::move(done));
    CHECK(saved);
    CHECK(lane(0).pressure_advance == std::optional<float>(0.0425f));
    CHECK_FALSE(lane(2).pressure_advance.has_value());
}

TEST_CASE_METHOD(LaneSaveFixture, "a result with no lane to hold it is refused",
                 "[pa_result_store][lane_pa]") {
    CHECK_FALSE(lane_for_result(7).has_value());
    const AmsError err = save_to_lane(LaneTarget{7, "Lane 8"}, 0.04f, std::nullopt, "calibration");
    CHECK_FALSE(err.success());
    CHECK(err.result == AmsResult::SLOT_NOT_AVAILABLE);
    for (int slot = 0; slot < 3; ++slot) {
        CHECK_FALSE(lane(slot).pressure_advance.has_value());
    }
}

TEST_CASE_METHOD(LaneSaveFixture, "a K no lane may hold is refused", "[pa_result_store][lane_pa]") {
    CHECK_FALSE(save_to_lane(*lane_for_result(1), 3.5f, std::nullopt, "calibration").success());
    CHECK_FALSE(lane(1).pressure_advance.has_value());
}

TEST_CASE("the save note names where the result went", "[pa_result_store][lane_pa]") {
    LaneTarget lane{1, "Lane 2"};
    CHECK(saved_note(lane, "PolyLite PLA") == "Saved to Lane 2 and its Spoolman filament.");
    CHECK(saved_note(lane, "") == "Saved to Lane 2.");
    CHECK(saved_note(std::nullopt, "PolyLite PLA").find("PolyLite PLA") != std::string::npos);
    CHECK(saved_note(std::nullopt, "").empty());
}
