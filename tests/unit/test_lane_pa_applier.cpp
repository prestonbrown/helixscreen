// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A lane's pressure advance K, applied at idle when the lane starts feeding an extruder:
// when Spoolman names an active spool, and when the lane feeding an extruder changes.
#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/unique_temp_dir.h"
#include "ams_backend_mock.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "klippy_state.h"
#include "lane_pa_applier.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "spool_tag_controller.h"
#include "spoolman_types.h"
#include "tool_state.h"
#include "tune_controller.h"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsBackendMock;
using helix::AmsBackendToolChanger;
using helix::AmsState;
using helix::KlippyState;
using helix::SlotInfo;
using helix::lane_pa::applier;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

SpoolInfo spool_with_k(int id, std::optional<float> k) {
    SpoolInfo s;
    s.id = id;
    s.pressure_advance = k;
    return s;
}

/// The global API and PrinterState the applier reaches, with the Moonraker send in place.
struct ApplyFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPI api;

    ApplyFixture() : api(client, get_printer_state()) {
        get_printer_state().init_subjects(false);
        get_printer_state().set_klippy_state_sync(KlippyState::READY);
        client.connect("ws://mock/websocket", []() {}, []() {});
        set_moonraker_api(&api);
        applier().detach();
        applier().set_sender({});
    }
    ~ApplyFixture() override {
        applier().detach();
        applier().set_sender({});
        set_moonraker_api(nullptr);
        client.stop_temperature_simulation();
        client.disconnect();
    }
};

/// Every (extruder, K) the applier sends.
struct Sent {
    std::vector<std::pair<std::string, float>> calls;
    Sent() {
        applier().set_sender(
            [this](const std::string& extruder, float k) { calls.emplace_back(extruder, k); });
    }
};

/// Lanes over a database the lane records are written to.
struct LaneFixture : ApplyFixture {
    std::string temp_dir = helix::test::unique_temp_dir("helix_lane_pa");
    MockPrinter db;
    helix::ToolState& tools = helix::ToolState::instance();
    Sent sent;

    LaneFixture() {
        fs::create_directories(temp_dir);
        fs::remove(helix::app_constants::update::config_backup_fallback());
        fs::remove(helix::app_constants::update::legacy_config_backup_fallback());
        fs::remove(helix::app_constants::update::env_backup_fallback());
        helix::Config::get_instance()->init(temp_dir + "/settings.json");
        AmsState::instance().clear_backends();
        AmsState::instance().set_moonraker_api(&db.api);
        tools.deinit_subjects();
        tools.init_subjects(false);
    }
    ~LaneFixture() override {
        applier().detach();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().set_moonraker_api(nullptr);
        tools.deinit_subjects();
        helix::Config::get_instance()->clear_path();
        std::error_code ec;
        fs::remove_all(temp_dir, ec);
    }

    void pump() {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Put @p edit's changes on the lane feeding @p tool.
    template <typename Edit> void edit_lane(int tool, Edit edit) {
        const auto lane = AmsState::instance().lane_feeding_tool(tool);
        REQUIRE(lane.has_value());
        SlotInfo edited = lane->info;
        edit(edited);
        REQUIRE(AmsState::instance().commit_slot_edit(lane->slot, lane->info, edited).success());
    }
};

/// A two-tool changer, one extruder each, T0 on the carriage.
struct ChangerFixture : LaneFixture {
    ChangerFixture() {
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"extruder", "extruder1", "heater_bed"}));
        tools.init_tools(hw);
        auto changer = std::make_unique<AmsBackendToolChanger>(nullptr, nullptr);
        changer->set_discovered_tools({"T0", "T1"});
        AmsState::instance().set_backend(std::move(changer));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        REQUIRE(tools.tools().size() == 2);
        helix::ToolTopology mounted;
        mounted.tool_count = 2;
        mounted.active_tool = 0;
        mounted.tool_to_slot = {tools.tools()[0].backend_slot, tools.tools()[1].backend_slot};
        tools.set_ams_topology(mounted);
    }
};

/// Three lanes into one extruder, as a multi-material unit feeds a printer.
struct HubFixture : LaneFixture {
    HubFixture() {
        auto mock = std::make_unique<AmsBackendMock>(3);
        mock->set_operation_delay(0);
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        select_tool(0);
    }

    void select_tool(int active) {
        helix::ToolTopology topology;
        topology.tool_count = 3;
        topology.active_tool = active;
        topology.tool_to_slot = {0, 1, 2};
        topology.tool_extruder = {"extruder", "extruder", "extruder"};
        tools.set_ams_topology(topology);
    }
};

} // namespace

TEST_CASE_METHOD(ApplyFixture, "activating a spool applies its saved K while idle",
                 "[lane_pa][spoolman_sync]") {
    applier().on_spoolman_spool(spool_with_k(4, 0.0375f));
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0375");
}

