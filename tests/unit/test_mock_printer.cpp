// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "accel_sensor_manager.h"
#include "ams_backend_cfs.h"
#include "ams_backend_snapmaker.h"
#include "core/update_queue.h"
#include "first_layer_coach.h"
#include "leveling_probe_points.h"
#include "mock/moonraker_client_mock_impl.h"
#include "mock_planted_gcodes.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "probe_sensor_manager.h"
#include "snapmaker_nozzle_properties.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/mock_client_subclass.h"
#include "test_helpers/mock_personas.h"
#include "test_helpers/scoped_env.h"
#include "z_offset_utils.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The U1 backend's per-head nozzle call, run against the mock firmware
//
// The firmware refuses inside a successful reply.

using nlohmann::json;
using namespace helix;
using namespace helix::snapmaker::nozzle;

namespace {

/// The mock, plus every nozzle call sent through it, with the answer held back or
/// replaced on demand.
struct NozzleClient : public helix::testing::MockClientSubclass {
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;

    std::vector<json> sent;
    std::vector<bool> silent;
    bool hold_reply = false;
    std::optional<MoonrakerError> fail_next;
    /// The held calls' success continuations, in the order they were sent.
    std::vector<helix::SharedCallback<void(const json&)>> held_success;

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool is_silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method == kMethod) {
            sent.push_back(params);
            silent.push_back(is_silent);
            if (hold_reply) {
                held_success.push_back(std::move(success_cb));
                return 0;
            }
            if (fail_next) {
                const MoonrakerError error = *fail_next;
                fail_next.reset();
                error_cb(error);
                return 0;
            }
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, is_silent,
                                                 intent);
    }
};

struct NozzleFixture : public LVGLTestFixture {
    helix::testing::ShutdownFirst<NozzleClient> client{
        MoonrakerClientMock::PrinterType::SNAPMAKER_U1, 100.0};
    AmsBackendSnapmaker backend{nullptr, &client};
    int state_changes = 0;

    NozzleFixture() {
        backend.set_event_callback([this](const std::string& event, const std::string&) {
            if (event == AmsBackend::EVENT_STATE_CHANGED) {
                ++state_changes;
            }
        });
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Asks head @p head for @p wanted, from what the mock's head holds now.
    AmsError change(int head, std::optional<double> diameter,
                    std::optional<std::string> volume_type, AmsBackend::DeviceActionDone on_done) {
        const auto [mm, type] = client.impl().fitted_nozzle(head);
        const auto params =
            change_params(head, Nozzle{mm, type}, Nozzle{diameter, std::move(volume_type)});
        REQUIRE(params.has_value());
        const AmsError sent = backend.change_nozzle(*params, std::move(on_done));
        drain();
        return sent;
    }
};

} // namespace

TEST_CASE_METHOD(NozzleFixture, "backend: a flow pick sends the head's size and flow type, quietly",
                 "[mock][snapmaker][nozzle]") {
    helix::TextLogCapture log;
    CHECK(change(2, std::nullopt, std::string("high_flow"), nullptr).success());

    REQUIRE(client.sent.size() == 1);
    CHECK(client.sent[0] == json{{"extruder", 2}, {"diameter", 0.4}, {"volume_type", "high_flow"}});
    CHECK(client.silent[0]);
    CHECK(client.impl().fitted_nozzle(2) ==
          MoonrakerClientMock::Impl::FittedNozzle{0.4, "high_flow"});
    CHECK_FALSE(log.contains("[USER] Nozzle not changed"));
}

