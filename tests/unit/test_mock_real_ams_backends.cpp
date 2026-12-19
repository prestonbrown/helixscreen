// SPDX-License-Identifier: GPL-3.0-or-later

// HELIX_MOCK_AMS modes that are mock HARDWARE: MoonrakerClientMock publishes what
// the firmware does and answers its G-code, so --test runs the production backend.

#include "../../src/mock/moonraker_client_mock_internal.h"
#include "../lvgl_test_fixture.h"
#include "ams_backend.h"
#include "ams_dryer.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "gcode_response_lines.h"
#include "happy_hare_status_parse.h"
#include "json_utils.h"
#include "mock/moonraker_client_mock_impl.h"
#include "mock_persona.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_happy_hare.h"
#include "moonraker_discovery_sequence.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/scoped_runtime_config.h"

#include <algorithm>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

/// Every value a key took across the notify_status_update frames, in order.
class StatusFrames {
  public:
    std::function<void(const json&)> callback() {
        return [this](const json& n) {
            std::lock_guard<std::mutex> lock(mutex_);
            frames_.push_back(n);
        };
    }

    std::vector<json> all() {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_;
    }

    std::vector<json> values(const std::string& object, const std::string& field) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<json> out;
        for (const auto& f : frames_) {
            const auto& params = f["params"];
            if (params.is_array() && !params.empty() && params[0].contains(object) &&
                params[0][object].contains(field)) {
                out.push_back(params[0][object][field]);
            }
        }
        return out;
    }

  private:
    std::mutex mutex_;
    std::vector<json> frames_;
};

/// A mock client built under one HELIX_MOCK_AMS value, recording its frames.
struct MockHardware : LVGLTestFixture {
    helix::ScopedEnv ams;
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    StatusFrames frames;
    std::optional<MoonrakerClientMock> mock;

    explicit MockHardware(const char* mode) : ams("HELIX_MOCK_AMS", mode) {
        mock.emplace(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
        mock->register_notify_update(frames.callback());
    }
};

struct ToolChangerMock : MockHardware {
    ToolChangerMock() : MockHardware("toolchanger") {}
};

struct AfcMock : MockHardware {
    AfcMock() : MockHardware("afc") {}

    json lane(int n) {
        return mock->impl().afc_rig_status_json()["AFC_stepper lane" + std::to_string(n)];
    }
};

} // namespace

TEST_CASE("mock_hardware_backend: migrated modes run production, no mode stays on the mock",
          "[ams][mock]") {
    for (const char* mode :
         {"toolchanger", "tool_changer", "tc",          "afc",        "box_turtle",
          "boxturtle",   "ifs",          "ad5x",        "ad5x_ifs",   "snapmaker",
          "snapswap",    "u1",           "medusahc",    "indx",       "cfs",
          "happy_hare",  "hh",           "quattro_box", "afc_bmcu",   "ercf",
          "tradrack",    "kms",          "hh_qidi",     "hh_vivid",   "hh_other",
          "ace",         "mixed",        "multi",       "torture",    "stealth",
          "vivid",       "htlf",         "htlf_tc",     "afc_direct", "htlf_toolchanger"}) {
        CAPTURE(mode);
        CHECK(helix::mock::mock_hardware_backend(mode, nullptr) != nullptr);
    }
    CHECK(helix::mock::mock_hardware_backend("none", nullptr) == nullptr);
    // With no mode: a hardware persona, else Happy Hare where the persona publishes `mmu`.
    CHECK(helix::mock::mock_hardware_backend("", "creator5_zmod") != nullptr);
    CHECK(std::string(helix::mock::mock_hardware_backend("", "voron_24")) == "Happy Hare");
    CHECK(std::string(helix::mock::mock_hardware_backend("", nullptr)) == "Happy Hare");
    CHECK(helix::mock::mock_hardware_backend("", "cc1") == nullptr);
    CHECK(helix::mock::mock_hardware_backend("hh", "cc1") == nullptr);
    // A scenario only the mock backend serves keeps the default there; idle is no scenario.
    {
        helix::ScopedEnv state{"HELIX_MOCK_AMS_STATE", "grade"};
        CHECK(helix::mock::mock_hardware_backend("", nullptr) == nullptr);
        CHECK(helix::mock::mock_hardware_backend("happy_hare", nullptr) != nullptr);
        CHECK(helix::mock::mock_hardware_backend("hh_qidi", nullptr) != nullptr);
    }
    // A persona with no `mmu` keeps a named Happy Hare unit on the mock backend.
    CHECK(helix::mock::mock_hardware_backend("hh_qidi", "cc1") == nullptr);
    helix::ScopedEnv idle{"HELIX_MOCK_AMS_STATE", "idle"};
    CHECK(helix::mock::mock_hardware_backend("", nullptr) != nullptr);
}

namespace {
/// The default persona: Happy Hare 4 on a four-gate ERCF.
struct HappyHareMock : MockHardware {
    HappyHareMock() : MockHardware(nullptr) {}

    json mmu() {
        return mock->impl().happy_hare_mmu_status();
    }
    std::vector<json> actions() {
        return frames.values("mmu", "action");
    }
};
} // namespace

TEST_CASE_METHOD(HappyHareMock,
                 "Happy Hare mock: the default persona's ERCF, as the parser reads it",
                 "[ams][mock][happy_hare]") {
    const helix::PrinterDiscovery hw = mock->hardware();
    CHECK(hw.mmu_type() == helix::AmsType::HAPPY_HARE);
    const json status = mock->impl().happy_hare_status_json();
    CHECK(status["mmu_machine"]["happy_hare_version"] == "4.2.0");
    CHECK(status["mmu_machine"]["unit_0"]["environment_sensor"] == "temperature_sensor dryer");

    const auto d = helix::happy_hare::parse_mmu_status(mmu());
    CHECK(d.core.gate == 0);
    CHECK(d.core.tool == 0);
    CHECK(d.core.filament_loaded == true);
    CHECK(d.core.filament_pos == 10);
    REQUIRE(d.identity.gate_status);
    std::vector<int> gate_status;
    for (const auto& g : *d.identity.gate_status) {
        gate_status.push_back(g.value_or(-9));
    }
    CHECK(gate_status == std::vector<int>{1, 1, 1, 0});
    // Spools 1-4 of the mock Spoolman, the colours the mock backend showed.
    CHECK((*d.identity.color_rgb)[0] == 0x1A1A2Eu);
    CHECK((*d.identity.color_rgb)[2] == 0x00AEFFu);
    CHECK((*d.identity.material)[1] == "Silk PLA");
    CHECK((*d.identity.vendor)[2] == "Elegoo");
    CHECK((*d.identity.spool_id)[3] == 4);
    CHECK(d.topology.ttg_map == std::vector<int>{0, 1, 2, 3});
    CHECK(mock->impl().happy_hare_config_sections()["mmu_parameters"]["form_tip_macro"] ==
          "_MMU_FORM_TIP");
    // 4.2 gate weights; gate 4 (index 3) is empty but keeps its spool's weights.
    REQUIRE(d.identity.remaining_weight);
    CHECK((*d.identity.remaining_weight)[0] == 1000);
    CHECK((*d.identity.remaining_weight)[1] == 870);
    CHECK((*d.identity.initial_weight)[2] == 1000);
    // Development-only fields stay off by default.
    CHECK_FALSE(d.drying_cycles);
    CHECK_FALSE(mock->impl().happy_hare_config_sections()["mmu_parameters"].contains(
        "endless_spool_auto_groups"));
}

// A value cut at its first space never echoes the write, so a spool from a two-word brand
// reads as unconfirmed.
TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: a quoted gate map value keeps its spaces",
                 "[ams][mock][happy_hare]") {
    REQUIRE(mock->gcode_script("MMU_GATE_MAP GATE=1 VENDOR=\"Bambu Lab\" MATERIAL=PLA") == 0);
    const auto d = helix::happy_hare::parse_mmu_status(mmu());
    REQUIRE(d.identity.vendor);
    CHECK((*d.identity.vendor)[1] == "Bambu Lab");
    CHECK((*d.identity.material)[1] == "PLA");
}