TEST_CASE_METHOD(ApplyFixture, "a spool with no saved K or a running print sends nothing",
                 "[lane_pa][spoolman_sync]") {
    helix::tune::set_speed_percent(&api, 110);
    applier().on_spoolman_spool(spool_with_k(4, std::nullopt));
    CHECK(client.last_send_script() == "M220 S110");

    get_printer_state().update_from_status({{"print_stats", {{"state", "printing"}}}});
    helix::ui::UpdateQueue::instance().drain();
    applier().on_spoolman_spool(spool_with_k(4, 0.04f));
    CHECK(client.last_send_script() == "M220 S110");
    get_printer_state().update_from_status({{"print_stats", {{"state", "standby"}}}});
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ApplyFixture, "a tag reader's PA override keeps a spool's saved K unsent",
                 "[lane_pa][spoolman_sync][spool_tags]") {
    auto& tags = helix::spool_tags::controller();
    tags.attach([](const std::string&, const json&, std::function<void(const json&)> ok,
                   std::function<void(const std::string&)>) { ok(json::object()); },
                [](int, const helix::spool_tags::Scan&, auto) {});
    tags.update_from_status({{"lanetag_klipper", {{"contract", "1.0"}, {"pa_override", true}}}});
    helix::tune::set_speed_percent(&api, 110);
    applier().on_spoolman_spool(spool_with_k(4, 0.04f));
    CHECK(client.last_send_script() == "M220 S110");

    tags.update_from_status({{"lanetag_klipper", {{"pa_override", false}}}});
    applier().on_spoolman_spool(spool_with_k(4, 0.04f));
    tags.detach();
    CHECK(client.last_send_script() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.0400");
}

TEST_CASE_METHOD(ChangerFixture,
                 "a lane that starts feeding a tool applies its K to that tool's extruder",
                 "[lane_pa]") {
    applier().on_lanes_changed(); // what is there at connect
    REQUIRE(sent.calls.empty());

    edit_lane(1, [](SlotInfo& s) {
        s.spoolman_id = 0;
        s.local_spool_id = 7;
        s.pressure_advance = 0.045f;
        s.pressure_advance_source = "calibration";
    });
    applier().on_lanes_changed();
    REQUIRE(sent.calls.size() == 1);
    CHECK(sent.calls[0].first == "extruder1");
    CHECK(sent.calls[0].second == Catch::Approx(0.045f));

    // Nothing moved since: the same lane feeding is not a new activation.
    applier().on_lanes_changed();
    CHECK(sent.calls.size() == 1);
}

TEST_CASE_METHOD(ChangerFixture, "a lane's K already on the connect look is not sent",
                 "[lane_pa]") {
    edit_lane(0, [](SlotInfo& s) {
        s.local_spool_id = 7;
        s.pressure_advance = 0.045f;
    });
    applier().on_lanes_changed();
    applier().on_lanes_changed();
    CHECK(sent.calls.empty());
}

TEST_CASE_METHOD(ChangerFixture, "a lane starting to feed during a print sends nothing",
                 "[lane_pa]") {
    applier().on_lanes_changed();
    get_printer_state().update_from_status({{"print_stats", {{"state", "printing"}}}});
    pump();
    edit_lane(1, [](SlotInfo& s) {
        s.local_spool_id = 7;
        s.pressure_advance = 0.045f;
    });
    applier().on_lanes_changed();
    CHECK(sent.calls.empty());
    get_printer_state().update_from_status({{"print_stats", {{"state", "standby"}}}});
    pump();
}

TEST_CASE_METHOD(ChangerFixture, "a lane's K found on another nozzle is not applied", "[lane_pa]") {
    applier().on_lanes_changed();
    auto& temps = get_printer_state().temperature_state();
    temps.init_extruders({"extruder", "extruder1"});
    temps.update_from_status({{"extruder1", {{"nozzle_diameter", 0.6}}}});
    edit_lane(1, [](SlotInfo& s) {
        s.local_spool_id = 7;
        s.pressure_advance = 0.045f;
        s.pressure_advance_nozzle_mm = 0.4;
    });
    applier().on_lanes_changed();
    CHECK(sent.calls.empty());
}

TEST_CASE_METHOD(ChangerFixture, "the lane observers drive the applier", "[lane_pa]") {
    applier().attach();
    applier().on_lanes_changed();
    edit_lane(1, [](SlotInfo& s) {
        s.local_spool_id = 7;
        s.pressure_advance = 0.045f;
    });
    pump();
    REQUIRE(sent.calls.size() == 1);
    CHECK(sent.calls[0].first == "extruder1");
}

TEST_CASE_METHOD(HubFixture, "selecting another lane on a shared extruder applies that lane's K",
                 "[lane_pa]") {
    for (int tool : {0, 1, 2}) {
        edit_lane(tool, [tool](SlotInfo& s) {
            s.pressure_advance = 0.03f + 0.01f * static_cast<float>(tool);
            s.pressure_advance_source = "calibration";
        });
    }
    applier().on_lanes_changed(); // connect: T0 is in
    REQUIRE(sent.calls.empty());

    select_tool(2);
    applier().on_lanes_changed();
    REQUIRE(sent.calls.size() == 1);
    CHECK(sent.calls[0].first == "extruder");
    CHECK(sent.calls[0].second == Catch::Approx(0.05f));

    select_tool(1);
    applier().on_lanes_changed();
    REQUIRE(sent.calls.size() == 2);
    CHECK(sent.calls[1].second == Catch::Approx(0.04f));
}
