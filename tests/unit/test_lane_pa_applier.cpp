// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A lane's pressure advance K, applied at idle when the lane starts feeding an extruder:
// when Spoolman names an active spool, and when the lane feeding an extruder changes.
#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/cfs_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/unique_temp_dir.h"
#include "ams_backend_ace.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "discovery_steps.h"
#include "file_analysis.h"
#include "klippy_state.h"
#include "lane_pa_applier.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "pa_source.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "spool_tag_controller.h"
#include "spoolman_types.h"
#include "tool_state.h"
#include "tune_controller.h"

#include <chrono>
#include <filesystem>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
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

TEST_CASE_METHOD(ChangerFixture, "discovery attaches the applier on a printer with no Spoolman",
                 "[lane_pa][discovery_steps]") {
    get_printer_state().capabilities_state().set_spoolman_available(false);
    helix::PrinterDiscovery snapshot;
    const json status = json::object();
    helix::DiscoveryContext ctx{api,     client, api.hardware(), snapshot, status, nullptr, nullptr,
                                nullptr, 1,      false,          false};
    bool ran = false;
    for (const helix::DiscoveryStep& step : helix::discovery_tail_steps()) {
        if (std::string(step.name) == "spoolman_sync") {
            step.run(ctx);
            ran = true;
        }
    }
    REQUIRE(ran);
    applier().on_lanes_changed();

    edit_lane(1, [](SlotInfo& s) {
        s.spoolman_id = 0;
        s.local_spool_id = 7;
        s.pressure_advance = 0.045f;
    });
    pump();
    REQUIRE(sent.calls.size() == 1);
    CHECK(sent.calls[0].first == "extruder1");
    CHECK(sent.calls[0].second == Catch::Approx(0.045f));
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

namespace {

/// What the companion's table receives.
struct Scripts {
    std::vector<std::string> scripts; ///< each script as sent, its lines together
    std::vector<std::string> sent;    ///< every line of them, in order
    /// Acknowledge each script as it is sent, or hold the acknowledgments in `unacked`.
    bool hold = false;
    std::vector<std::function<void()>> unacked;
    Scripts() {
        applier().set_script_sender([this](const std::string& gcode, std::function<void()> done) {
            scripts.push_back(gcode);
            std::istringstream lines(gcode);
            for (std::string line; std::getline(lines, line);) {
                sent.push_back(line);
            }
            if (hold) {
                unacked.push_back(std::move(done));
            } else if (done) {
                done();
            }
        });
    }
    ~Scripts() {
        applier().set_script_sender({});
    }
};

helix::FileAnalysisRecord record_using(std::initializer_list<int> tools,
                                       std::optional<bool> sets_pa) {
    helix::FileAnalysisRecord record;
    for (const int tool : tools) {
        helix::FileAnalysisTool t;
        t.tool = tool;
        record.tools.push_back(t);
    }
    record.sets_pressure_advance = sets_pa;
    return record;
}

struct TableFixture : HubFixture {
    Scripts scripts;

    TableFixture() {
        applier().update_from_status({{"helix_lane_pa", {{"available", true}}}});
        edit_lane(0, [](SlotInfo& s) {
            s.spoolman_id = 0;
            s.pressure_advance = 0.045f;
        });
        edit_lane(1, [](SlotInfo& s) {
            s.spoolman_id = 0;
            s.pressure_advance = 0.0625f;
        });
    }
    ~TableFixture() override {
        applier().update_from_status({{"helix_lane_pa", {{"available", false}}}});
    }

    /// Hand the job's analysis over and let the lookups behind the table come back.
    void load(const std::string& file, const helix::FileAnalysisRecord& record) {
        applier().on_analysis(&db.api, file, record);
        for (int i = 0; i < 20 && scripts.sent.empty(); ++i) {
            pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        pump();
    }
};

} // namespace

TEST_CASE_METHOD(TableFixture, "a file that leaves pressure advance alone gets each lane's row",
                 "[lane_pa][lane_table]") {
    load("benchy.gcode", record_using({0, 1}, false));
    REQUIRE(scripts.sent.size() == 3);
    CHECK(scripts.sent[0] == "HELIX_PA_TABLE CLEAR=1");
    CHECK(scripts.sent[1] ==
          "HELIX_PA_TABLE FILE=benchy.gcode LANE=0 EXTRUDER=extruder PA=0.04500");
    CHECK(scripts.sent[2] ==
          "HELIX_PA_TABLE FILE=benchy.gcode LANE=1 EXTRUDER=extruder PA=0.06250");
}

TEST_CASE_METHOD(TableFixture, "a lane the job does not print from still gets its row",
                 "[lane_pa][lane_table]") {
    // Lane 1 feeds no tool of the file: a runout or endless-spool swap may load it mid-print.
    load("benchy.gcode", record_using({0}, false));
    pump();
    CHECK(scripts.sent ==
          std::vector<std::string>{
              "HELIX_PA_TABLE CLEAR=1",
              "HELIX_PA_TABLE FILE=benchy.gcode LANE=0 EXTRUDER=extruder PA=0.04500",
              "HELIX_PA_TABLE FILE=benchy.gcode LANE=1 EXTRUDER=extruder PA=0.06250"});
}

TEST_CASE_METHOD(TableFixture, "a file name with a space travels in quotes",
                 "[lane_pa][lane_table]") {
    load("two part.gcode", record_using({0}, false));
    REQUIRE(scripts.sent.size() == 3);
    CHECK(scripts.sent[1] ==
          "HELIX_PA_TABLE FILE=\"two part.gcode\" LANE=0 EXTRUDER=extruder PA=0.04500");
}

TEST_CASE("a parameter value is written the way Klipper's reader takes it back", "[lane_pa]") {
    using helix::lane_pa::script_param;
    // Each pair is what the companion's FILE= must read back as the left name.
    CHECK(script_param("benchy.gcode") == "benchy.gcode");
    CHECK(script_param("a=b.gcode") == "a=b.gcode");
    CHECK(script_param("sub/dir/x-1_2.gcode") == "sub/dir/x-1_2.gcode");
    CHECK(script_param("two part.gcode") == "\"two part.gcode\"");
    CHECK(script_param("it's.gcode") == "\"it's.gcode\"");
    CHECK(script_param("say \"hi\".gcode") == "\"say \\\"hi\\\".gcode\"");
    CHECK(script_param("a\\b.gcode") == "\"a\\\\b.gcode\"");
    CHECK(script_param("a#b;c.gcode") == "\"a#b;c.gcode\"");
    CHECK(script_param("Ünïcode.gcode") == "Ünïcode.gcode");
    CHECK_FALSE(script_param("").has_value());
    CHECK_FALSE(script_param("a\nb.gcode").has_value());
    CHECK_FALSE(script_param("a\tb.gcode").has_value());
}

TEST_CASE_METHOD(TableFixture, "a file name with quotes and an equals sign travels whole",
                 "[lane_pa][lane_table]") {
    load("a=b \"c\" it's.gcode", record_using({0}, false));
    REQUIRE(scripts.sent.size() == 3);
    CHECK(scripts.sent[1] == "HELIX_PA_TABLE FILE=\"a=b \\\"c\\\" it's.gcode\" LANE=0 "
                             "EXTRUDER=extruder PA=0.04500");
}

TEST_CASE_METHOD(TableFixture, "no table when the file owns pressure advance or says nothing",
                 "[lane_pa][lane_table]") {
    // No rows, and the table the companion may still hold from a start that never printed
    // is emptied.
    const std::vector<std::string> withdrawn = {"HELIX_PA_TABLE CLEAR=1"};
    SECTION("the file sets it") {
        applier().on_analysis(&db.api, "benchy.gcode", record_using({0, 1}, true));
        CHECK(scripts.sent == withdrawn);
    }
    SECTION("the analysis does not say") {
        applier().on_analysis(&db.api, "benchy.gcode", record_using({0, 1}, std::nullopt));
        CHECK(scripts.sent == withdrawn);
    }
    SECTION("a name that cannot travel in a command") {
        applier().on_analysis(&db.api, "a\nb.gcode", record_using({0, 1}, false));
        CHECK(scripts.sent == withdrawn);
    }
    SECTION("the companion is not there") {
        applier().update_from_status({{"helix_lane_pa", {{"available", false}}}});
        applier().on_analysis(&db.api, "benchy.gcode", record_using({0, 1}, false));
        CHECK(scripts.sent.empty());
    }
    for (int i = 0; i < 5; ++i) {
        pump();
    }
}

TEST_CASE_METHOD(TableFixture, "a K edited while the job runs resends only its row",
                 "[lane_pa][lane_table]") {
    load("benchy.gcode", record_using({0, 1}, false));
    REQUIRE(scripts.sent.size() == 3);
    scripts.sent.clear();

    edit_lane(1, [](SlotInfo& s) { s.pressure_advance = 0.07f; });
    applier().on_lanes_changed();
    REQUIRE(scripts.sent.size() == 1);
    CHECK(scripts.sent[0] ==
          "HELIX_PA_TABLE FILE=benchy.gcode LANE=1 EXTRUDER=extruder PA=0.07000");

    // Nothing changed since: nothing is sent again.
    applier().on_lanes_changed();
    CHECK(scripts.sent.size() == 1);
}

TEST_CASE_METHOD(TableFixture, "a lane on a nonlinear extruder gets no row",
                 "[lane_pa][lane_table]") {
    get_printer_state().temperature_state().init_extruders({"extruder"});
    get_printer_state().update_from_status(
        {{"extruder", {{"pressure_advance_model", "tanh"}, {"pressure_advance", 0.02}}}});
    pump();
    load("benchy.gcode", record_using({0, 1}, false));
    for (int i = 0; i < 5; ++i) {
        pump();
    }
    CHECK(scripts.sent == std::vector<std::string>{"HELIX_PA_TABLE CLEAR=1"});
}

TEST_CASE_METHOD(TableFixture, "a lane whose row goes away is withdrawn with the table resent",
                 "[lane_pa][lane_table]") {
    load("benchy.gcode", record_using({0, 1}, false));
    REQUIRE(scripts.sent.size() == 3);
    scripts.sent.clear();
    scripts.scripts.clear();

    // No K of its own, no Spoolman filament, no configured K to fall back on.
    edit_lane(1, [](SlotInfo& s) { s.pressure_advance.reset(); });
    applier().on_lanes_changed();
    // One script, so no lane change can land between the CLEAR and the rows.
    CHECK(scripts.scripts ==
          std::vector<std::string>{
              "HELIX_PA_TABLE CLEAR=1\n"
              "HELIX_PA_TABLE FILE=benchy.gcode LANE=0 EXTRUDER=extruder PA=0.04500"});
}

TEST_CASE_METHOD(TableFixture, "a start that never printed leaves no table behind",
                 "[lane_pa][lane_table]") {
    applier().attach();
    auto& print = get_printer_state().print_state();
    print.begin_preparing(helix::PrintJobRef{"benchy.gcode", "", ""});
    load("benchy.gcode", record_using({0, 1}, false));
    REQUIRE(scripts.sent.size() == 3);
    scripts.sent.clear();

    print.retire_preparing(helix::PreparingExit::Cancelled);
    pump();
    CHECK(scripts.sent == std::vector<std::string>{"HELIX_PA_TABLE CLEAR=1"});

    // The dead table is not sent again when a lane changes.
    scripts.sent.clear();
    edit_lane(1, [](SlotInfo& s) { s.pressure_advance = 0.07f; });
    applier().on_lanes_changed();
    pump();
    CHECK(scripts.sent.empty());
}

TEST_CASE_METHOD(TableFixture, "a start replaced by another leaves the new one's table alone",
                 "[lane_pa][lane_table]") {
    auto& print = get_printer_state().print_state();
    print.begin_preparing(helix::PrintJobRef{"old.gcode", "", ""});
    print.retire_preparing(helix::PreparingExit::Superseded);
    applier().attach();
    print.begin_preparing(helix::PrintJobRef{"benchy.gcode", "", ""});

    // The old start's retirement is still queued when the new job's table is made.
    load("benchy.gcode", record_using({0, 1}, false));
    CHECK(scripts.sent.size() == 3);
    print.retire_preparing(helix::PreparingExit::Cancelled);
    pump();
}

namespace {

/// The plugin's file analysis answering @p tools for any file, and the lane table's
/// companion present.
struct StartFixture : TableFixture {
    bool analysis_answers = true;

    StartFixture() {
        helix::PluginFeatureEntry entry;
        entry.version = helix::kFileAnalysisMinVersion;
        entry.available = true;
        entry.enabled = true;
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_installed(true);
        plugin.set_features({{helix::kFileAnalysisFeature, entry}});
        helix::MoonrakerClientMockTestAccess::set_method_handler(
            db.client, helix::kFileAnalysisRpc,
            [this](MoonrakerClientMock*, const json&,
                   helix::SharedCallback<void(const json&)> success_cb,
                   helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
                if (analysis_answers) {
                    success_cb(
                        json{{"result",
                              {{"status", "ready"},
                               {"analysis",
                                {{"schema", 1},
                                 {"filename", "benchy.gcode"},
                                 {"sets_pressure_advance", false},
                                 {"tools", json::array({{{"tool", 0}}, {{"tool", 1}}})}}}}}});
                }
                return true;
            });
    }
    ~StartFixture() override {
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_features({});
        plugin.set_installed(false);
    }

    /// Let the lookups behind the table come back until it has been sent.
    void wait_for_table() {
        for (int i = 0; i < 50 && scripts.sent.size() < 3; ++i) {
            pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        pump();
    }
};

} // namespace

TEST_CASE_METHOD(StartFixture, "the screen's print start waits for the lane table's acknowledgment",
                 "[lane_pa][lane_table]") {
    scripts.hold = true;
    bool started = false;
    applier().on_job_start(&db.api, "benchy.gcode", [&]() { started = true; });
    CHECK_FALSE(started);

    wait_for_table();
    REQUIRE(scripts.sent.size() == 3);
    REQUIRE(scripts.unacked.size() == 1);
    CHECK_FALSE(started);
    scripts.unacked[0]();
    CHECK(started);
}

TEST_CASE_METHOD(StartFixture, "the screen's print start goes at once when no table is coming",
                 "[lane_pa][lane_table]") {
    int started = 0;
    SECTION("the companion is not there") {
        applier().update_from_status({{"helix_lane_pa", {{"available", false}}}});
    }
    SECTION("the file's name cannot travel in a command") {
        applier().on_job_start(&db.api, "two\nlines.gcode", [&]() { ++started; });
        CHECK(started == 1);
        return;
    }
    applier().on_job_start(&db.api, "benchy.gcode", [&]() { ++started; });
    CHECK(started == 1);
    CHECK(scripts.sent.empty());
}

TEST_CASE_METHOD(StartFixture, "without the companion the job still learns what its file sets",
                 "[lane_pa][pa_source]") {
    applier().update_from_status({{"helix_lane_pa", {{"available", false}}}});
    int started = 0;
    applier().on_job_start(&db.api, "benchy.gcode", [&]() { ++started; });
    CHECK(started == 1);
    for (int i = 0; i < 50 && !applier().job_sets_pressure_advance(); ++i) {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(applier().job_sets_pressure_advance() == std::optional<bool>(false));
    CHECK(scripts.sent.empty());
}

TEST_CASE_METHOD(StartFixture,
                 "the screen's print start does not wait on an analysis that never comes",
                 "[lane_pa][lane_table]") {
    analysis_answers = false;
    int started = 0;
    applier().on_job_start(&db.api, "benchy.gcode", [&]() { ++started; });
    CHECK(started == 0);
    process_lvgl(helix::lane_pa::LanePaApplier::kTableWaitMs + 100);
    CHECK(started == 1);
    process_lvgl(helix::lane_pa::LanePaApplier::kTableWaitMs);
    CHECK(started == 1);
}

TEST_CASE_METHOD(StartFixture, "a held print start that is dropped never runs",
                 "[lane_pa][lane_table]") {
    scripts.hold = true;
    int started = 0;
    int dropped = 0;
    applier().on_job_start(&db.api, "benchy.gcode", [&]() { ++started; }, [&]() { ++dropped; });
    wait_for_table();
    REQUIRE(scripts.sent.size() == 3);

    SECTION("the printer goes") {
        applier().detach();
    }
    SECTION("a job started elsewhere takes the printer") {
        applier().on_job_start(&db.api, "other.gcode");
    }
    CHECK(dropped == 1);
    CHECK(started == 0);

    // Neither the late acknowledgments nor the wait running out start it.
    for (auto& ack : scripts.unacked) {
        ack();
    }
    process_lvgl(helix::lane_pa::LanePaApplier::kTableWaitMs + 100);
    CHECK(started == 0);
    CHECK(dropped == 1);
}

TEST_CASE_METHOD(HubFixture,
                 "at idle the configured K is known, so the source line names the config",
                 "[lane_pa][pa_source]") {
    helix::MoonrakerClientMockTestAccess::set_method_handler(
        db.client, "printer.objects.query",
        [](MoonrakerClientMock*, const json&, helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
            success_cb(
                json{{"result",
                      {{"status",
                        {{"configfile",
                          {{"settings", {{"extruder", {{"pressure_advance", 0.04}}}}}}}}}}}});
            return true;
        });
    CHECK_FALSE(applier().config_k("extruder").has_value());

    bool done = false;
    applier().refresh_lookups(&db.api, [&]() { done = true; });
    for (int i = 0; i < 50 && !done; ++i) {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(done);

    helix::pa_source::Inputs in;
    in.live_k = 0.04f;
    in.config_k = applier().config_k("extruder");
    REQUIRE(in.config_k.has_value());
    CHECK(helix::pa_source::classify(in).kind == helix::pa_source::Kind::Config);
    in.live_k = 0.05f;
    CHECK(helix::pa_source::classify(in).kind == helix::pa_source::Kind::ByHand);
}

TEST_CASE("each backend's lane is keyed the way the companion reads its status",
          "[lane_pa][lane_table]") {
    using helix::lane_pa::lane_key;
    // Each is what that backend's status names as loaded, as
    // moonraker-plugin/tests/test_helix_lane_pa.py reads it back.
    SECTION("AFC: the lane name") {
        helix::AmsBackendAfc afc(nullptr, nullptr);
        helix::AfcTestAccess::initialize_slots(afc, std::vector<std::string>{"lane1", "lane2"});
        CHECK(lane_key(afc, 1, 0) == "lane2");
    }
    SECTION("toolchanger: the tool's name, as the status names it after \"tool \"") {
        AmsBackendToolChanger changer(nullptr, nullptr);
        changer.set_discovered_tools({"T0", "T1"});
        CHECK(lane_key(changer, 1, 1) == "T1");
    }
    SECTION("ACE: the tool number") {
        helix::AmsBackendAce ace(nullptr, nullptr);
        CHECK(lane_key(ace, 4, 2) == "2");
    }
    SECTION("Happy Hare: the gate number") {
        helix::AmsBackendHappyHare hh(nullptr, nullptr);
        CHECK(lane_key(hh, 3, 1) == "3");
    }
    SECTION("CFS on the community box.py: the slot number") {
        helix::printer::AmsBackendCfs cfs(nullptr, nullptr);
        helix::CfsTestAccess::set_flat_fork(cfs, -1);
        CHECK(lane_key(cfs, 2, 0) == "2");
    }
    SECTION("CFS on Creality's firmware: none, its status names no loaded slot") {
        helix::printer::AmsBackendCfs cfs(nullptr, nullptr);
        CHECK(lane_key(cfs, 2, 0).empty());
    }
}

TEST_CASE_METHOD(HubFixture, "the companion is the current printer's", "[lane_pa][lane_table]") {
    applier().update_from_status({{"helix_lane_pa", {{"available", true}}}});
    SECTION("attaching keeps what this printer's status said") {
        applier().attach();
        CHECK(applier().companion_available());
    }
    SECTION("leaving the printer forgets it") {
        applier().detach();
        CHECK_FALSE(applier().companion_available());
    }
}