TEST_CASE("Happy Hare mock: HELIX_MOCK_HH_DEVELOPMENT publishes development-only fields",
          "[ams][mock][happy_hare]") {
    helix::ScopedEnv development{"HELIX_MOCK_HH_DEVELOPMENT", "1"};
    HappyHareMock hh;
    const auto d = helix::happy_hare::parse_mmu_status(hh.mmu());
    REQUIRE(d.drying_cycles);
    REQUIRE(d.drying_cycles->size() == 1);
    CHECK_FALSE((*d.drying_cycles)[0]);
    CHECK(hh.mock->impl()
              .happy_hare_config_sections()["mmu_parameters"]["endless_spool_auto_groups"] == 1);
}

TEST_CASE("Happy Hare mock: sensors follow the position, and an env var contradicts one",
          "[ams][mock][happy_hare][path-sensors]") {
    const auto reading = [](const helix::happy_hare::MmuStatusDelta& d, const std::string& name) {
        REQUIRE(d.sensors);
        for (const auto& [n, v] : d.sensors->readings) {
            if (n == name) {
                return v;
            }
        }
        FAIL("no reading for " << name);
        return std::optional<bool>{};
    };
    SECTION("loaded: every sensor on the route reads filament") {
        HappyHareMock hh;
        const auto d = helix::happy_hare::parse_mmu_status(hh.mmu());
        CHECK(reading(d, "mmu_shared_exit") == true);
        CHECK(reading(d, "extruder") == true);
        CHECK(reading(d, "toolhead") == true);
        CHECK_FALSE(d.homing);
    }
    SECTION("HELIX_MOCK_HH_SENSOR_CONFLICT flips one, _DISABLED nulls another") {
        helix::ScopedEnv conflict{"HELIX_MOCK_HH_SENSOR_CONFLICT", "toolhead"};
        helix::ScopedEnv disabled{"HELIX_MOCK_HH_SENSOR_DISABLED", "extruder"};
        HappyHareMock hh;
        const auto d = helix::happy_hare::parse_mmu_status(hh.mmu());
        CHECK(reading(d, "toolhead") == false);
        CHECK(reading(d, "extruder") == std::nullopt);
        CHECK(reading(d, "mmu_shared_exit") == true);
    }
    SECTION("HELIX_MOCK_HH_HOMING holds a 4.3 homing move on a sensor") {
        helix::ScopedEnv development{"HELIX_MOCK_HH_DEVELOPMENT", "1"};
        helix::ScopedEnv homing{"HELIX_MOCK_HH_HOMING", "toolhead"};
        HappyHareMock hh;
        const auto d = helix::happy_hare::parse_mmu_status(hh.mmu());
        REQUIRE(d.homing);
        CHECK(d.homing->endstops == std::vector<std::string>{"toolhead"});
    }
}

namespace {
/// Every console line the mock prints from here on.
struct ConsoleLines {
    std::vector<std::string> lines;
    explicit ConsoleLines(MoonrakerClientMock& mock) {
        mock.register_method_callback(
            "notify_gcode_response", "hh_console_test", [this](const json& msg) {
                helix::for_each_gcode_response_line(
                    msg, [this](const std::string& line) { lines.push_back(line); });
            });
    }
};
} // namespace

TEST_CASE_METHOD(HappyHareMock,
                 "Happy Hare mock: MMU_HEATER dries every gate and prints its report",
                 "[ams][mock][happy_hare][drying_report]") {
    CHECK(mock->impl().happy_hare_config_sections()["mmu_unit unit0"]["filament_heater"] ==
          "mmu_heater");
    ConsoleLines console(*mock);
    REQUIRE(mock->gcode_script("MMU_HEATER DRY=1 TEMP=35 TIMER=300 HUMIDITY=15") == 0);
    CHECK(mmu()["drying_state"] == json::array({"active", "active", "active", "active"}));
    REQUIRE_FALSE(console.lines.empty());
    const auto report = helix::happy_hare::parse_drying_report(console.lines.back());
    REQUIRE(report);
    CHECK(report->gates == std::vector<int>{0, 1, 2, 3});
    CHECK(report->time_min == 300);
    // The mock's reactor clock stands still without the simulation thread.
    CHECK(report->remaining_min == 300);
    CHECK(report->humidity_target == 15.0f);
    CHECK(report->temp_c == 35.0f);

    REQUIRE(mock->gcode_script("MMU_HEATER STOP=1") == 0);
    CHECK(mmu()["drying_state"][0] == "");
}

TEST_CASE("Happy Hare mock: HELIX_MOCK_HH_DRYING runs a cycle nobody reported",
          "[ams][mock][happy_hare][drying_report]") {
    helix::ScopedEnv drying{"HELIX_MOCK_HH_DRYING", "35,300,15"};
    HappyHareMock hh;
    CHECK(hh.mmu()["drying_state"][0] == "active");
    // Only the status form of the report, printed when asked, describes it.
    ConsoleLines console(*hh.mock);
    REQUIRE(hh.mock->gcode_script("MMU_HEATER") == 0);
    REQUIRE(console.lines.size() == 1);
    CHECK(console.lines[0].rfind("// MMU is in filament drying cycle:", 0) == 0);
    const auto report = helix::happy_hare::parse_drying_report(console.lines[0]);
    REQUIRE(report);
    CHECK(report->remaining_min == 300);
    CHECK(report->humidity_target == 15.0f);
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: a move's rpc answers when the move ends",
                 "[ams][mock][happy_hare]") {
    // Klipper answers MMU_UNLOAD, MMU_LOAD and T<n> only when they finish; a
    // command that moves nothing answers at once.
    int answers = 0;
    auto answered = [&answers](const json&) { ++answers; };
    mock->send_jsonrpc("printer.gcode.script", json{{"script", "MMU_UNLOAD"}}, answered);
    CHECK(answers == 0);
    process_lvgl(3000);
    CHECK(mmu()["filament"] == "Unloaded");
    CHECK(answers == 1);

    mock->send_jsonrpc("printer.gcode.script", json{{"script", "T2"}}, answered);
    CHECK(answers == 1);
    process_lvgl(3000);
    CHECK(mmu()["filament"] == "Loaded");
    CHECK(answers == 2);

    mock->send_jsonrpc("printer.gcode.script", json{{"script", "MMU_CHECK_GATE"}}, answered);
    CHECK(answers == 3);
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: unload, load and T<n> step through the path",
                 "[ams][mock][happy_hare]") {
    REQUIRE(mock->gcode_script("MMU_UNLOAD") == 0);
    // A move refuses a second one until it ends.
    CHECK(mock->gcode_script("MMU_LOAD") != 0);
    process_lvgl(3000);
    CHECK(mmu()["filament"] == "Unloaded");
    CHECK(mmu()["filament_pos"] == 0);
    CHECK(actions().front() == "Forming Tip");
    CHECK(actions().back() == "Idle");

    REQUIRE(mock->gcode_script("MMU_SELECT GATE=3") == 0);
    process_lvgl(3000);
    CHECK(mock->gcode_script("MMU_LOAD") != 0); // gate 3 is empty
    REQUIRE(mock->gcode_script("MMU_SELECT GATE=2") == 0);
    process_lvgl(3000);
    // MMU_LOAD loads the selected gate whatever GATE says, as Happy Hare does.
    REQUIRE(mock->gcode_script("MMU_LOAD GATE=1") == 0);
    process_lvgl(3000);
    CHECK(mmu()["gate"] == 2);
    CHECK(mmu()["tool"] == 2);
    CHECK(mmu()["filament"] == "Loaded");
    const auto positions = frames.values("mmu", "filament_pos");
    CHECK(std::count(positions.begin(), positions.end(), json(5)) == 1);
    CHECK(mock->gcode_script("MMU_LOAD") != 0); // already loaded

    // T1 unloads gate 2 and loads gate 1 through the tool map.
    REQUIRE(mock->gcode_script("MMU_TTG_MAP TOOL=1 GATE=0") == 0);
    REQUIRE(mock->gcode_script("T1") == 0);
    process_lvgl(6000);
    CHECK(mmu()["gate"] == 0);
    CHECK(mmu()["tool"] == 1);
    CHECK(mmu()["filament_pos"] == 10);
    CHECK(mock->gcode_script("T9") != 0);
}