TEST_CASE_METHOD(NozzleFixture, "backend: the caller hears the answer once, after it arrives",
                 "[mock][snapmaker][nozzle]") {
    std::vector<AmsError> heard;
    const auto on_done = [&heard](const AmsError& e) { heard.push_back(e); };

    SECTION("accepted") {
        client.hold_reply = true;
        CHECK(change(0, 0.6, std::nullopt, on_done).success());
        CHECK(heard.empty());
        client.held_success.at(0)(json{{"result", {{"state", "success"}}}});
        drain();
        REQUIRE(heard.size() == 1);
        CHECK(heard[0].success());
    }
    SECTION("refused in the firmware's words, with no toast of its own") {
        helix::TextLogCapture log;
        const int before = state_changes;
        MoonrakerClientMockTestAccess::set_print_state(client, 1);
        CHECK(change(0, 0.6, std::nullopt, on_done).success());
        REQUIRE(heard.size() == 1);
        CHECK_FALSE(heard[0].success());
        CHECK(heard[0].user_msg.find("Nozzle not changed") != std::string::npos);
        CHECK(heard[0].user_msg.find("Cannot change nozzle properties during printing!") !=
              std::string::npos);
        CHECK(heard[0].suggestion.empty());
        CHECK_FALSE(log.contains("[USER]"));
        CHECK(state_changes > before);
        CHECK(client.impl().fitted_nozzle(0).diameter_mm == 0.4);
    }
    SECTION("no answer is a timeout, not a refusal") {
        client.fail_next = MoonrakerError::timeout(kMethod, kTimeoutMs);
        CHECK(change(0, 0.6, std::nullopt, on_done).success());
        REQUIRE(heard.size() == 1);
        CHECK(heard[0].result == AmsResult::TIMEOUT);
    }
    SECTION("a head the printer does not have is refused without a send") {
        const AmsError sent =
            backend.change_nozzle(json{{"extruder", 9}, {"diameter", 0.6}}, on_done);
        CHECK_FALSE(sent.success());
        CHECK(client.sent.empty());
        CHECK(heard.empty());
    }
}

TEST_CASE_METHOD(NozzleFixture, "backend: one change at a time on a head, other heads free",
                 "[mock][snapmaker][nozzle]") {
    client.hold_reply = true;
    REQUIRE(change(1, 0.6, std::nullopt, nullptr).success());
    REQUIRE(client.sent.size() == 1);

    const json again = {{"extruder", 1}, {"diameter", 0.8}};
    CHECK_FALSE(backend.change_nozzle(again, nullptr).success());
    CHECK(client.sent.size() == 1);

    CHECK(backend.change_nozzle(json{{"extruder", 2}, {"diameter", 0.8}}, nullptr).success());
    CHECK(client.sent.size() == 2);

    // An answer, accepted or not, frees the head.
    client.held_success.at(0)(json{{"result", {{"state", "error"}, {"message", "no"}}}});
    drain();
    client.hold_reply = false;
    CHECK(backend.change_nozzle(again, nullptr).success());
    drain();
    CHECK(client.impl().fitted_nozzle(1).diameter_mm == 0.8);
}

TEST_CASE_METHOD(NozzleFixture, "backend: with no caller to tell, a failure is shown once",
                 "[mock][snapmaker][nozzle]") {
    SECTION("a refusal inside a successful reply") {
        helix::TextLogCapture log;
        MoonrakerClientMockTestAccess::set_print_state(client, 2);
        CHECK(change(0, 0.6, std::nullopt, nullptr).success());
        CHECK(log.contains("[USER] Nozzle not changed: Cannot change nozzle properties during "
                           "printing!"));
        CHECK(client.impl().fitted_nozzle(0).diameter_mm == 0.4);
    }
    SECTION("a reply that is not the firmware's shape") {
        helix::TextLogCapture log;
        client.hold_reply = true;
        CHECK(change(0, 0.6, std::nullopt, nullptr).success());
        client.held_success.at(0)(json{{"result", "ok"}});
        drain();
        CHECK(log.contains("the printer did not confirm it"));
    }
    SECTION("a failed send") {
        helix::TextLogCapture log;
        MoonrakerError error;
        error.type = MoonrakerErrorType::UNKNOWN;
        error.message = "link dropped";
        client.fail_next = error;
        CHECK(change(0, 0.6, std::nullopt, nullptr).success());
        CHECK(log.contains("[USER] Nozzle not changed: link dropped"));
    }
}

// A whole First-Layer Coach run against the mock printer: the mock echoes the
// file's strip markers as its print progresses, and the coach's Z_ADJUST sends
// move the mock's gcode offset.

using json = nlohmann::json;
using namespace helix::coach;

namespace {

/// Wires a coach session to the mock the way the coach screen does: marker
/// lines and offset reports in, relative adjustments out. Callbacks only queue;
/// the test applies them between simulation steps.
struct CoachOnMock {
    MoonrakerClientMock mock{MoonrakerClientMock::PrinterType::VORON_24};
    std::vector<std::string> lines;
    std::vector<int> reports;
    /// The mock's gcode Z offset as it last reported it.
    int last_report = 0;
    std::vector<Session::Adjustment> outbox;
    Session session{[this](const Session::Adjustment& a) { outbox.push_back(a); }};

