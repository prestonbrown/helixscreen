// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_calibration_holds.h"
#include "ui_emergency_stop.h"
#include "ui_panel_belt_tension.h"
#include "ui_panel_calibration_pid.h"
#include "ui_panel_calibration_zoffset.h"
#include "ui_panel_input_shaper.h"
#include "ui_panel_motor_ripple.h"
#include "ui_panel_screws_tilt.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../test_helpers/fresh_printer_state.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "bed_mesh_probe_time.h"
#include "calibration_abort.h"
#include "calibration_catalog.h"
#include "core/update_queue.h"
#include "display_awake_hold.h"
#include "macro_executor.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "pa_tuning.h"
#include "printer_calibration_state.h"
#include "printer_detector.h"
#include "printer_network_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "probe_sensor_types.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <lvgl.h>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::calibration;
using helix::ZOffsetCalibrationStrategy;

namespace {

std::vector<std::string> ids(const std::vector<StepInfo>& steps) {
    std::vector<std::string> out;
    for (const auto& s : steps) {
        out.emplace_back(s.id);
    }
    return out;
}

const StepInfo* step_named(const std::vector<StepInfo>& steps, const std::string& id) {
    for (const auto& s : steps) {
        if (id == s.id) {
            return &s;
        }
    }
    return nullptr;
}

/// A K2 Plus on Jacobean firmware: its firmware routines (motors, belts, cutter, probe
/// scan), its PRTouch probe, an accelerometer, measured pressure advance, corexy.
CatalogInputs k2_jacobean() {
    CatalogInputs in;
    in.has_probe = true;
    in.has_bed_mesh = true;
    in.has_accelerometer = true;
    in.routines = {"motor_calibration", "extruder_calibration", "belt_tension", "cutter",
                   "probe_scan_calibration"};
    in.has_pa_cal = true;
    in.supports_belt_compare = true;
    in.z_strategy = ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    in.nozzle_contact_probe = true;
    in.probe_sets_nozzle_height = true;
    in.tier_overrides = tier_overrides_from(
        PrinterDetector::get_calibration_step_tiers("Creality K2 Plus (Jacobean firmware)"));
    return in;
}

} // namespace

TEST_CASE("a printer with no calibration hardware still offers its heaters and print tuners",
          "[calibration_catalog]") {
    CHECK(ids(applicable_steps(CatalogInputs{})) ==
          std::vector<std::string>{"heaters", "pa_tuning", "first_layer_coach"});
    // One pressure advance tile: the printed test where nothing measures, else the measured run.
    CHECK(pressure_advance_entry(applicable_steps(CatalogInputs{})) == PaEntry::PrintedTest);
    CHECK(pressure_advance_entry(applicable_steps(k2_jacobean())) == PaEntry::Measured);
    CHECK(pressure_advance_entry({}) == PaEntry::None);
}

TEST_CASE("Z offset asks for paper and hands only for a paper test", "[calibration_catalog]") {
    struct Case {
        ZOffsetCalibrationStrategy strategy;
        bool contact;
        bool paper;
    };
    const Case cases[] = {
        {ZOffsetCalibrationStrategy::PROBE_CALIBRATE, false, true},
        {ZOffsetCalibrationStrategy::ENDSTOP, false, true},
        {ZOffsetCalibrationStrategy::FIRMWARE_MANAGED, false, false},
        {ZOffsetCalibrationStrategy::PROBE_CALIBRATE, true, false},
        {ZOffsetCalibrationStrategy::ENDSTOP, true, false},
    };
    for (const auto& c : cases) {
        CAPTURE(static_cast<int>(c.strategy), c.contact);
        CatalogInputs in;
        in.has_probe = true;
        in.z_strategy = c.strategy;
        in.nozzle_contact_probe = c.contact;
        const auto steps = applicable_steps(in);
        const StepInfo* z = step_named(steps, "z_offset");
        REQUIRE(z != nullptr);
        CHECK(z->needs_hands == c.paper);
        CHECK(((z->prereqs & kPrereqPaper) != 0) == c.paper);
        CHECK(((prerequisites_for(steps) & kPrereqPaper) != 0) == c.paper);
    }
}