TEST_CASE_METHOD(HappyHareMock,
                 "Happy Hare mock: save_variables holds each gate's calibrated bowden length",
                 "[ams][mock][happy_hare]") {
    json status;
    mock->send_jsonrpc("printer.objects.query",
                       {{"objects", {{"save_variables", nullptr}, {"configfile", nullptr}}}},
                       [&status](const json& reply) {
                           if (const auto* s =
                                   helix::json_util::find_path(reply, "result", "status"))
                               status = *s;
                       });
    REQUIRE(helix::json_util::find_path(status, "save_variables", "variables"));
    const json variables = status["save_variables"]["variables"];
    REQUIRE(variables.contains("mmu_unit0_bowden_lengths"));
    const json& lengths = variables["mmu_unit0_bowden_lengths"];
    REQUIRE(lengths.size() == mmu()["gate_status"].size());
    CHECK(lengths[0] == 550.0);
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: gate map, eject, select and endless spool edits",
                 "[ams][mock][happy_hare]") {
    REQUIRE(mock->gcode_script("MMU_GATE_MAP GATE=1 MATERIAL=PETG COLOR=00FF00 NAME=Green "
                               "VENDOR=Prusament SPOOLID=-1 QUIET=1") == 0);
    json m = mmu();
    CHECK(m["gate_material"][1] == "PETG");
    CHECK(m["gate_color_rgb"][1] == 0x00FF00);
    CHECK(m["gate_color"][1] == "00FF00");
    CHECK(m["gate_name"][1] == "Green");
    CHECK(m["gate_vendor"][1] == "Prusament");
    CHECK(m["gate_spool_id"][1] == -1);
    CHECK(frames.values("mmu", "gate_material").back()[1] == "PETG");
    REQUIRE(mock->gcode_script("MMU_GATE_MAP GATE=1 MATERIAL= COLOR=") == 0);
    CHECK(mmu()["gate_material"][1] == "");
    // TEMP=0 keeps the temperature; WEIGHT= and INITIAL_WEIGHT= (4.2) set the weights.
    const json temp = mmu()["gate_temperature"][1];
    REQUIRE(mock->gcode_script("MMU_GATE_MAP GATE=1 WEIGHT=420 INITIAL_WEIGHT=750 TEMP=0") == 0);
    CHECK(mmu()["gate_temperature"][1] == temp);
    CHECK(mmu()["gate_remaining_weight"][1] == 420);
    CHECK(mmu()["gate_initial_weight"][1] == 750);
    REQUIRE(mock->gcode_script("MMU_GATE_MAP GATE=3 AVAILABLE=1 TEMP=0 QUIET=1") == 0);
    CHECK(mmu()["gate_status"][3] == 1);

    REQUIRE(mock->gcode_script("MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,1,2,3") == 0);
    REQUIRE(mock->gcode_script("MMU_ENDLESS_SPOOL ENABLE=0 QUIET=1") == 0);
    CHECK(mmu()["endless_spool_groups"] == json::array({2, 1, 2, 3}));
    CHECK(mmu()["endless_spool_enabled"] == false);
    CHECK(mock->gcode_script("MMU_ENDLESS_SPOOL GROUPS=1,2") != 0);

    // Selecting needs an empty toolhead. MMU_EJECT on the loaded gate only
    // unloads it, as Happy Hare does; FORCE=1 unloads it and ejects.
    CHECK(mock->gcode_script("MMU_SELECT GATE=2") != 0);
    REQUIRE(mmu()["gate"] == 0);
    REQUIRE(mock->gcode_script("MMU_EJECT GATE=0") == 0);
    process_lvgl(3000);
    CHECK(mmu()["filament"] == "Unloaded");
    CHECK(mmu()["gate_status"][0] != 0);
    REQUIRE(mock->gcode_script("MMU_LOAD") == 0);
    process_lvgl(3000);
    REQUIRE(mmu()["filament"] == "Loaded");
    REQUIRE(mock->gcode_script("MMU_EJECT GATE=0 FORCE=1") == 0);
    process_lvgl(3000);
    CHECK(mmu()["gate_status"][0] == 0);
    CHECK(mmu()["filament"] == "Unloaded");
    REQUIRE(mock->gcode_script("MMU_PRELOAD GATE=0") == 0);
    CHECK(mmu()["gate_status"][0] == 1);
    REQUIRE(mock->gcode_script("MMU_SELECT_BYPASS") == 0);
    process_lvgl(1500);
    CHECK(mmu()["gate"] == -2);
    REQUIRE(mock->gcode_script("MMU_SELECT GATE=2") == 0);
    process_lvgl(1500);
    CHECK(mmu()["gate"] == 2);

    REQUIRE(mock->gcode_script("MMU_SYNC_FEEDBACK ENABLE=0") == 0);
    REQUIRE(mock->gcode_script("MMU_FAN FAN_FORCED=1") == 0);
    CHECK(mmu()["sync_feedback_enabled"] == false);
    CHECK(mmu()["fans"][0]["modes"][0] == 1);
    helix::ScopedEnv grade{"HELIX_MOCK_AMS_STATE", "grade"}; // AmsBackendMock runs: generic T<n>
    CHECK(mock->gcode_script("T9") == 0);
}

TEST_CASE_METHOD(ToolChangerMock, "toolchanger mock: discovery claims the changer, not Happy Hare",
                 "[ams][mock][toolchanger]") {
    const helix::PrinterDiscovery hw = mock->hardware();
    CHECK(hw.has_tool_changer());
    CHECK(hw.mmu_type() != helix::AmsType::HAPPY_HARE);
    CHECK(hw.tool_names().size() == 4);
    // Identity lives in the T<n> lane records, mirroring Spoolman spools 1-4.
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const json rec = mock->mock_db_get("lane_data", "T" + std::to_string(i));
        REQUIRE(rec.is_object());
        CHECK(rec["spoolman_id"] == i + 1);
    }
    CHECK(mock->mock_db_get("lane_data", "T0")["color"] == "#1A1A2E");
}

TEST_CASE_METHOD(ToolChangerMock, "toolchanger mock: SELECT_TOOL swaps, UNSELECT_TOOL parks",
                 "[ams][mock][toolchanger]") {
    REQUIRE(mock->toolchanger_tool() == 0);

    REQUIRE(mock->gcode_script("SELECT_TOOL TOOL=\"tool T2\"") == 0);
    process_lvgl(2000);
    CHECK(mock->toolchanger_tool() == 2);
    const auto statuses = frames.values("toolchanger", "status");
    REQUIRE(statuses.size() >= 2);
    CHECK(statuses.front() == "changing");
    CHECK(statuses.back() == "ready");
    CHECK(frames.values("toolchanger", "tool_number").back() == 2);

    REQUIRE(mock->gcode_script("UNSELECT_TOOL") == 0);
    process_lvgl(2000);
    CHECK(mock->toolchanger_tool() == -1);
    CHECK(frames.values("toolchanger", "tool_number").back() == -1);

    // A tool the changer does not have is refused, and nothing moves.
    CHECK(mock->gcode_script("SELECT_TOOL T=7") != 0);
    CHECK(mock->toolchanger_tool() == -1);
}

TEST_CASE_METHOD(AfcMock, "AFC mock: discovery claims AFC on one Box Turtle, lane 1 tooled",
                 "[ams][mock][afc]") {
    const helix::PrinterDiscovery hw = mock->hardware();
    CHECK(hw.mmu_type() == helix::AmsType::AFC);
    const json status = mock->impl().afc_rig_status_json();
    CHECK(status["AFC_BoxTurtle Turtle_1"]["lanes"].size() == 4);
    CHECK(status["AFC"]["current_load"] == "lane1");
    CHECK(lane(1)["status"] == "Tooled");
    CHECK(lane(1)["color"] == "#1A1A2E");
    CHECK(lane(1)["spool_id"] == 1);
    // Lane 4 is the unlinked, weightless lane.
    CHECK(lane(4)["spool_id"].is_null());
    CHECK(lane(4)["weight"].is_null());
    CHECK(lane(2)["status"] == "Loaded");
    // AFC 1.2.16: a lane's tools are a list beside the one in use, and a lane staged at
    // its hub reads loaded_to_hub while it waits.
    CHECK(lane(1)["map"] == json::array({"T0"}));
    CHECK(lane(1)["current_map"] == "T0");
    CHECK(lane(2)["loaded_to_hub"] == true);
}