    CoachOnMock() {
        mock.register_method_callback("notify_gcode_response", "coach", [this](const json& msg) {
            if (!msg.contains("params") || !msg["params"].is_array()) {
                return;
            }
            for (const auto& p : msg["params"]) {
                if (p.is_string()) {
                    lines.push_back(p.get<std::string>());
                }
            }
        });
        mock.register_notify_update([this](const json& n) {
            if (!n.contains("params") || !n["params"].is_array() || n["params"].empty() ||
                !n["params"][0].is_object() || !n["params"][0].contains("gcode_move")) {
                return;
            }
            const json& gm = n["params"][0]["gcode_move"];
            if (gm.is_object() && gm.contains("homing_origin") && gm["homing_origin"].is_array()) {
                last_report =
                    static_cast<int>(std::lround(gm["homing_origin"][2].get<double>() * 1000.0));
                reports.push_back(last_report);
            }
        });
    }

    /// Hand the coach what arrived, then send what it asked for.
    void pump() {
        for (size_t i = 0; i < 4 && (!lines.empty() || !reports.empty() || !outbox.empty()); ++i) {
            auto l = std::move(lines);
            lines.clear();
            for (const auto& line : l) {
                session.on_gcode_response(line);
            }
            auto r = std::move(reports);
            reports.clear();
            for (int microns : r) {
                session.on_offset_reported(microns);
            }
            auto o = std::move(outbox);
            outbox.clear();
            for (const auto& a : o) {
                mock.gcode_script(
                    helix::zoffset::build_z_adjust_gcode(0, 0, a.delta_microns, true));
            }
        }
    }
};

} // namespace

TEST_CASE("a coach run on the mock steps the offset strip by strip and restores it",
          "[first_layer_coach][mock]") {
    CoachOnMock rig;
    PrintParams p;
    const auto layout = fit_strips(p);
    REQUIRE(layout);
    const std::filesystem::path dir(helix::mock::uploaded_gcode_dir());
    std::filesystem::create_directories(dir);
    const std::filesystem::path file = dir / upload_filename();
    {
        std::ofstream out(file);
        out << generate_gcode(p, *layout);
    }

    REQUIRE(rig.mock.gcode_script("SET_GCODE_OFFSET Z=0.1") == 0);
    rig.reports.clear();
    REQUIRE(rig.session.start(pass_for(Answer::TooHigh, 0.2f), 100));
    REQUIRE(rig.mock.impl().start_print_internal(upload_filename()));
    rig.session.on_print_started();

    std::vector<int> strip_offsets; // the mock's offset as each strip began
    int strip = 0;
    for (int i = 0;
         i < 2000 && rig.mock.get_print_phase() != MoonrakerClientMock::MockPrintPhase::COMPLETE;
         ++i) {
        rig.mock.impl().step_printing(2.0);
        rig.pump();
        if (rig.session.strip() != strip) {
            strip = rig.session.strip();
            strip_offsets.push_back(rig.last_report);
        }
    }
    REQUIRE(rig.mock.get_print_phase() == MoonrakerClientMock::MockPrintPhase::COMPLETE);
    // Every strip announced itself, highest offset first, and the mock moved with it.
    CHECK(strip_offsets == std::vector<int>{100, 50, 0, -50, -100, -150});

    rig.session.on_print_ended();
    REQUIRE(rig.session.state() == Session::State::Picking);
    rig.session.abandon();
    rig.pump();
    CHECK(rig.last_report == 100);

    std::filesystem::remove(file);
}

using helix::AmsAction;
using helix::AmsSystemInfo;

// The k2 mock answers a box script inside the same call that pushes its frames,
// so the status frame and the RPC answer reach the backend back to back. The
// backend applies frames on the main thread, so completion has to queue behind
// them and judge the toolhead switch the frame reported (#1761).
namespace {

/// The real CFS backend subscribed to the k2 mock, dispatching through the
/// real MoonrakerAPI path.
struct K2Cfs {
    helix::test::PersonaEnv env{"k2"};
    MockPrinter printer{MoonrakerClientMock::PrinterType::CREALITY_K2_PLUS};
    helix::printer::AmsBackendCfs backend{&printer.api, &printer.client};