TEST_CASE("only probes that touch with the nozzle skip the paper test", "[calibration_catalog]") {
    using helix::sensors::probe_contacts_nozzle;
    using helix::sensors::ProbeSensorType;
    CHECK(probe_contacts_nozzle(ProbeSensorType::TAP));
    CHECK(probe_contacts_nozzle(ProbeSensorType::SMART_EFFECTOR));
    CHECK(probe_contacts_nozzle(ProbeSensorType::PRTOUCH_V2));
    CHECK(probe_contacts_nozzle(ProbeSensorType::LOADCELL));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::STANDARD));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::BLTOUCH));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::KLICKY));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::EDDY_CURRENT));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::CARTOGRAPHER));
    CHECK_FALSE(probe_contacts_nozzle(ProbeSensorType::BEACON));
    CHECK(probe_contacts_nozzle(ProbeSensorType::PRTOUCH_V3));
}

TEST_CASE("only Creality's probes set the nozzle height themselves", "[calibration_catalog]") {
    using helix::sensors::probe_sets_nozzle_height;
    using helix::sensors::probe_type_from_string;
    using helix::sensors::ProbeSensorType;
    // The database names the K2's probe by this id.
    CHECK(probe_type_from_string("prtouch_v3") == ProbeSensorType::PRTOUCH_V3);
    CHECK(probe_sets_nozzle_height(ProbeSensorType::PRTOUCH_V2));
    CHECK(probe_sets_nozzle_height(ProbeSensorType::PRTOUCH_V3));
    // Tap and a load cell still need PROBE_CALIBRATE to find the trigger offset.
    CHECK_FALSE(probe_sets_nozzle_height(ProbeSensorType::TAP));
    CHECK_FALSE(probe_sets_nozzle_height(ProbeSensorType::LOADCELL));
    CHECK_FALSE(probe_sets_nozzle_height(ProbeSensorType::STANDARD));
}

TEST_CASE("the K2 Plus on Jacobean firmware gets its database tiers", "[calibration_catalog]") {
    const auto steps = applicable_steps(k2_jacobean());
    CHECK(ids(steps) == std::vector<std::string>{
                            "motor_calibration", "extruder_calibration", "belt_tension", "cutter",
                            "probe_scan_calibration", "heaters", "bed_mesh", "input_shaper",
                            "pressure_advance", "belt_compare", "pa_tuning", "first_layer_coach"});
    const auto tier = [&](const char* id) {
        const StepInfo* s = step_named(steps, id);
        REQUIRE(s != nullptr);
        return s->tier;
    };
    CHECK(tier("cutter") == Tier::Required);
    CHECK(tier("heaters") == Tier::Required);
    CHECK(tier("bed_mesh") == Tier::Required);
    CHECK(tier("belt_tension") == Tier::Recommended);
    CHECK(tier("input_shaper") == Tier::Recommended);
    CHECK(tier("pressure_advance") == Tier::Optional);
    // Not named in its database entry: the default tier.
    CHECK(tier("belt_compare") == Tier::Optional);
    // PRTouch sets the nozzle height: no Z offset step, so no paper.
    CHECK((prerequisites_for(steps) & kPrereqPaper) == 0);
}

TEST_CASE("a heater with no tuning keeps Heaters at its tier, and an untuned bed is required",
          "[calibration_catalog]") {
    CatalogInputs in = k2_jacobean();
    in.has_heated_bed = true;

    SECTION("an untuned bed") {
        in.nozzle_tuned = true;
        const auto steps = applicable_steps(in);
        const StepInfo* heaters = step_named(steps, "heaters");
        CHECK(heaters->tier == Tier::Required);
        CHECK(heaters->bed == BedTuning::Required);
        CHECK(heaters->tunes_bed);
    }
    SECTION("an untuned nozzle leaves a tuned bed to the owner") {
        in.bed_tuned = true;
        const auto steps = applicable_steps(in);
        const StepInfo* heaters = step_named(steps, "heaters");
        CHECK(heaters->tier == Tier::Required);
        CHECK(heaters->bed == BedTuning::Optional);
        CHECK_FALSE(heaters->tunes_bed);
    }
    SECTION("no database tier: the default") {
        in.tier_overrides.clear();
        in.bed_tuned = true;
        CHECK(step_named(applicable_steps(in), "heaters")->tier == Tier::Recommended);
    }
}

TEST_CASE("the Heaters step counts the bed's minutes only while it tunes the bed",
          "[calibration_catalog]") {
    const HeaterPricing nozzle{46.0f, 0.25f, false, false, true};
    const HeaterPricing bed{70.0f, 2.0f, true, false, true};
    const int nozzle_only = heaters_step_minutes({nozzle});
    const int both = heaters_step_minutes({nozzle, bed});
    REQUIRE(both > nozzle_only);

    StepInfo step;
    step.kind = StepKind::Heaters;
    step.bed = BedTuning::Optional;
    price_heaters_step(step, {nozzle, bed});
    CHECK(step.minutes == nozzle_only);
    CHECK(step.bed_minutes == both - nozzle_only);

    step.bed = BedTuning::Required;
    step.tunes_bed = true;
    price_heaters_step(step, {nozzle, bed});
    CHECK(step.minutes == both);
}