TEST_CASE("AFC mock: a lane staging at an ACE already reads Loaded", "[ams][mock][afc]") {
    // Lane 2's spool is in, its filament short of the load sensor. AFC_ACE.py takes the
    // ACE's ready slot as loaded; a Box Turtle waits for its load sensor.
    auto [mode, key, status] = GENERATE(table<const char*, const char*, const char*>({
        {"afc", "AFC_stepper lane2", "None"},
        {"afc_ace", "AFC_lane lane2", "Loaded"},
        {"stealth", "AFC_lane lane2", "Loaded"},
    }));
    CAPTURE(mode);
    helix::ScopedEnv fill{"HELIX_MOCK_AMS_FILL", "100,staging"};
    MockHardware rig(mode);
    const json lane = rig.mock->impl().afc_rig_status_json()[key];
    REQUIRE(lane["prep"] == true);
    REQUIRE(lane["load"] == false);
    CHECK(lane["status"] == status);
}

TEST_CASE("AFC mock: a rig's ACE 2 publishes as one and reports what it is doing",
          "[ams][mock][afc]") {
    MockHardware rig("stealth");
    const auto ace = [&rig] { return rig.mock->impl().afc_rig_status_json()["AFC_ACE2 Ace2_1"]; };
    REQUIRE(rig.mock->impl().afc_rig_status_json()["AFC"]["units"][0] == "ACE2 Ace2_1");
    CHECK(ace()["ace_status"] == "ready");
    CHECK(ace()["ace_action"] == "");
    CHECK(ace()["ace_dryer"] == "stop");

    REQUIRE(rig.mock->gcode_script("_MOCK_ACE_ACTION LANE=lane2 ACTION=feeding") == 0);
    CHECK(ace()["ace_status"] == "busy");
    CHECK(ace()["ace_action"] == "feeding(slot 1)");

    REQUIRE(rig.mock->gcode_script("_MOCK_ACE_ACTION LANE=lane2") == 0);
    CHECK(ace()["ace_status"] == "ready");
    CHECK(ace()["ace_action"] == "");
    // A lane of no ACE has no slot to act on.
    CHECK(rig.mock->gcode_script("_MOCK_ACE_ACTION LANE=lane5 ACTION=feeding") != 0);
}

TEST_CASE("AFC mock: a first lane with no spool is not the loaded one", "[ams][mock][afc]") {
    const char* fill = GENERATE("empty", "ghost");
    CAPTURE(fill);
    helix::ScopedEnv fill_env{"HELIX_MOCK_AMS_FILL", fill};
    AfcMock afc;
    const json status = afc.mock->impl().afc_rig_status_json();
    CHECK(status["AFC"]["current_load"].is_null());
    CHECK(afc.lane(1)["status"] != "Tooled");
    CHECK(status["AFC_extruder extruder"]["lane_loaded"].is_null());
}

TEST_CASE_METHOD(AfcMock, "AFC mock: load, T<n> and unload move the toolhead lane",
                 "[ams][mock][afc]") {
    REQUIRE(mock->gcode_script("CHANGE_TOOL LANE=lane3") == 0);
    CHECK(frames.values("AFC", "current_state").back() == "Loading");
    process_lvgl(2000);
    CHECK(mock->impl().afc_rig_status_json()["AFC"]["current_load"] == "lane3");
    CHECK(lane(3)["tool_loaded"] == true);
    CHECK(lane(1)["tool_loaded"] == false);
    CHECK(frames.values("AFC", "current_state").back() == "Idle");

    // T1 resolves through the lane map: lane2 carries T1.
    REQUIRE(mock->gcode_script("T1") == 0);
    process_lvgl(2000);
    CHECK(mock->impl().afc_rig_status_json()["AFC_extruder extruder"]["lane_loaded"] == "lane2");

    REQUIRE(mock->gcode_script("TOOL_UNLOAD") == 0);
    process_lvgl(2000);
    CHECK(mock->impl().afc_rig_status_json()["AFC"]["current_load"].is_null());

    CHECK(mock->gcode_script("CHANGE_TOOL LANE=lane9") != 0);
    CHECK(mock->gcode_script("T7") != 0);
}

TEST_CASE_METHOD(AfcMock, "AFC mock: lane edits and eject republish the lane", "[ams][mock][afc]") {
    REQUIRE(mock->gcode_script("SET_COLOR LANE=lane2 COLOR=00FF00") == 0);
    REQUIRE(mock->gcode_script("SET_MATERIAL LANE=lane2 MATERIAL=PETG") == 0);
    REQUIRE(mock->gcode_script("SET_MAP LANE=lane2 MAP=T3") == 0);
    CHECK(lane(2)["color"] == "#00FF00");
    CHECK(lane(2)["material"] == "PETG");
    CHECK(lane(2)["map"] == json::array({"T3"}));
    CHECK(lane(2)["current_map"] == "T3");
    CHECK(frames.values("AFC_stepper lane2", "color").back() == "#00FF00");

    // The lane motor winds lane 4 back over seconds before it reads empty.
    REQUIRE(mock->gcode_script("LANE_UNLOAD LANE=lane4") == 0);
    CHECK(lane(4)["status"] == "Ejecting");
    CHECK(lane(4)["prep"] == true);
    process_lvgl(10000);
    CHECK(lane(4)["status"] == "None");
    CHECK(lane(4)["prep"] == false);
}

// The order a V0's ACE 2 published a spool pushed in, and an eject, in: AFC's state, lane 4's
// status, prep and load, and the ACE's action, one entry per change.
namespace {
struct AceRigMock : MockHardware {
    AceRigMock() : MockHardware("afc_ace") {}
};
} // namespace

TEST_CASE_METHOD(AceRigMock,
                 "AFC mock: an ACE lane stages and ejects in the order a real ACE publishes",
                 "[ams][mock][afc][ace_motion]") {
    const json rig = mock->impl().afc_rig_status_json();
    std::string ace_key;
    for (const auto& [key, value] : rig.items())
        if (value.is_object() && value.contains("ace_action"))
            ace_key = key;
    REQUIRE_FALSE(ace_key.empty());
    std::string lane_key;
    for (const auto& [key, value] : rig.items())
        if (key.size() > 6 && key.compare(key.size() - 6, 6, " lane4") == 0)
            lane_key = key;
    REQUIRE_FALSE(lane_key.empty());
    // One line per frame that changed something.
    const auto replay = [&](const char* gcode) {
        const size_t before = frames.all().size();
        REQUIRE(mock->gcode_script(gcode) == 0);
        process_lvgl(12000);
        std::vector<std::string> seen;
        std::string state = mock->impl().afc_rig_status_json()["AFC"]["current_state"];
        const auto published = frames.all();
        for (size_t i = before; i < published.size(); ++i) {
            const json& p = published[i]["params"][0];
            if (p.contains("AFC") && p["AFC"].contains("current_state"))
                state = p["AFC"]["current_state"];
            if (!p.contains(lane_key) || !p.contains(ace_key))
                continue;
            const json& l = p[lane_key];
            std::string line = state + " " + l["status"].get<std::string>() +
                               (l["prep"].get<bool>() ? " prep" : "") +
                               (l["load"].get<bool>() ? " load" : "") + " [" +
                               p[ace_key]["ace_action"].get<std::string>() + "]";
            if (seen.empty() || seen.back() != line)
                seen.push_back(line);
        }
        return seen;
    };

    CHECK(replay("LANE_UNLOAD LANE=lane4") == std::vector<std::string>{
                                                  "Ejecting Ejecting prep load []",
                                                  "Ejecting Ejecting prep load [rollback(slot 3)]",
                                                  "Ejecting Ejecting prep load []",
                                                  "Idle None prep []",
                                                  "Idle None []",
                                              });
    CHECK(replay("_MOCK_LANE_STAGE LANE=lane4") == std::vector<std::string>{
                                                       "Idle None []",
                                                       "Idle Loaded prep []",
                                                       "Idle Loaded prep [feeding(slot 3)]",
                                                       "Idle Loaded prep []",
                                                       "Idle Loaded prep load []",
                                                   });
}