    K2Cfs() {
        helix::CfsTestAccess::set_macro_variant_k2(backend);
        REQUIRE(backend.start().success());
        drain();
    }
    ~K2Cfs() {
        backend.stop();
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Run @p script as an @p intent action with the toolhead switch reading
    /// @p at_nozzle beforehand, and return where the action settled.
    AmsSystemInfo run(AmsAction intent, bool at_nozzle, std::string script) {
        helix::CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, at_nozzle);
        helix::CfsTestAccess::force_phase_intent(backend, intent);
        REQUIRE(backend.get_system_info().filament_loaded == at_nozzle);
        REQUIRE(helix::CfsTestAccess::call_dispatch_action_script(backend, std::move(script))
                    .success());
        drain();
        return backend.get_system_info();
    }
};

} // namespace

TEST_CASE("A K2 CFS load or unload succeeds when the frame before its answer moved the filament",
          "[ams][cfs][mock][persona][k2][1761]") {
    using Cfs = helix::printer::AmsBackendCfs;
    constexpr auto kK2 = helix::printer::CfsMacroVariant::K2;
    struct Row {
        const char* name;
        AmsAction intent;
        bool loaded_before;
        std::string script;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"unload", AmsAction::UNLOADING, true, Cfs::unload_gcode(kK2)},
        {"load", AmsAction::LOADING, false, Cfs::load_gcode(0, kK2)},
    }));
    CAPTURE(row.name);
    K2Cfs k2;
    const auto info = k2.run(row.intent, row.loaded_before, row.script);
    CHECK(info.filament_loaded == !row.loaded_before);
    CHECK(info.operation_detail.empty());
    CHECK(info.action == AmsAction::IDLE);
}

// Sensor discovery from `configfile.config`, over the mock
//
// ProbeSensorManager::discover() seeds from the probe's config section, so a
// probe whose runtime status reports a null z_offset (flashforge_loadcell)
// still gets its persisted offset.

using namespace helix::sensors;

namespace {

class MockProbeDiscoveryFixture : public LVGLTestFixture {
  public:
    MockProbeDiscoveryFixture() {
        ProbeSensorManager::instance().init_subjects();
    }

    ~MockProbeDiscoveryFixture() override {
        // Leave no discovered sensor behind for the next test in this process:
        // the app wiring below feeds every manager, not only the probe's.
        for (auto* manager : helix::sensors::sensor_managers()) {
            manager->discover(PrinterDiscovery{});
        }
        helix::ui::UpdateQueue::instance().drain();
    }

  protected:
    /// What PrinterSession::setup_discovery_callbacks() does for probes: on
    /// hardware discovery, queue ProbeSensorManager::discover() onto the main
    /// thread with the discovery data, config sections included.
    static void wire_app_probe_discovery(MoonrakerClientMock& client) {
        client.set_on_hardware_discovered([](const helix::PrinterDiscovery& hardware) {
            helix::ui::queue_update([hw = hardware]() {
                auto& psm = ProbeSensorManager::instance();
                psm.discover(hw);
                psm.load_settings();
            });
        });
    }
};

} // namespace

TEST_CASE_METHOD(MockProbeDiscoveryFixture,
                 "A null z_offset in the probe status keeps the configfile's value",
                 "[mock][probe][discovery]") {
    helix::ScopedEnv probe_type{"HELIX_MOCK_PROBE_TYPE", "loadcell"};
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    wire_app_probe_discovery(client);

    bool discovered = false;
    client.discover_printer([&discovered]() { discovered = true; }, nullptr);
    REQUIRE(discovered);
    helix::ui::UpdateQueue::instance().drain();

    auto& psm = ProbeSensorManager::instance();
    REQUIRE(psm.sensor_count() > 0);
    psm.set_role("probe", static_cast<uint8_t>(ProbeSensorRole::Z_PROBE));
    REQUIRE(psm.get_z_offset() == Catch::Approx(-0.185f));

    json status;
    status["probe"]["last_z_result"] = 0.0;
    status["probe"]["z_offset"] = nullptr;
    psm.update_from_status(status);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(psm.get_z_offset() == Catch::Approx(-0.185f));
}

namespace {

/// Accelerometers have no get_status(), so they exist only once configfile.config
/// has been parsed, after the hardware-discovered pass. This wires what
/// init_subsystems_from_hardware() does for sensors; the sequence itself queues
/// rediscover_from_config() when the configfile arrives.
void wire_app_sensor_discovery(MoonrakerClientMock& client) {
    client.set_on_hardware_discovered([](const helix::PrinterDiscovery& hardware) {
        helix::ui::queue_update([hw = hardware]() {
            for (auto* manager : helix::sensors::sensor_managers()) {
                manager->discover(hw);
                manager->load_settings();
            }
        });
    });
}

std::set<std::string> accel_names() {
    std::set<std::string> names;
    for (const auto& entry : AccelSensorManager::instance().entries()) {
        names.insert(entry.klipper_name);
    }
    return names;
}

} // namespace