TEST_CASE("database tier entries with an unknown step or tier are dropped",
          "[calibration_catalog]") {
    const auto overrides = tier_overrides_from({{"cutter", "required"},
                                                {"cutter_typo", "required"},
                                                {"heaters", "mandatory"},
                                                {"bed_mesh", "on_request"}});
    REQUIRE(overrides.size() == 2);
    CHECK(overrides[0] == TierOverride{"cutter", Tier::Required});
    CHECK(overrides[1] == TierOverride{"bed_mesh", Tier::OnRequest});

    // A tier for a step the printer lacks does not make the step appear.
    CatalogInputs in;
    in.tier_overrides = overrides;
    CHECK(step_named(applicable_steps(in), "cutter") == nullptr);
}

TEST_CASE("the first-layer coach in the catalog needs the owner for the whole print",
          "[calibration_catalog][first_layer_coach]") {
    const auto steps = applicable_steps(CatalogInputs{});
    const StepInfo* coach = step_named(steps, "first_layer_coach");
    REQUIRE(coach != nullptr);
    CHECK(coach->tier == Tier::OnRequest);
    CHECK(coach->needs_hands);
    // Only the heating and homing is walk-away; the strips are watched.
    CHECK(coach->minutes - step_hands_minutes(*coach) == kPaTowerHeatHomeMinutes);
    CHECK(step_hands_minutes(*coach) > 10);
}

TEST_CASE("pressure advance tuning in the catalog is mostly walk-away",
          "[calibration_catalog][pa_tuner][pa_time]") {
    const auto steps = applicable_steps(CatalogInputs{});
    const StepInfo* pa = step_named(steps, "pa_tuning");
    REQUIRE(pa != nullptr);
    CHECK(pa->needs_hands);
    const int hands = step_hands_minutes(*pa);
    CHECK(hands > 0);
    CHECK(hands < pa->minutes - hands);
    // The tower's own estimate, not a fixed guess.
    CHECK(pa->minutes ==
          linear_pa_tower_estimate(helix::pa::estimate_print_seconds(helix::pa::TestPrintParams{}))
              .total_minutes());
}

TEST_CASE("tuner time estimates scale with the towers and split printing from judging",
          "[calibration_catalog][pa_tuner][pa_time]") {
    const TimeEstimate one = firmware_pa_tower_estimate();
    CHECK(one.walk_away_minutes >= 30);
    CHECK(one.hands_minutes > 0);
    CHECK(one.hands_minutes < one.walk_away_minutes);

    // Direct drive prints three towers, bowden four: about 1h40 and 2h15.
    const TimeEstimate dd = nonlinear_pa_run_estimate(3);
    CHECK(dd.walk_away_minutes == 3 * one.walk_away_minutes);
    CHECK(dd.hands_minutes == 3 * one.hands_minutes);
    CHECK(dd.total_minutes() >= 95);
    CHECK(dd.total_minutes() <= 110);
    CHECK(nonlinear_pa_run_estimate(4).total_minutes() == 4 * one.total_minutes());
    CHECK(nonlinear_pa_run_estimate(0).total_minutes() == 0);

    // A part minute of printing rounds up.
    const TimeEstimate lin = linear_pa_tower_estimate(10 * 60 + 1);
    CHECK(lin.walk_away_minutes == 11 + kPaTowerHeatHomeMinutes);
    CHECK(lin.hands_minutes == kPaTowerJudgeMinutes);
}

TEST_CASE("the Calibration screen lists its tiles in the catalog's run order",
          "[calibration_catalog]") {
    std::ifstream f("ui_xml/calibration_hub_overlay.xml");
    REQUIRE(f.good());
    std::stringstream buf;
    buf << f.rdbuf();
    const std::string xml = buf.str();
    // Each tile's step id, in document order.
    std::vector<std::string> tiles;
    const std::string tag = "<calibration_hub_tile";
    for (size_t at = xml.find(tag); at != std::string::npos; at = xml.find(tag, at + 1)) {
        const size_t end = xml.find("/>", at);
        const size_t step = xml.find(" step=\"", at);
        REQUIRE(step < end);
        const size_t open = step + 7;
        tiles.push_back(xml.substr(open, xml.find('"', open) - open));
    }
    // The printed pressure advance test has no tile of its own: pressure_advance_entry().
    std::vector<std::string> expected;
    for (const char* id : all_step_ids()) {
        if (std::string(id) != "pa_tuning") {
            expected.push_back(id);
        }
    }
    CHECK(tiles == expected);
}

