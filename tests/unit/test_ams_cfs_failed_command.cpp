// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A CFS command that fails, on the community box.py module: the frames, console
// lines and G-code error of a real unload that stalled the hub motor outside a
// print (tests/fixtures/cfs_k2plus_unload_hub_stall.json). The module ends the
// command on a null `operation` and latches the fault in boxes[i].fault until
// the box answers OK again or a new command starts.

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/mock_printer.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "ams_types.h"
#include "calibration_history_store.h"
#include "cfs_status_parse.h"
#include "core/update_queue.h"
#include "filament_slot_override_store.h"
#include "moonraker_api_mock.h"
#include "moonraker_error.h"
#include "printer_state.h"
#include "system/telemetry_manager.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_box_fixtures.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/cfs_test_fixtures.h"
#include "test_helpers/print_state_test_drivers.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/telemetry_test_fixture.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::printer;

namespace {

json load_fixture(const char* name) {
    const std::string src = __FILE__;
    const std::string path = src.substr(0, src.rfind("tests/unit/")) + "tests/fixtures/" + name;
    std::ifstream f(path);
    INFO("fixture missing: " << path);
    REQUIRE(f.is_open());
    json j;
    f >> j;
    return j;
}

class FailingCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }
    /// The script ends when the test completes or fails it.
    AmsError dispatch_action_script(std::string /*gcode*/) override {
        return AmsErrorHelper::success();
    }
};

struct FailedCommandFixture : public XMLTestFixture {
    FailedCommandFixture() : stall(load_fixture("cfs_k2plus_unload_hub_stall.json")) {
        CfsTestAccess::answer_unit_registration(*backend, json::object());
        AmsState::instance().init_subjects(true);
        feed(json{{"box", load_fixture("cfs_fork_four_box_L8MMBCCK.json")}});
        feed(json{{"box", {{"loaded_slot", 1}, {"filament_detected", true}}}});
    }

    ~FailedCommandFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const json& params) {
        json notification;
        notification["params"] = json::array({params, 0.0});
        backend->fire_status(notification);
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
        helix::ui::UpdateQueue::instance().drain();
    }

    void console() {
        for (const auto& line : stall["console"]) {
            (void)backend->classify_error(line.get<std::string>(), helix::ClassifyContext{});
        }
    }

    /// The script's answer: Klipper's error for the BOX_UNLOAD it ran.
    void script_fails() {
        MoonrakerError err;
        err.type = MoonrakerErrorType::JSON_RPC_ERROR;
        err.message = stall["gcode_error"].get<std::string>();
        CfsTestAccess::fail_action(*backend, err);
        drain();
    }

    /// The app's unload, from dispatch to the box's frame after the failure.
    void failed_unload() {
        REQUIRE(backend->unload_filament(1).success());
        feed(stall["running"]);
        console();
        script_fails();
        feed(stall["failed"]);
    }

    [[nodiscard]] AmsAction action() const {
        return backend->get_system_info().action;
    }

    [[nodiscard]] static std::string status_line() {
        return lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject());
    }

    /// The failed frame with the box answering OK again.
    [[nodiscard]] json recovered() const {
        json frame = stall["failed"];
        auto& box = frame["box"];
        box["state"] = "IDLE";
        box["status"] = "OK";
        box["status_code"] = 0;
        box["boxes"][0]["state"] = "IDLE";
        box["boxes"][0]["status"] = "OK";
        box["boxes"][0]["status_code"] = 0;
        box["boxes"][0]["fault"] = nullptr;
        return frame;
    }

    json stall;
    helix::test::RegisteredWired<FailingCfs> backend;
};

struct FailedCommandTelemetryFixture : public FailedCommandFixture, public TelemetryTestFixture {};

std::vector<json> filament_ops(TelemetryManager& tm) {
    std::vector<json> out;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "filament_op") {
            out.push_back(e);
        }
    }
    return out;
}

} // namespace