TEST_CASE("IFS mock: the stock AD5X is native Z-Mod's four-port IFS, port 1 in the head",
          "[ams][mock][ad5x]") {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", "ifs"};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::FLASHFORGE_AD5X);
    CHECK(mock.hardware().mmu_type() == helix::AmsType::AD5X_IFS);

    const json color = mock.impl().zmod_color_status();
    REQUIRE(color["slots"].size() == 4);
    CHECK(color["slots"][0]["HEX"] == "000000");
    CHECK(color["slots"][2]["HEX"] == "8000FF");
    CHECK(color["active_tool_id"] == 0);
    const json ifs = mock.impl().zmod_ifs_status();
    CHECK(ifs["color_limit"] == 4);
    CHECK(ifs["Chan"] == 1);
    CHECK(ifs["Ports"] == json::array({true, true, true, true}));

    REQUIRE(mock.gcode_script("_IFS_REMOVE_CURRENT_PRUTOK") == 0);
    CHECK(mock.impl().zmod_color_status()["active_tool_id"] == -1);
    REQUIRE(mock.gcode_script("INSERT_PRUTOK_IFS PRUTOK=3") == 0);
    CHECK(mock.impl().zmod_ifs_status()["Chan"] == 3);
    CHECK(mock.impl().zmod_color_status()["extruder_sensor"] == true);
}

TEST_CASE("SnapSwap mock: a stock U1's four heads, swap, unload and re-tag",
          "[ams][mock][snapmaker]") {
    // Built under the persona whose default this is.
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", nullptr};
    helix::ScopedEnv u1{"HELIX_MOCK_PRINTER", "snapmaker_u1"};
    MoonrakerClientMock u1_mock(MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0);
    CHECK(u1_mock.hardware().mmu_type() == helix::AmsType::SNAPMAKER);

    json status = u1_mock.impl().u1_snapswap_status_json();
    CHECK(status["print_task_config"]["filament_color_rgba"][0] == "1E9E4AFF");
    CHECK(status["filament_detect"]["info"][3]["ARGB_COLOR"] == 0xFFF08000u);
    CHECK(status["extruder"]["active_pin"] == true);
    CHECK(status["extruder2"]["park_pin"] == true);

    u1_mock.gcode_script("T2");
    status = u1_mock.impl().u1_snapswap_status_json();
    CHECK(status["extruder2"]["active_pin"] == true);
    CHECK(status["extruder"]["park_pin"] == true);

    REQUIRE(u1_mock.gcode_script("AUTO_FEEDING EXTRUDER=3 UNLOAD=1") == 0);
    CHECK(u1_mock.impl().u1_snapswap_status_json()["print_task_config"]["filament_exist"][3] ==
          false);

    REQUIRE(u1_mock.gcode_script("SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=1 VENDOR=Generic "
                                 "FILAMENT_TYPE=PETG FILAMENT_COLOR_RGBA=112233FF") == 0);
    const json ptc = u1_mock.impl().u1_snapswap_status_json()["print_task_config"];
    CHECK(ptc["filament_type"][1] == "PETG");
    CHECK(ptc["filament_vendor"][1] == "Generic");
    CHECK(ptc["filament_color_rgba"][1] == "112233FF");
}

TEST_CASE("SnapSwap mock: an empty port reads as the real U1 reports it",
          "[ams][mock][snapmaker][empty_port]") {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", nullptr};
    helix::ScopedEnv u1{"HELIX_MOCK_PRINTER", "snapmaker_u1"};
    helix::ScopedEnv empty{"HELIX_MOCK_U1_EMPTY_PORTS", "2"};
    MoonrakerClientMock u1_mock(MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0);
    const json status = u1_mock.impl().u1_snapswap_status_json();
    // The feeder: no filament at the port, waiting for an insert.
    CHECK(status["filament_feed right"]["extruder2"]["filament_detected"] == false);
    CHECK(status["filament_feed right"]["extruder2"]["channel_state"] == "wait_insert");
    // The head's record forgets its filament, and the reader has no tag.
    const json& ptc = status["print_task_config"];
    CHECK(ptc["filament_exist"][2] == false);
    CHECK(ptc["filament_type"][2] == "NONE");
    CHECK(ptc["filament_vendor"][2] == "NONE");
    CHECK(status["filament_detect"]["info"][2]["MAIN_TYPE"] == "NONE");
    // The toolhead switch reads empty too; the other heads keep theirs.
    CHECK_FALSE(helix::sim::mock_filament_sensor_env_state("e2_filament").filament_detected);
    CHECK(helix::sim::mock_filament_sensor_env_state("e1_filament").filament_detected);
    CHECK(ptc["filament_exist"][1] == true);
    CHECK(ptc["filament_type"][1] != "NONE");
}

TEST_CASE("SnapSwap mock: a runout continues on the head the empty one is labelled after",
          "[ams][mock][snapmaker][runout_other_head]") {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", nullptr};
    helix::ScopedEnv u1{"HELIX_MOCK_PRINTER", "snapmaker_u1"};
    MoonrakerClientMock u1_mock(MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0);
    // The plan's script for head 0 running out and head 3 chosen, Auto-Replenish off.
    const std::string script =
        "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=1\n"
        "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=\"Snapmaker\" FILAMENT_TYPE=PLA "
        "FILAMENT_SUBTYPE=Basic COLOR_NUMS=1 COLORS=F08000 MULTI_MODE=0 ALPHA=255 FORCE=1\n"
        "INNER_AUTO_REPLENISH_FILAMENT EXTRUDER=0\n"
        "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0";
    REQUIRE(u1_mock.gcode_script("SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0") == 0);

    REQUIRE(u1_mock.start_print_internal("3DBenchy.gcode"));
    REQUIRE(u1_mock.gcode_script("PAUSE") == 0);
    REQUIRE(u1_mock.get_print_phase() == MoonrakerClientMock::MockPrintPhase::PAUSED);
    const bool spool_empty = GENERATE(true, false);
    if (spool_empty) {
        REQUIRE(u1_mock.gcode_script("AUTO_FEEDING EXTRUDER=0 UNLOAD=1") == 0);
    }
    REQUIRE(u1_mock.gcode_script(script) == 0);

    const json status = u1_mock.impl().u1_snapswap_status_json();
    CHECK(u1_mock.get_print_phase() == MoonrakerClientMock::MockPrintPhase::PRINTING);
    if (!spool_empty) {
        // Filament still at the runout head's port: the firmware resumes on
        // that head and never looks at the others.
        CHECK(status["print_task_config"]["extruder_map_table"][0] == 0);
        CHECK(status["extruder"]["active_pin"] == true);
        return;
    }
    const json& ptc = status["print_task_config"];
    CHECK(ptc["extruder_map_table"][0] == 3);
    CHECK(ptc["filament_vendor"][0] == "Snapmaker");
    CHECK(ptc["filament_color_multi"][0]["colors"][0] == "F08000");
    CHECK(ptc["auto_replenish_filament"] == false);
    CHECK(status["extruder3"]["active_pin"] == true);
}

TEST_CASE("Happy Hare mock: a named unit publishes its vendor and selector",
          "[ams][mock][happy_hare]") {
    auto [mode, vendor, type_b] = GENERATE(table<const char*, const char*, bool>(
        {{"hh_qidi", "QIDI", true}, {"tradrack", "Tradrack", false}, {"hh_other", "Other", true}}));
    CAPTURE(mode);
    MockHardware hh(mode);
    CHECK(hh.mock->hardware().mmu_type() == helix::AmsType::HAPPY_HARE);
    const json unit = hh.mock->impl().happy_hare_status_json()["mmu_machine"]["unit_0"];
    CHECK(unit["vendor"] == vendor);
    CHECK((unit["selector_type"] == "VirtualSelector") == type_b);
    CHECK(hh.mock->impl().happy_hare_config_sections()["mmu_unit unit0"]["encoder"] == !type_b);
}

TEST_CASE("AFC mock: a Quattro Box and a BMCU publish their own unit objects", "[ams][mock][afc]") {
    auto [mode, unit_object, unit_entry] = GENERATE(table<const char*, const char*, const char*>(
        {{"quattro_box", "AFC_QuattroBox QuattroBox_1", "Quattro_Box QuattroBox_1"},
         {"afc_bmcu", "AFC_BMCU BMCU_1", "BMCU BMCU_1"}}));
    CAPTURE(mode);
    MockHardware afc(mode);
    CHECK(afc.mock->hardware().mmu_type() == helix::AmsType::AFC);
    const json status = afc.mock->impl().afc_rig_status_json();
    CHECK(status["AFC"]["units"] == json::array({unit_entry}));
    REQUIRE(status.contains(unit_object));
    CHECK(status[unit_object]["lanes"].size() == 4);
    CHECK(status.contains("AFC_lane lane1"));
    // The toolhead path's TurtleNeck, which drives the loaded card's buffer and clog readouts.
    CHECK(status["AFC"]["buffers"].size() == 1);
    CHECK_FALSE(status.contains("mmu"));
}