TEST_CASE("the guided run prices the bed mesh from the probe and grid, like the bed mesh screen",
          "[calibration][bed_mesh]") {
    const auto mesh_minutes = [](bool scanning, int points) {
        CatalogInputs in;
        in.has_probe = true;
        in.has_bed_mesh = true;
        in.scanning_probe = scanning;
        in.mesh_points = points;
        for (const auto& step : applicable_steps(in)) {
            if (step.kind == StepKind::BedMesh) {
                return step.minutes;
            }
        }
        return -1;
    };
    CHECK(mesh_minutes(true, 81) == helix::bed_mesh::kScanningMeshMinutes);
    CHECK(mesh_minutes(false, 25) == helix::bed_mesh::probing_minutes(false, 25));
    CHECK(mesh_minutes(false, 81) > mesh_minutes(false, 25));
}

// The mock routes the two halves of the sequence to different objects:
// printer.emergency_stop queues helix::ui::queue_update(SHUTDOWN) onto the
// process-global PrinterState (fires when the queue is drained), while
// printer.firmware_restart delivers notify_klippy_disconnected synchronously,
// sets THIS client's klippy_state to STARTUP, and returns it to READY on a
// background thread after 3 s divided by the speedup. So M112 is proven by the
// global state's subject, the restart by the client leaving and re-entering READY.
TEST_CASE_METHOD(LVGLTestFixture, "emergency_stop_and_restart sends M112 then a firmware restart",
                 "[calibration][abort]") {
    helix::PrinterState state;
    state.init_subjects(false);
    // Speedup 1000: the mock's 3 s firmware restart takes ~10 ms of real time.
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24, 1000.0);
    MoonrakerAPIMock api(client, state);
    // The mock's M112 lands on the global state; its subjects must exist, and
    // READY is 0, so an uninitialised subject would pass the check below.
    get_printer_state().init_subjects(false);
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);

    // Every webhooks state the client announces and its klippy disconnect, in
    // order. The return to READY is announced from the mock's restart thread, so
    // the record is shared and locked, and outlives this frame for a thread that
    // reports late.
    struct WebhookStates {
        std::mutex mutex;
        std::vector<std::string> seen;
    };
    auto states = std::make_shared<WebhookStates>();
    client.register_notify_update([states](const nlohmann::json& notification) {
        const auto params = notification.find("params");
        if (params == notification.end() || !params->is_array() || params->empty()) {
            return;
        }
        const auto webhooks = (*params)[0].find("webhooks");
        if (webhooks == (*params)[0].end() || !webhooks->contains("state")) {
            return;
        }
        std::lock_guard<std::mutex> lock(states->mutex);
        states->seen.push_back((*webhooks)["state"].get<std::string>());
    });
    client.register_method_callback("notify_klippy_disconnected", "calibration_abort_test",
                                    [states](const nlohmann::json&) {
                                        std::lock_guard<std::mutex> lock(states->mutex);
                                        states->seen.emplace_back("disconnected");
                                    });
    const auto announced = [&states] {
        std::lock_guard<std::mutex> lock(states->mutex);
        return states->seen;
    };

    helix::emergency_stop_and_restart(&api, "Test");

    // restart_firmware ran inside M112's success callback, synchronously: the
    // restart had begun by the time the helper returned. The client's own state
    // cannot say so, since its restart thread may already have returned it to
    // READY on a slow runner.
    const auto at_return = announced();
    const auto restart = std::find(at_return.begin(), at_return.end(), "disconnected");
    REQUIRE(restart != at_return.end());
    // The mock announces M112's shutdown to this client too, ahead of the restart.
    CHECK(std::find(at_return.begin(), restart, "shutdown") != restart);

    bool saw_shutdown = false;
    bool back_to_ready = false;
    for (int i = 0; i < 400 && !back_to_ready; ++i) {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_tick_inc(5);
        lv_timer_handler_safe();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        saw_shutdown =
            saw_shutdown || static_cast<helix::KlippyState>(lv_subject_get_int(
                                get_printer_state().network_state().get_klippy_state_subject())) ==
                                helix::KlippyState::SHUTDOWN;
        back_to_ready =
            saw_shutdown && client.get_klippy_state() == MoonrakerClientMock::KlippyState::READY;
    }
    CHECK(saw_shutdown);
    CHECK(back_to_ready);
}