TEST_CASE_METHOD(FailedCommandTelemetryFixture,
                 "An unload whose script failed is recorded as a failure with its cause",
                 "[ams][cfs][operation][telemetry]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto guards = tm.init_filament_op_observer();

    failed_unload();
    tm.flush_filament_ops();

    const auto events = filament_ops(tm);
    REQUIRE(events.size() == 1);
    CHECK(events[0]["op"] == "unload");
    CHECK(events[0]["outcome"] == "failed");
    CHECK(events[0]["error_class"] == "jam");
}

TEST_CASE_METHOD(FailedCommandTelemetryFixture,
                 "An unload from a slot clear of the toolhead sensor is recorded as an unload",
                 "[ams][cfs][operation][telemetry]") {
    // Slot 1 is loaded but its filament sits short of the toolhead sensor, so
    // the module skips the heat and cut and only pulls it back.
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto guards = tm.init_filament_op_observer();
    feed(json{{"filament_switch_sensor filament_sensor", {{"filament_detected", false}}}});

    REQUIRE(backend->unload_filament(1).success());
    // The sidebar's watchdog syncs while the module has yet to report.
    AmsState::instance().sync_from_backend();
    CHECK(action() == AmsAction::UNLOADING);
    json running = stall["running"];
    running["box"]["operation"]["steps"] =
        json::array({stall["running"]["box"]["operation"]["steps"][1]});
    feed(running);
    CHECK(action() == AmsAction::UNLOADING);

    json done = recovered();
    done["box"]["loaded_slot"] = -1;
    feed(done);
    CfsTestAccess::complete_action(*backend);
    drain();
    REQUIRE(action() == AmsAction::IDLE);
    tm.flush_filament_ops();

    const auto events = filament_ops(tm);
    REQUIRE(events.size() == 1);
    CHECK(events[0]["op"] == "unload");
    CHECK(events[0]["outcome"] == "success");
}

TEST_CASE_METHOD(FailedCommandFixture, "A fatal box fault stays on the status line until it clears",
                 "[ams][cfs][operation][reset]") {
    failed_unload();
    CHECK(action() == AmsAction::ERROR);
    CHECK(status_line() == "Hub motor stalled. It stalled while pulling filament back. "
                           "Check for a jam.");
    const auto fault = backend->current_error();
    REQUIRE(fault.has_value());
    // box.py has no error-clear command for a button to send.
    CHECK(fault->recovery_actions.empty());
    CHECK(fault->detail.rfind(status_line(), 0) == 0);
    CHECK(fault->detail.size() > status_line().size());

    // The module resends the fault with every frame while it stands.
    feed(json{{"box", {{"temp_c", 25}}}});
    feed(stall["failed"]);
    CHECK(action() == AmsAction::ERROR);

    SECTION("the box answers OK again") {
        feed(recovered());
    }
    SECTION("Klipper restarts") {
        CfsTestAccess::klipper_restarted(*backend);
        drain();
    }
    CHECK(action() == AmsAction::IDLE);
    CHECK(status_line() == "Idle");
}

TEST_CASE_METHOD(FailedCommandFixture, "A fault frame ahead of the script's error waits for it",
                 "[ams][cfs][operation]") {
    REQUIRE(backend->unload_filament(1).success());
    feed(stall["running"]);
    feed(stall["failed"]);
    // The script is still the app's to settle.
    CHECK(action() != AmsAction::ERROR);

    script_fails();
    CHECK(action() == AmsAction::ERROR);
    CHECK(status_line().rfind("Hub motor stalled", 0) == 0);
}

TEST_CASE_METHOD(FailedCommandFixture,
                 "The user's next command takes the fault off the status line",
                 "[ams][cfs][operation]") {
    failed_unload();
    REQUIRE(action() == AmsAction::ERROR);

    SECTION("one the app sends") {
        REQUIRE(backend->unload_filament(1).success());
        feed(stall["running"]);
    }
    SECTION("one from the console") {
        feed(stall["running"]);
    }
    CHECK(action() != AmsAction::ERROR);
    CHECK(action() != AmsAction::IDLE);
    CHECK(status_line().find("Hub motor stalled") == std::string::npos);
}