namespace {
/// --test as the app runs a mock-hardware mode: real discovery over the mock's objects
/// builds the production backend, which then talks to the mock through its frames.
struct ProductionOverMock : LVGLTestFixture {
    helix::PrinterState state;
    std::optional<MoonrakerClientMock> mock;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<helix::AmsBackend> backend;

    void build(helix::AmsType expected) {
        ScopedRuntimeConfig scoped;
        auto* config = get_runtime_config();
        config->test_mode = true;
        config->use_real_ams = false;
        REQUIRE(config->should_mock_ams());
        // The mock backend declines: this mode is mock hardware.
        REQUIRE(helix::AmsBackend::create(helix::AmsType::NONE, nullptr, nullptr) == nullptr);

        mock.emplace(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(*mock, state);
        const helix::PrinterDiscovery hw = mock->hardware();
        REQUIRE(hw.mmu_type() == expected);
        backend = helix::AmsBackend::create(hw.mmu_type(), api.get(), &*mock, &hw);
        REQUIRE(backend != nullptr);
        CHECK(backend->get_type() == expected);
        backend->set_discovery(hw);
        REQUIRE(backend->start().success());
    }

    void settle(int ms) {
        process_lvgl(ms);
    }
};
} // namespace

TEST_CASE_METHOD(ProductionOverMock,
                 "Happy Hare unit modes: the production backend loads and unloads over mock frames",
                 "[ams][mock][happy_hare][real_backend]") {
    auto [mode, vendor] = GENERATE(table<const char*, const char*>(
        {{"hh_qidi", "QIDI"}, {"tradrack", "Tradrack"}, {"kms", "KMS"}}));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::HAPPY_HARE);
    mock->dispatch_status_update(mock->impl().happy_hare_status_json());
    settle(500);

    helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE_FALSE(info.units.empty());
    CHECK(info.units[0].model == vendor);
    CHECK(info.current_slot == 0);
    CHECK(info.filament_loaded);

    REQUIRE(backend->unload_filament(-1).success());
    settle(3500);
    info = backend->get_system_info();
    CHECK_FALSE(info.filament_loaded);
    CHECK(mock->impl().happy_hare_mmu_status()["filament_pos"] == 0);

    REQUIRE(backend->load_filament(2).success());
    settle(3500);
    info = backend->get_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.filament_loaded);
    CHECK(mock->impl().happy_hare_mmu_status()["gate"] == 2);
}

namespace {
/// Subscribes the way the discovery sequence does, so the mock answers with the fields
/// named, and returns the reply's snapshot.
json subscribe_like_discovery(MoonrakerClientMock& mock) {
    const json objects =
        helix::MoonrakerDiscoverySequence::build_subscription_objects(mock.hardware());
    json snapshot;
    mock.send_jsonrpc(
        "printer.objects.subscribe", json{{"objects", objects}},
        [&snapshot](const json& reply) { snapshot = reply["result"]["status"]; },
        [](const MoonrakerError&) {});
    return snapshot;
}
} // namespace

TEST_CASE("Happy Hare mock: every field it publishes reaches a subscribed client",
          "[ams][mock][happy_hare][subscription]") {
    // The mock publishes what the production backend reads. Moonraker sends a client only
    // the fields it subscribed, so a field published here but missing from the
    // subscription never reaches a real printer's backend.
    helix::ScopedEnv development{"HELIX_MOCK_HH_DEVELOPMENT", "1"};
    HappyHareMock hh;
    (void)subscribe_like_discovery(*hh.mock);
    const json full = hh.mmu();
    const json delivered = hh.mock->impl().happy_hare_mmu_frame();
    const std::vector<std::string> not_read = {};
    std::vector<std::string> dropped;
    for (const auto& [key, value] : full.items()) {
        if (!delivered.contains(key)) {
            dropped.push_back(key);
        }
    }
    CHECK(dropped == not_read);
}

TEST_CASE_METHOD(ProductionOverMock,
                 "Happy Hare: gate weights reach the production backend through its subscription",
                 "[ams][mock][happy_hare][real_backend][subscription]") {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", "happy_hare"};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::HAPPY_HARE);
    // Lane records file only for a backend AmsState has stamped an index onto.
    helix::AmsBackend* const hh = backend.get();
    helix::AmsState::instance().set_backend(std::move(backend));
    struct Unregister {
        helix::AmsBackend* hh;
        ~Unregister() {
            hh->stop();
            helix::ui::UpdateQueue::instance().drain_until_empty();
            helix::AmsState::instance().clear_backends();
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
    } unregister{hh};
    const json snapshot = subscribe_like_discovery(*mock);
    REQUIRE(snapshot.contains("mmu"));
    mock->dispatch_status_update(snapshot);
    settle(500);
    REQUIRE(mock->gcode_script("MMU_GATE_MAP GATE=1 WEIGHT=420 INITIAL_WEIGHT=750 QUIET=1") == 0);
    settle(500);

    const helix::SlotInfo slot = hh->get_slot_info(1);
    CHECK(slot.remaining_weight_g == Catch::Approx(420.0f));
    CHECK(slot.total_weight_g == Catch::Approx(750.0f));
}

TEST_CASE_METHOD(ProductionOverMock,
                 "AFC unit modes: the production backend loads and unloads over mock frames",
                 "[ams][mock][afc][real_backend]") {
    auto [mode, instance] = GENERATE(
        table<const char*, const char*>({{"quattro_box", "QuattroBox_1"}, {"afc_bmcu", "BMCU_1"}}));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::AFC);
    mock->dispatch_status_update(mock->impl().afc_rig_status_json());
    settle(500);

    helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE(info.units.size() == 1);
    CAPTURE(info.units[0].name);
    CHECK(info.units[0].name.find(instance) != std::string::npos);
    CHECK(info.units[0].slot_count == 4);
    CHECK(info.current_slot == 0);

    REQUIRE(backend->unload_filament(-1).success());
    settle(2500);
    CHECK(mock->impl().afc_rig_status_json()["AFC"]["current_load"].is_null());
    CHECK(backend->get_system_info().current_slot == -1);

    REQUIRE(backend->load_filament(2).success());
    settle(2500);
    CHECK(mock->impl().afc_rig_status_json()["AFC"]["current_load"] == "lane3");
    CHECK(backend->get_system_info().current_slot == 2);
}

TEST_CASE_METHOD(ProductionOverMock,
                 "AFC rigs: the production backend builds each rig's units from mock frames",
                 "[ams][mock][afc][real_backend]") {
    using helix::PathTopology;
    struct Unit {
        int lanes;
        PathTopology topology;
        bool hub_sensor;
    };
    constexpr PathTopology kHub = PathTopology::HUB;
    constexpr PathTopology kParallel = PathTopology::PARALLEL;
    // Every rig loads lane1, the first lane of its first unit. mounted_tool is the tool
    // whose extruder holds it, -1 where there is one extruder and so no carriage.
    const auto [mode, units, mounted_tool] =
        GENERATE_COPY(table<const char*, std::vector<Unit>, int>({
            {"multi", {{4, kHub, true}, {2, kHub, true}}, -1},
            {"mixed", {{4, kParallel, false}, {4, kHub, true}, {4, kHub, true}}, 0},
            {"vivid", {{4, kHub, true}, {4, kHub, true}, {4, kHub, true}}, -1},
            {"htlf", {{4, PathTopology::MIXED, true}, {3, kParallel, false}}, 0},
            {"torture",
             {{4, kHub, true},
              {2, kParallel, false},
              {4, kHub, true},
              {2, kHub, true},
              {4, kHub, true}},
             0},
            {"stealth",
             {{4, kParallel, false},
              {4, kHub, true},
              {4, kHub, true},
              {4, kHub, true},
              {4, kHub, true}},
             0},
            {"afc_direct",
             {{4, kHub, true},
              {1, kParallel, false},
              {4, kHub, true},
              {2, kHub, true},
              {4, kHub, true},
              {4, kHub, true}},
             0},
        }));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::AFC);
    mock->dispatch_status_update(mock->impl().afc_rig_status_json());
    settle(100);

    const helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE(info.units.size() == units.size());
    for (size_t u = 0; u < units.size(); ++u) {
        CAPTURE(u, info.units[u].name);
        CHECK(info.units[u].slot_count == units[u].lanes);
        CHECK(info.units[u].topology == units[u].topology);
        CHECK(info.units[u].has_hub_sensor == units[u].hub_sensor);
    }
    CHECK(info.current_slot == 0);
    CHECK(info.mounted_tool == mounted_tool);
    // AFC's virtual bypass switch, which it makes when no bypass sensor is fitted.
    CHECK_FALSE(info.has_hardware_bypass_sensor);
    // Every head knows whether it holds filament: the rig's config names each toolhead
    // sensor, as a real printer's configfile answer does.
    for (int head = 0; head < backend->filament_head_count(); ++head) {
        CAPTURE(head);
        CHECK(backend->head_has_filament(head).has_value());
    }
}