using json = nlohmann::json;
using namespace helix;

TEST_CASE_METHOD(FreshPrinterState, "Calibration characterization: manual probe updates from JSON",
                 "[characterization][calibration][manual_probe]") {
    struct Row {
        json status;
        int active, microns;
    };
    // One sequence: an absent key leaves its subject where it was.
    const Row rows[] = {
        {{{"manual_probe", {{"is_active", true}, {"z_position", 0.125}}}}, 1, 125},
        {{{"manual_probe", {{"z_position", 0.025}}}}, 1, 25},
        {{{"manual_probe", {{"z_position", 1.234}}}}, 1, 1234},
        {{{"manual_probe", {{"z_position", -0.05}}}}, 1, -50},
        {{{"toolhead", {{"position", {100.0, 200.0, 30.0}}}}}, 1, -50},
        {{{"manual_probe", {{"is_active", false}}}}, 0, -50},
    };
    auto& cal = state.calibration_state();
    for (const Row& row : rows) {
        CAPTURE(row.status.dump());
        state.update_from_status(row.status);
        CHECK(lv_subject_get_int(cal.get_manual_probe_active_subject()) == row.active);
        CHECK(lv_subject_get_int(cal.get_manual_probe_z_position_subject()) == row.microns);
    }
}

TEST_CASE_METHOD(FreshPrinterState, "Calibration characterization: motor state updates from JSON",
                 "[characterization][calibration][motors]") {
    auto steppers = [](bool x, bool others) -> json {
        return {{"stepper_enable",
                 {{"steppers",
                   {{"stepper_x", x},
                    {"stepper_y", others},
                    {"stepper_z", others},
                    {"extruder", others}}}}}};
    };
    struct Row {
        json status;
        int enabled;
    };
    const Row rows[] = {
        {steppers(true, true), 1},
        // idle_timeout is activity, not motor state.
        {{{"idle_timeout", {{"state", "Idle"}}}}, 1},
        {steppers(false, false), 0},
        {{{"toolhead", {{"position", {100.0, 200.0, 30.0}}}}}, 0},
        {steppers(true, false), 1}, // any one stepper counts
    };
    for (const Row& row : rows) {
        CAPTURE(row.status.dump());
        state.update_from_status(row.status);
        CHECK(lv_subject_get_int(state.calibration_state().get_motors_enabled_subject()) ==
              row.enabled);
    }
}

// A calibration screen shows the E-stop and keeps the display awake while the app
// has the machine moving or heating, and keeps the display awake while it waits on
// the user's hands.

using helix::calibration::StageHolds;
using helix::calibration::StageNeeds;

namespace {

int busy_count() {
    return EmergencyStopOverlayTestAccess::machine_busy_count(EmergencyStopOverlay::instance());
}

bool awake() {
    return helix::display_awake_hold().is_held();
}

struct HeldRoutineFixture : LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};

    HeldRoutineFixture() {
        get_printer_state().init_subjects(false);
    }
    ~HeldRoutineFixture() override {
        settle();
    }
    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    static helix::MachineGcode routine() {
        helix::MachineGcode cmd;
        cmd.gcode = cmd.log_name = "CUTTER_CALIBRATE";
        cmd.display_name = "Cutter position";
        return cmd;
    }
};

} // namespace

TEST_CASE("A stage's holds follow the stage and end with the screen", "[calibration_holds]") {
    REQUIRE(busy_count() == 0);
    REQUIRE_FALSE(awake());
    {
        StageHolds holds;
        holds.apply(StageNeeds{/*machine_busy=*/true, /*hands_on=*/false});
        CHECK(busy_count() == 1);
        // A machine the app has moving keeps the screen up as a print does.
        CHECK(awake());

        // A repeated stage change takes nothing twice.
        holds.apply(StageNeeds{true, true});
        CHECK(busy_count() == 1);
        CHECK(awake());

        holds.apply(StageNeeds{false, true});
        CHECK(busy_count() == 0);
        CHECK(awake());

        holds.apply(StageNeeds{false, false});
        CHECK_FALSE(awake());

        holds.apply(StageNeeds{true, true});
        holds.release();
        CHECK(busy_count() == 0);
        CHECK_FALSE(awake());

        holds.apply(StageNeeds{true, true});
    }
    // Destroying the screen's holds releases what it still had.
    CHECK(busy_count() == 0);
    CHECK_FALSE(awake());
}