TEST_CASE_METHOD(MockProbeDiscoveryFixture,
                 "Discovery sequence lists configfile-only and Beacon accelerometers",
                 "[mock][accel][probe][discovery]") {
    helix::ScopedEnv probe_type{"HELIX_MOCK_PROBE_TYPE", "beacon"};
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    wire_app_sensor_discovery(client);

    bool discovered = false;
    client.discover_printer([&discovered]() { discovered = true; }, nullptr);
    REQUIRE(discovered);
    helix::ui::UpdateQueue::instance().drain();

    const auto names = accel_names();
    CHECK(names.count("adxl345") == 1);
    CHECK(names.count("beacon") == 1);
}

using helix::LevelingDescentTracker;
using helix::LevelingProbePoint;
using helix::PrintStartPhase;

namespace {

// A Voron 2.4 350's [quad_gantry_level] points.
const std::vector<LevelingProbePoint> kQgl = {{25.0, 25.0, PrintStartPhase::QGL},
                                              {25.0, 275.0, PrintStartPhase::QGL},
                                              {275.0, 275.0, PrintStartPhase::QGL},
                                              {275.0, 25.0, PrintStartPhase::QGL}};

} // namespace

TEST_CASE("Leveling points: descents at two points read as leveling", "[print][voron][leveling]") {
    LevelingDescentTracker t;

    SECTION("a probe tour") {
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 10));
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 1)); // one point descended
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 10));
        CHECK_FALSE(t.note_position(kQgl, 25, 275, 10));
        CHECK(t.note_position(kQgl, 25, 275, 1) == PrintStartPhase::QGL);
    }
    SECTION("repeat descents at one corner are a park, not leveling") {
        for (int i = 0; i < 4; ++i) {
            CHECK_FALSE(t.note_position(kQgl, 275, 275, 10));
            CHECK_FALSE(t.note_position(kQgl, 275, 275, 2));
        }
    }
    SECTION("arriving lower at a new point is travel, not a descent there") {
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 10));
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 1));
        CHECK_FALSE(t.note_position(kQgl, 25, 275, 0.5));
    }
    SECTION("no configured points never fire") {
        CHECK_FALSE(t.note_position({}, 25, 25, 10));
        CHECK_FALSE(t.note_position({}, 25, 25, 1));
    }
}

TEST_CASE("PrinterDiscovery: leveling probe points come from QGL and Z tilt config",
          "[printer_discovery][print][voron][leveling]") {
    helix::PrinterDiscovery discovery;
    struct Row {
        const char* name;
        const char* config;
        size_t count;
        double x0, y0;
        PrintStartPhase phase;
    };
    const Row rows[] = {
        {"quad_gantry_level",
         R"({"quad_gantry_level":{"points":[[25,25],[25,275],[275,275],[275,25]],"speed":200.0}})",
         4, 25.0, 25.0, PrintStartPhase::QGL},
        {"z_tilt", R"({"z_tilt":{"points":[[-50,18],[150,348],[350,18]]}})", 3, -50.0, 18.0,
         PrintStartPhase::Z_TILT},
        {"a malformed entry drops the section",
         R"({"z_tilt":{"points":[[50,18],"150,348",[350]]}})", 0, 0, 0, PrintStartPhase::IDLE},
        {"points that are no list", R"({"z_tilt":{"points":"50,18"}})", 0, 0, 0,
         PrintStartPhase::IDLE},
        {"no leveling section", R"({"extruder":{}})", 0, 0, 0, PrintStartPhase::IDLE},
        {"not an object", "[]", 0, 0, 0, PrintStartPhase::IDLE},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        discovery.clear();
        CHECK(discovery.leveling_probe_points().empty()); // clear() drops the last row's
        discovery.parse_leveling_probe_points(json::parse(row.config, nullptr, false));
        const auto& pts = discovery.leveling_probe_points();
        REQUIRE(pts.size() == row.count);
        if (row.count > 0) {
            CHECK(pts[0].x == row.x0);
            CHECK(pts[0].y == row.y0);
            CHECK(pts[0].phase == row.phase);
        }
    }
}