TEST_CASE_METHOD(FailedCommandFixture, "A console unload that failed shows the box's fault",
                 "[ams][cfs][operation]") {
    feed(stall["running"]);
    console();
    feed(stall["failed"]);

    CHECK(action() == AmsAction::ERROR);
    CHECK(status_line().rfind("Hub motor stalled", 0) == 0);
}

// A job that ends after a box fault clears the error the stock firmware keeps
// latched, so the next print's runout re-arms the toolhead sensor (#2250).

using helix::test::CfsLifecycleHelper;
using nlohmann::json;

namespace {

json useup_frame(int useup) {
    return helix::test::make_cfs_notification(helix::test::make_runout_box(useup));
}

long clears(const CfsLifecycleHelper& b) {
    return std::count(b.captured.begin(), b.captured.end(), std::string("BOX_ERROR_CLEAR"));
}

void drive(CfsLifecycleHelper& b, PrintJobState s) {
    helix::test::set_wire_state(b.state, s);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE("CFS job end: a key8xx `!!` line is a box fault", "[ams][cfs][2250]") {
    CHECK(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key840","msg":"box state error"})"));
    CHECK(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key899","values":[1,"B"]})"));
    // A Klipper-layer code from the same table is not the box's.
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key111","msg":"preheat"})"));
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line(R"(// {"code":"key840","msg":"echo"})"));
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line("!! Move out of range: 0.000 0.000 -5.000"));
}

TEST_CASE("CFS job end: a box fault is cleared once, when its job ends", "[ams][cfs][2250]") {
    enum class Fault { None, Runout, Code };
    struct Row {
        const char* name;
        bool fork; // the Fork dialect has no clear to send
        Fault fault;
        PrintJobState end;
        long clears;
    };
    const Row row =
        GENERATE(Row{"runout, cancelled", false, Fault::Runout, PrintJobState::CANCELLED, 1},
                 Row{"no fault", false, Fault::None, PrintJobState::CANCELLED, 0},
                 Row{"fault code, completed", false, Fault::Code, PrintJobState::COMPLETE, 1},
                 Row{"Fork runout", true, Fault::Runout, PrintJobState::CANCELLED, 0});
    INFO(row.name);

    HelixTestFixture fixture;
    helix::test::StartedBackend<CfsLifecycleHelper> backend;
    if (row.fork) {
        helix::CfsTestAccess::set_macro_variant_fork(backend);
    }
    drive(backend, PrintJobState::PRINTING);
    if (row.fault == Fault::Code) {
        helix::ClassifyContext ctx;
        ctx.is_printing = true;
        (void)backend.classify_error(R"(!! {"code":"key840","msg":"box state error"})", ctx);
    } else {
        backend.fire_status(useup_frame(0));
        if (row.fault == Fault::Runout) {
            backend.fire_status(useup_frame(1));
        }
    }
    REQUIRE(clears(backend) == 0);

    drive(backend, row.end);
    CHECK(clears(backend) == row.clears);
    // The next job owes nothing.
    drive(backend, PrintJobState::PRINTING);
    drive(backend, PrintJobState::COMPLETE);
    CHECK(clears(backend) == row.clears);
}

TEST_CASE("CFS re-words the fault on a spool that ran out when the language switches",
          "[ams][cfs][i18n]") {
    HelixTestFixture fixture;
    helix::test::StartedBackend<AmsBackendCfs> backend;

    // The box's runout latch is what words the fault, so the box has spoken first.
    backend.fire_status(helix::test::make_cfs_status_json());
    REQUIRE(backend.get_system_info().filament_runout);

    // Raised in German: the shown text has to be one a switch can move. An
    // unload that leaves filament at the nozzle of a used-up spool is the one
    // verdict stored already composed from two catalog keys; the others are
    // stored as a single key.
    ScopedLanguage de("de");
    CfsTestAccess::force_phase_intent(backend, AmsAction::UNLOADING);
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.get_system_info().action == AmsAction::ERROR);
    INFO(backend.get_system_info().operation_detail);
    REQUIRE(backend.get_system_info().operation_detail.rfind("Diese Spule ist leer", 0) == 0);

    // No new frame from the box: the backend re-words the fault it raised.
    ScopedLanguage fr("fr");
    backend.refresh_translated_texts();
    INFO(backend.get_system_info().operation_detail);
    CHECK(backend.get_system_info().operation_detail.rfind("Cette bobine est épuisée", 0) == 0);
}