TEST_CASE_METHOD(ProductionOverMock,
                 "A prepfault lane reaches the production backend as a fault at its prep sensor",
                 "[ams][mock][real_backend][prep]") {
    auto [mode, type] = GENERATE(table<const char*, helix::AmsType>(
        {{"afc", helix::AmsType::AFC}, {"hh_3ms", helix::AmsType::HAPPY_HARE}}));
    CAPTURE(mode);
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", mode};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    helix::ScopedEnv fill{"HELIX_MOCK_AMS_FILL", "100,prepfault"};
    build(type);
    mock->dispatch_status_update(type == helix::AmsType::AFC
                                     ? mock->impl().afc_rig_status_json()
                                     : mock->impl().happy_hare_status_json());
    settle(500);

    const helix::SlotInfo faulted = backend->get_slot_info(1);
    REQUIRE(faulted.error.has_value());
    CHECK(faulted.error->sensor == helix::LaneSensor::PREP);
    const helix::SlotInfo other = backend->get_slot_info(0);
    CHECK_FALSE(other.error.has_value());
}

namespace {
/// HELIX_MOCK_AMS=ace: the ACEPRO driver on one ACE Pro.
struct AceMock : MockHardware {
    AceMock() : MockHardware("ace") {}
};
} // namespace

TEST_CASE_METHOD(AceMock, "ACE mock: discovery claims ACE from the ACEPRO driver's objects",
                 "[ams][mock][ace]") {
    const helix::PrinterDiscovery hw = mock->hardware();
    CHECK(hw.mmu_type() == helix::AmsType::ACE);
    const auto& names = hw.ace_object_names();
    CHECK(std::find(names.begin(), names.end(), "ace") != names.end());
    CHECK(std::find(names.begin(), names.end(), "ace_instance_0") != names.end());

    const json status = mock->impl().ace_status_json();
    CHECK_FALSE(status.contains("mmu"));
    // The manager carries the seat and no slots; the unit carries an ACE Pro's four.
    CHECK_FALSE(status["ace"].contains("slots"));
    CHECK(status["ace"]["current_index"] == 0);
    CHECK(status["ace_state"] == status["ace"]);
    const json& unit = status["ace_instance_0"];
    REQUIRE(unit["slots"].size() == 4);
    CHECK(unit["protocol"] == "ace1_json");
    CHECK(unit["slots"][3]["status"] == "empty");
}

TEST_CASE_METHOD(ProductionOverMock,
                 "ACE mode: the production backend reads one ACE Pro and swaps over mock frames",
                 "[ams][mock][ace][real_backend]") {
    helix::ScopedEnv ams{"HELIX_MOCK_AMS", "ace"};
    helix::ScopedEnv printer{"HELIX_MOCK_PRINTER", nullptr};
    build(helix::AmsType::ACE);
    settle(500);

    helix::AmsSystemInfo info = backend->get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].slot_count == 4);
    CHECK(info.current_slot == 0);
    CHECK(info.filament_loaded);
    CHECK(backend->get_slot_info(0).status == helix::SlotStatus::LOADED);
    CHECK(backend->get_slot_info(0).material == "PLA");
    CHECK(backend->get_slot_info(3).status == helix::SlotStatus::EMPTY);

    REQUIRE(backend->load_filament(2).success());
    settle(6000);
    info = backend->get_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.action == helix::AmsAction::IDLE);
    CHECK(mock->impl().ace_status_json()["ace"]["current_index"] == 2);

    REQUIRE(backend->unload_filament(-1).success());
    settle(6000);
    CHECK(backend->get_system_info().current_slot == -1);
    CHECK(mock->impl().ace_status_json()["ace"]["current_index"] == -1);

    auto* dryer = backend->as<helix::IDryer>();
    REQUIRE(dryer != nullptr);
    CHECK_FALSE(dryer->get_dryer_info(0).active);
    REQUIRE(dryer->start_drying(55.0f, 240, -1, 0).success());
    settle(500);
    CHECK(dryer->get_dryer_info(0).active);
    CHECK(dryer->get_dryer_info(0).target_temp_c == Catch::Approx(55.0f));
}

TEST_CASE("Happy Hare mock: next_tool names the tool for the whole change, then clears",
          "[ams][mock][happy_hare][toolchange]") {
    helix::mock::HappyHareSim sim(4, "");
    REQUIRE(sim.status()["next_tool"] == -1);
    const helix::mock::HappyHareReply reply = sim.command("T2");
    REQUIRE(reply.error.empty());
    REQUIRE(reply.steps.size() >= 2);
    for (size_t i = 0; i < reply.steps.size(); ++i) {
        const bool last = i + 1 == reply.steps.size();
        sim.apply(reply.steps[i], last);
        CAPTURE(i);
        CHECK(sim.status()["next_tool"] == (last ? -1 : 2));
    }
    CHECK(sim.status()["tool"] == 2);
}

TEST_CASE("Happy Hare mock: a print counts its tool changes against the slicer's total",
          "[ams][mock][happy_hare][toolchange]") {
    helix::mock::HappyHareSim sim(4, "");
    REQUIRE(sim.status()["slicer_tool_map"]["total_toolchanges"].is_null());
    sim.begin_print(5);
    // The tool already loaded is the print's first change.
    CHECK(sim.status()["num_toolchanges"] == 1);
    CHECK(sim.status()["slicer_tool_map"]["total_toolchanges"] == 5);

    // From T2 the next change skips gate 3, which is empty, and wraps to T0.
    const auto change_to = [&](int tool) {
        const helix::mock::HappyHareReply reply = sim.command("T" + std::to_string(tool));
        REQUIRE(reply.error.empty());
        for (size_t i = 0; i < reply.steps.size(); ++i)
            sim.apply(reply.steps[i], i + 1 == reply.steps.size());
    };
    change_to(2);
    CHECK(sim.status()["num_toolchanges"] == 2);
    CHECK(sim.next_print_tool() == 0);
}

TEST_CASE("Happy Hare mock: MMU needs ENABLE, as Happy Hare's own command does",
          "[ams][mock][happy_hare][unit_link]") {
    helix::mock::HappyHareSim sim(4, "");
    CHECK_FALSE(sim.command("MMU").error.empty());
    CHECK(sim.status()["enabled"] == true);
    CHECK(sim.command("MMU ENABLE=0").error.empty());
    CHECK(sim.status()["enabled"] == false);
}

// The Happy Hare mock's demo data: what a developer sees on --test, and what the
// production backend reads from it.