TEST_CASE_METHOD(HeldRoutineFixture, "A firmware routine shows the E-stop until its script ends",
                 "[calibration_holds]") {
    client.defer_next("printer.gcode.script");
    helix::calibration::start_held_calibration_gcode(&api, routine(), /*needs_home=*/false,
                                                     "[HoldsTest]");
    settle();
    CHECK(busy_count() == 1);

    // The screen stays up while the routine runs.
    CHECK(awake());

    SECTION("it answers") {
        client.fire_deferred("printer.gcode.script");
    }
    SECTION("it fails") {
        client.fire_deferred_error("printer.gcode.script",
                                   MoonrakerError::unknown("mock: routine failed"));
    }
    settle();
    CHECK(busy_count() == 0);
    CHECK_FALSE(awake());
}

TEST_CASE("Each calibration screen holds the E-stop while it moves and the screen while it waits",
          "[calibration_holds]") {
    using Pid = PIDCalibrationPanel::State;
    CHECK(PIDCalibrationPanel::stage_needs(Pid::CALIBRATING).machine_busy);
    CHECK_FALSE(PIDCalibrationPanel::stage_needs(Pid::IDLE).machine_busy);
    CHECK_FALSE(PIDCalibrationPanel::stage_needs(Pid::COMPLETE).machine_busy);

    using Zo = ZOffsetCalibrationPanel::State;
    for (Zo s : {Zo::WARMING, Zo::PROBING}) {
        CHECK(ZOffsetCalibrationPanel::stage_needs(s).machine_busy);
        CHECK_FALSE(ZOffsetCalibrationPanel::stage_needs(s).hands_on);
    }
    // The paper test: the nozzle sits at the bed and the user's hands are under it.
    CHECK(ZOffsetCalibrationPanel::stage_needs(Zo::ADJUSTING).machine_busy);
    CHECK(ZOffsetCalibrationPanel::stage_needs(Zo::ADJUSTING).hands_on);
    for (Zo s : {Zo::IDLE, Zo::SAVING, Zo::COMPLETE, Zo::ERROR}) {
        CHECK_FALSE(ZOffsetCalibrationPanel::stage_needs(s).machine_busy);
        CHECK_FALSE(ZOffsetCalibrationPanel::stage_needs(s).hands_on);
    }

    using Is = InputShaperPanel::State;
    CHECK(InputShaperPanel::stage_needs(Is::MEASURING).machine_busy);
    CHECK_FALSE(InputShaperPanel::stage_needs(Is::RESULTS).machine_busy);

    using St = ScrewsTiltPanel::State;
    CHECK(ScrewsTiltPanel::stage_needs(St::PROBING).machine_busy);
    CHECK_FALSE(ScrewsTiltPanel::stage_needs(St::RESULTS).machine_busy);
    CHECK(ScrewsTiltPanel::stage_needs(St::RESULTS).hands_on);

    using Bt = BeltTensionPanel::ViewState;
    using Tp = BeltTensionPanel::TunePhase;
    CHECK(BeltTensionPanel::stage_needs(Bt::RUNNING, Tp::ADJUST).machine_busy);
    CHECK_FALSE(BeltTensionPanel::stage_needs(Bt::RUNNING, Tp::ADJUST).hands_on);
    CHECK(BeltTensionPanel::stage_needs(Bt::TUNING, Tp::SWEEPING).machine_busy);
    CHECK_FALSE(BeltTensionPanel::stage_needs(Bt::TUNING, Tp::ADJUST).machine_busy);
    for (Tp p : {Tp::ADJUST, Tp::SWEEPING, Tp::MATCHED, Tp::CALIBRATE, Tp::ALREADY_MATCHED}) {
        CHECK(BeltTensionPanel::stage_needs(Bt::TUNING, p).hands_on);
    }
    CHECK_FALSE(BeltTensionPanel::stage_needs(Bt::RESULTS, Tp::ADJUST).machine_busy);
    CHECK_FALSE(BeltTensionPanel::stage_needs(Bt::RESULTS, Tp::ADJUST).hands_on);

    using helix::ui::MotorRipplePanel;
    using Rv = MotorRipplePanel::View;
    CHECK(MotorRipplePanel::stage_needs(Rv::Running).machine_busy);
    CHECK_FALSE(MotorRipplePanel::stage_needs(Rv::Results).machine_busy);
}