// The fingerprint sink across a restart of the lane record store, on CFS. The
// QIDI Box file carries the same case for that backend.

using helix::CfsTestAccess;
using helix::printer::AmsBackendCfs;

using json = nlohmann::json;

// A start opens a new lane record store, which frees the one before it. The
// tracker's baseline sink runs inline on every Baseline and Unchanged
// observation and outlives that start, so it must follow the backend's pointer
// to its store rather than hold the store: the one the last read saw is freed.
//
// The record in the window is a meter's: update_slot_weight with persist, the
// call the consumption tracker makes, stages one whenever it lands. The store
// the start opened has not read, so the gate refuses that record's own save,
// and the fingerprint a poll confirms must not slip past the gate through the
// old store.
//
// Break: bind the sink to override_store_.get() instead of override_store_.
// The sink the first read bound then names the store open_lane_record_store()
// freed, and the poll in the window writes through it: a heap-use-after-free
// under ASAN.
TEST_CASE("CFS a restart never leaves the fingerprint sink on the replaced store",
          "[ams][cfs][store_restart]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredWired<AmsBackendCfs> harness(&api);
    auto& backend = *harness;
    // One present, tagged bay: its material and colour are the fingerprint.
    const json box = helix::test::make_unit_box_explicit(
        {"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"},
        {"unknown", "none", "none", "none"}, {"52", "-1", "-1", "-1"});
    const auto poll = [&backend, box]() { backend.fire_status(json{{"box", box}}); };

    // The first start reads its store, and that read binds the sink.
    poll();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(CfsTestAccess::last_rfid_uid(backend, 0) == "101001|0FF5500");

    // A restart frees that store and opens another. Reading CFS's records is
    // two requests, the bypass declaration and then the lanes; both are held,
    // so the window stays open.
    mock_printer.client.defer_next("server.database.get_item");
    mock_printer.client.defer_next("server.database.get_item");
    CfsTestAccess::call_on_started(backend);
    REQUIRE_FALSE(backend.lane_records_ready());

    // A meter's flush lands in that window and stages the bay's record.
    backend.update_slot_weight(0, 300.0f, 1000.0f, /*persist=*/true);
    REQUIRE(CfsTestAccess::get_override(backend, 0).has_value());

    // The box states the same spool again.
    poll();
    CHECK_FALSE(
        mock_printer.client.mock_db_get("lane_data", "lane1").contains("helix_fingerprint"));

    // Both reads land. The same poll now persists, through the new store.
    mock_printer.client.fire_deferred("server.database.get_item");
    mock_printer.client.fire_deferred("server.database.get_item");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(backend.lane_records_ready());
    backend.update_slot_weight(0, 300.0f, 1000.0f, /*persist=*/true);
    poll();
    const auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(stored.contains("helix_fingerprint"));
    CHECK(stored.at("helix_fingerprint") == "101001|0FF5500");
}

// The community box.py module skips the cut on an unload or a swap while its
// `[box] cut_pos_x` is unset (box_change.py _cutter_ready), and the unload then
// pulls on filament still held at the nozzle. CALIBRATE_CUT_POS refuses while
// filament is loaded, so in that state the filament comes out by hand.

using json = nlohmann::json;
using helix::calibration::CalibrationHistory;

namespace {

class ScriptCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }
    AmsError dispatch_action_script(std::string gcode) override {
        scripts.push_back(std::move(gcode));
        return AmsErrorHelper::success();
    }
    std::vector<std::string> scripts;
};