TEST_CASE_METHOD(HappyHareMock,
                 "Happy Hare mock: maintenance counters persist, and MMU_STATS resets one",
                 "[ams][mock][happy_hare][mock_counters]") {
    const auto counters = [&] {
        return mock->impl().happy_hare_save_variables()["mmu_statistics_counters"];
    };
    // The blade is past its limit; the servo is not; the restart count has none.
    CHECK(counters()["cutter_blade"]["count"] == 4001);
    CHECK(counters()["cutter_blade"]["limit"] == 4000);
    CHECK(counters()["servo_down"]["count"] == 1520);
    CHECK(counters()["mmu_restarts"]["limit"] == -1);

    REQUIRE(mock->gcode_script("MMU_STATS COUNTER=cutter_blade RESET=1") == 0);
    CHECK(counters()["cutter_blade"]["count"] == 0);
    CHECK(counters()["servo_down"]["count"] == 1520);

    // A reset of a counter Happy Hare does not have, or without RESET=1, changes nothing.
    REQUIRE(mock->gcode_script("MMU_STATS COUNTER=no_such_counter RESET=1") == 0);
    REQUIRE(mock->gcode_script("MMU_STATS COUNTER=servo_down") == 0);
    CHECK(counters()["servo_down"]["count"] == 1520);

    // The backend is told: the frame carries the new totals.
    const auto frames_with_variables = [&] {
        std::vector<json> out;
        for (const auto& f : frames.all()) {
            const auto& params = f["params"];
            if (params.is_array() && !params.empty() && params[0].contains("save_variables")) {
                out.push_back(params[0]["save_variables"]["variables"]);
            }
        }
        return out;
    }();
    REQUIRE_FALSE(frames_with_variables.empty());
    CHECK(frames_with_variables.back()["mmu_statistics_counters"]["servo_down"]["count"] == 1520);
    CHECK(frames_with_variables.back()["mmu_statistics_counters"]["cutter_blade"]["count"] == 0);
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: gate 1 carries a TD-1 scan, the others none",
                 "[ams][mock][happy_hare][mock_td]") {
    const json m = mmu();
    REQUIRE(m["gate_td"].size() == m["gate_status"].size());
    CHECK(m["gate_td"][0].is_null());
    CHECK(m["gate_td"][1] == 1.8);
    CHECK(m["gate_td1_color"][1] == "3fc9b8");
    CHECK(m["gate_td1_color"][0] == "");
}

TEST_CASE_METHOD(HappyHareMock,
                 "Happy Hare mock: FlowGuard reports readings and obeys MMU_FLOWGUARD",
                 "[ams][mock][happy_hare][mock_flowguard]") {
    json fg = mmu()["flowguard"];
    // Loaded and feeding: a live level, with the worst clog and tangle on record.
    CHECK(fg["level"] == 0.15);
    CHECK(fg["max_clog"] == 0.42);
    CHECK(fg["max_tangle"] == -0.27);
    CHECK(fg["enabled"] == true);

    REQUIRE(mock->gcode_script("MMU_FLOWGUARD ENABLE=0") == 0);
    CHECK(mmu()["flowguard"]["enabled"] == false);
    REQUIRE(mock->gcode_script("MMU_FLOWGUARD ENABLE=1") == 0);
    CHECK(mmu()["flowguard"]["enabled"] == true);
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: MMU_TTG_MAP MAP replaces the whole map",
                 "[ams][mock][happy_hare][mock_ttg]") {
    REQUIRE(mock->gcode_script("MMU_TTG_MAP MAP=0,2,1,3") == 0);
    CHECK(mmu()["ttg_map"] == json::array({0, 2, 1, 3}));
    // The selected tool follows the loaded gate: gate 0 is now tool 0, still.
    CHECK(mmu()["tool"] == 0);
    REQUIRE(mock->gcode_script("MMU_TTG_MAP MAP=2,1,0,3") == 0);
    CHECK(mmu()["tool"] == 2);

    // One gate per tool, every gate real; anything else is refused and keeps the map.
    CHECK(mock->gcode_script("MMU_TTG_MAP MAP=0,1") != 0);
    CHECK(mock->gcode_script("MMU_TTG_MAP MAP=0,1,2,9") != 0);
    CHECK(mmu()["ttg_map"] == json::array({2, 1, 0, 3}));
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: the unit has a buffer in its config",
                 "[ams][mock][happy_hare][mock_buffer]") {
    const json sections = mock->impl().happy_hare_config_sections();
    CHECK(sections["mmu_unit unit0"]["buffer"] == "buffer0");
    REQUIRE(sections.contains("mmu_buffer buffer0"));
    CHECK(sections["mmu_buffer buffer0"]["analog_pin"] == "PA3");
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: a load counts the bowden's progress up",
                 "[ams][mock][happy_hare][mock_bowden]") {
    REQUIRE(mock->gcode_script("MMU_UNLOAD") == 0);
    process_lvgl(3000);
    const auto unload_progress = frames.values("mmu", "bowden_progress");
    CHECK(std::count(unload_progress.begin(), unload_progress.end(), json(50)) == 1);

    REQUIRE(mock->gcode_script("MMU_LOAD") == 0);
    process_lvgl(3000);
    const auto progress = frames.values("mmu", "bowden_progress");
    CHECK(std::count(progress.begin(), progress.end(), json(40)) == 1);
    CHECK(std::count(progress.begin(), progress.end(), json(80)) == 1);
    CHECK(mmu()["bowden_progress"] == -1);
}

TEST_CASE_METHOD(HappyHareMock, "Happy Hare mock: a staged spool goes to the gate that loads next",
                 "[ams][mock][happy_hare][mock_pending_spool]") {
    REQUIRE(mock->gcode_script("MMU_UNLOAD") == 0);
    process_lvgl(3000);
    REQUIRE(mock->gcode_script("MMU_SELECT GATE=1") == 0);
    process_lvgl(3000);

    REQUIRE(mock->gcode_script("MMU_GATE_MAP NEXT_SPOOLID=77") == 0);
    CHECK(mmu()["pending_spool_id"] == 77);
    CHECK(mmu()["gate_spool_id"][1] != 77);

    REQUIRE(mock->gcode_script("MMU_LOAD") == 0);
    process_lvgl(3000);
    CHECK(mmu()["gate_spool_id"][1] == 77);
    CHECK(mmu()["pending_spool_id"] == -1);

    // 0 cancels a staged spool.
    REQUIRE(mock->gcode_script("MMU_GATE_MAP NEXT_SPOOLID=5") == 0);
    REQUIRE(mock->gcode_script("MMU_GATE_MAP NEXT_SPOOLID=0") == 0);
    CHECK(mmu()["pending_spool_id"] == -1);
}

TEST_CASE_METHOD(HappyHareMock,
                 "Happy Hare mock: motors off unhome the selector, homing restores it",
                 "[ams][mock][happy_hare][mock_homed]") {
    CHECK(mmu()["is_homed"] == true);
    REQUIRE(mock->gcode_script("MMU_MOTORS_OFF") == 0);
    CHECK(mmu()["is_homed"] == false);

    REQUIRE(mock->gcode_script("MMU_UNLOAD") == 0);
    process_lvgl(3000);
    REQUIRE(mock->gcode_script("MMU_HOME") == 0);
    process_lvgl(3000);
    CHECK(mmu()["is_homed"] == true);
}

TEST_CASE("Happy Hare mock: the start-up env vars set the MMU's state",
          "[ams][mock][happy_hare][mock_env]") {
    SECTION("HELIX_MOCK_HH_DISABLED: disabled, and so not homed") {
        helix::ScopedEnv disabled{"HELIX_MOCK_HH_DISABLED", "1"};
        HappyHareMock hh;
        CHECK(hh.mmu()["enabled"] == false);
        CHECK(hh.mmu()["is_homed"] == false);
    }
    SECTION("HELIX_MOCK_HH_UNHOMED: enabled, not homed") {
        helix::ScopedEnv unhomed{"HELIX_MOCK_HH_UNHOMED", "1"};
        HappyHareMock hh;
        CHECK(hh.mmu()["enabled"] == true);
        CHECK(hh.mmu()["is_homed"] == false);
    }
    SECTION("HELIX_MOCK_HH_FILAMENT_POS: gate 0 holds the filament at that position") {
        helix::ScopedEnv pos{"HELIX_MOCK_HH_FILAMENT_POS", "3"};
        HappyHareMock hh;
        CHECK(hh.mmu()["filament_pos"] == 3);
        CHECK(hh.mmu()["gate"] == 0);
    }
}

TEST_CASE_METHOD(HappyHareMock,
                 "Happy Hare mock: a frame carries only the fields the subscription named",
                 "[ams][mock][happy_hare][mock_frame]") {
    mock->impl().set_happy_hare_subscribed_fields(json::array({"action", "filament_pos"}));
    const size_t before = frames.values("mmu", "gate_status").size();
    REQUIRE(mock->gcode_script("MMU_UNLOAD") == 0);
    process_lvgl(3000);
    CHECK_FALSE(frames.values("mmu", "filament_pos").empty());
    CHECK(frames.values("mmu", "gate_status").size() == before);
}