struct CutterGateFixture : public XMLTestFixture {
    CutterGateFixture() : box_settings(load_fixture("cfs_k2plus_configfile_box.json")) {
        CalibrationHistory::instance().clear();
        AmsState::instance().init_subjects(true);
        feed(json{{"box", load_fixture("cfs_fork_four_box_L8MMBCCK.json")}});
    }

    ~CutterGateFixture() override {
        CalibrationHistory::instance().clear();
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const json& params) {
        json notification;
        notification["params"] = json::array({params, 0.0});
        backend->fire_status(notification);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Filament in slot 1 and at the toolhead sensor.
    void filament_at_toolhead(bool detected) {
        feed(json{{"box", {{"loaded_slot", detected ? 1 : -1}, {"filament_detected", detected}}},
                  {"filament_switch_sensor filament_sensor", {{"filament_detected", detected}}}});
    }

    /// The configfile query's answer, as configfile.settings.
    void answer_configfile(const json& settings) {
        auto& calls = backend->wire().fake_client().rpc_calls;
        const auto it = std::find_if(calls.rbegin(), calls.rend(), [](const auto& c) {
            return c.params.contains("objects") && c.params["objects"].contains("configfile");
        });
        REQUIRE(it != calls.rend());
        auto cb = it->success_cb;
        cb(json{{"result", {{"status", {{"configfile", {{"settings", settings}}}}}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    [[nodiscard]] json calibrated_settings() const {
        json s = box_settings;
        s["box"]["cut_pos_x"] = -7.4;
        return s;
    }

    [[nodiscard]] HeadFilamentOps ops() const {
        return backend->head_filament_ops(0);
    }

    json box_settings;
    helix::test::RegisteredWired<ScriptCfs> backend;
};

} // namespace

TEST_CASE_METHOD(CutterGateFixture, "An uncalibrated cutter blocks disengaging the external spool",
                 "[ams][cfs][cutter_gate][bypass]") {
    // box.py's BOX_UNLOAD frees external filament through _free_filament,
    // which skips the cut the same way.
    const json external_at_head{
        {"box", {{"loaded_slot", 16}, {"filament_detected", true}}},
        {"filament_switch_sensor filament_sensor", {{"filament_detected", true}}}};
    SECTION("no cut position: refused, nothing sent") {
        answer_configfile(box_settings);
        feed(external_at_head);
        REQUIRE(backend->is_bypass_active());
        CHECK(backend->disable_bypass().result == AmsResult::WRONG_STATE);
        CHECK(backend->scripts.empty());
    }
    SECTION("calibrated: the unload runs") {
        answer_configfile(calibrated_settings());
        feed(external_at_head);
        REQUIRE(backend->is_bypass_active());
        CHECK(backend->disable_bypass().success());
        CHECK(backend->scripts.size() == 1);
    }
}

TEST_CASE_METHOD(CutterGateFixture, "A cut position saved from the console lets the unload run",
                 "[ams][cfs][cutter_gate]") {
    answer_configfile(box_settings);
    filament_at_toolhead(true);
    REQUIRE(ops().unload == FilamentOpSupport::Unavailable);

    // CALIBRATE_CUT_POS run from Fluidd: configfile keeps the old answer.
    (void)backend->classify_error("// Config update without restart successful",
                                  helix::ClassifyContext{});
    CHECK(ops().unload == FilamentOpSupport::Unavailable);
    (void)backend->classify_error("// Cut calibration saved cut_pos_x=-8.7000",
                                  helix::ClassifyContext{});
    CHECK(ops().unload == FilamentOpSupport::Automatic);
}

TEST_CASE_METHOD(CutterGateFixture, "No configfile answer yet blocks nothing",
                 "[ams][cfs][cutter_gate]") {
    filament_at_toolhead(true);
    CHECK(ops().unload == FilamentOpSupport::Automatic);

    // An answer with no [box] section says nothing about the cutter either.
    answer_configfile(json{{"printer", {{"kinematics", "corexy"}}}});
    CHECK(ops().unload == FilamentOpSupport::Automatic);
}
