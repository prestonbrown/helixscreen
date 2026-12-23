// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_cfs_split_common.h"
#include "printer_motion_state.h"

TEST_CASE("CFS bypass: fork dialect commands the attended load", "[ams][cfs][bypass]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    CfsTestAccess::set_flat_fork(backend, /*external_index=*/4);

    SECTION("enable dispatches T<external>") {
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        REQUIRE(backend.dispatched[0] == "T4");
    }

    SECTION("no external entry in the payload means no bypass") {
        CfsTestAccess::set_flat_fork(backend, /*external_index=*/-1);
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::NOT_SUPPORTED);
        REQUIRE(backend.dispatched.empty());
    }

    SECTION("disable while engaged dispatches BOX_UNLOAD") {
        // Engaged = firmware named the external entry in loaded_slot.
        backend.fire_status(make_cfs_notification(json::parse(
            R"({"api_version": 1, "loaded_slot": 4, "slots": [
                 {"index": 0, "external": false, "present": true},
                 {"index": 1, "external": false, "present": true},
                 {"index": 2, "external": false, "present": true},
                 {"index": 3, "external": false, "present": true},
                 {"index": 4, "external": true,  "present": true}]})")));
        REQUIRE(backend.is_bypass_active());

        auto err = backend.disable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        REQUIRE(backend.dispatched[0] == "BOX_UNLOAD");
    }

    SECTION("disable when not engaged is a no-op success") {
        auto err = backend.disable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.empty());
    }
}

TEST_CASE("CFS bypass: stock dialect declaration + sensor derivation", "[ams][cfs][bypass]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    // Stock is the default schema; a full box frame is what flips supports_bypass on.
    backend.fire_status(make_cfs_notification(json::parse(
        R"({"state": "connect", "filament": 0, "enable": 1,
            "filament_useup": 0,
            "map": {"T1A": "T1A"},
            "T1": {"state": "connect", "filament": "None",
                   "vender": ["none"], "remain_len": ["-1"],
                   "color_value": ["-1"], "material_type": ["-1"]}})")));

    SECTION("first full box frame flips supports_bypass") {
        auto info = backend.get_system_info();
        REQUIRE(info.supports_bypass);
        CHECK_FALSE(backend.can_cancel_operation()); // its Cancel queues behind the load script
    }

    SECTION("enable stands the CFS down and declares; sensor feed confirms; "
            "sensor clear retracts") {
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        // No motion script exists for stock — but the box's print feed is
        // stood down so it cannot drive bay filament into the tube the
        // external spool occupies.
        REQUIRE(backend.captured == std::vector<std::string>{"BOX_ENABLE_CFS_PRINT ENABLE=0"});
        REQUIRE(backend.dispatched.empty());
        REQUIRE(backend.is_bypass_active()); // declaration half

        // Toolhead sensor sees hand-fed filament with no active lane.
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
        backend.fire_status(json{{"params", json::array({json::object(), 0})}});
        REQUIRE(backend.get_system_info().current_slot == -2);

        // Filament pulled back out: sentinel clears. The declaration itself
        // persists until the user toggles bypass off — is_bypass_active()
        // keeps reporting the declared half, matching the sidebar toggle.
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/false);
        backend.fire_status(json{{"params", json::array({json::object(), 0})}});
        REQUIRE(backend.get_system_info().current_slot == -1);
        REQUIRE(backend.is_bypass_active());
    }

    SECTION("disable re-arms the CFS and clears the declaration") {
        backend.enable_bypass();
        backend.captured.clear();

        auto err = backend.disable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.captured == std::vector<std::string>{"BOX_ENABLE_CFS_PRINT ENABLE=1"});
        REQUIRE_FALSE(backend.is_bypass_active());

        // Re-enable works after a disable.
        REQUIRE(backend.enable_bypass().result == AmsResult::SUCCESS);
    }

    SECTION("the box re-arming itself does NOT drop the declaration") {
        // enable=1 does not mean "someone re-enabled the CFS through Creality's
        // own screen": the frame below is the literal frame a K2 Plus sent after
        // re-arming with no host involved — no BOX_ENABLE_CFS_PRINT in
        // klippy.log, no disable_bypass() in ours (the only thing that sends
        // ENABLE=1), and the prints in that window were plain Moonraker
        // start_print calls from a third-party client.
        //
        // Dropping the declaration on enable=1 would bite only on the first full
        // frame after a restart (partial frames omit `enable`): bypass would
        // survive the session and die on relaunch, while the external spool was
        // still feeding the nozzle and Unload greyed out.
        backend.enable_bypass();
        REQUIRE(backend.is_bypass_active());

        backend.fire_status(make_cfs_notification(json::parse(
            R"({"state":"connect","filament":0,"auto_refill":0,"enable":1,
                "map":{"T1A":"T1A"},
                "T1":{"state":"connect","filament":"None","vender":["none"],
                      "remain_len":["-1"],"color_value":["-1"],
                      "material_type":["-1"]}})")));
        REQUIRE(backend.is_bypass_active());
    }

    SECTION("bay filament at the toolhead blocks enable") {
        CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/true,
                                        /*current_slot=*/2);
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::WRONG_STATE);
        REQUIRE(backend.dispatched.empty());
    }
}

TEST_CASE("CFS reports an unload after print only where the firmware does one",
          "[ams][cfs][unload_after_print]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    auto fork_box = [](bool unload) {
        json box = make_flat_fork_box();
        box["unload_after_print_enabled"] = unload;
        return make_cfs_notification(box);
    };

    SECTION("stock firmware states no option and always unloads") {
        backend.fire_status(make_cfs_notification(json::parse(R"({"state":"connect","filament":0,
            "auto_refill":0,"enable":1,"map":{"T1A":"T1A"},
            "T1":{"state":"connect","filament":"None","vender":["none"],"remain_len":["-1"],
                  "color_value":["-1"],"material_type":["-1"]}})")));
        CHECK(backend.auto_unloads_after_print());
    }
    SECTION("fork firmware with the option off leaves the filament in") {
        backend.fire_status(fork_box(false));
        CHECK_FALSE(backend.auto_unloads_after_print());
    }
    SECTION("fork firmware with the option on unloads") {
        backend.fire_status(fork_box(true));
        CHECK(backend.auto_unloads_after_print());
    }
}

TEST_CASE("CFS Endless Spool switch sends an explicit ENABLE", "[ams][cfs]") {
    const bool wanted = GENERATE(true, false);
    CAPTURE(wanted);

    helix::test::StartedBackend<CfsAutoRefillHelper> backend;
    json box = json::parse(R"({"state":"connect","filament":0,"enable":1,"map":{"T1A":"T1A"},
        "T1":{"state":"connect","filament":"None","vender":["none"],"remain_len":["-1"],
              "color_value":["-1"],"material_type":["-1"]}})");
    box["auto_refill"] = wanted ? 0 : 1;
    backend.fire_status(make_cfs_notification(box));
    drain_calib_queue();
    backend.captured.clear();

    REQUIRE(backend.set_endless_spool_enabled(wanted).success());
    CHECK(backend.captured == std::vector<std::string>{wanted ? "BOX_ENABLE_AUTO_REFILL ENABLE=1"
                                                              : "BOX_ENABLE_AUTO_REFILL ENABLE=0"});
    drain_calib_queue();
}

TEST_CASE("CFS calibration buttons follow the dialect, macros and motor objects",
          "[ams][cfs][calib][k2cal][2261]") {
    enum class Dialect { K1, K2, Fork };
    struct Row {
        const char* name;
        Dialect dialect;
        std::unordered_set<std::string> macros;
        bool belt_motors;
        bool motor_control; // Kalico's CALIBRATE_CUT_POS is a Python command, in no macro list
        bool belts, cutter, chute;
    };
    const Row row = GENERATE(
        Row{"K1", Dialect::K1, {"BELT_TENSION"}, true, false, false, true, true},
        Row{"K2, no macros", Dialect::K2, {}, true, false, false, false, false},
        Row{"Fork, no macros", Dialect::Fork, {}, true, false, false, false, false},
        Row{"K2, belts", Dialect::K2, {"BELT_TENSION"}, true, false, true, false, false},
        Row{"Fork, belts", Dialect::Fork, {"BELT_TENSION"}, true, false, true, false, false},
        Row{"K2, cutter", Dialect::K2, {"CALIBRATE_CUT_POS"}, true, false, false, true, false},
        Row{"K2, no belt motors", Dialect::K2, {"BELT_TENSION"}, false, false, false, false, false},
        Row{"Fork, no belt motors",
            Dialect::Fork,
            {"BELT_TENSION"},
            false,
            false,
            false,
            false,
            false},
        Row{"Fork, motor_control", Dialect::Fork, {"BELT_TENSION"}, true, true, true, true, false},
        Row{"K2, motor_control", Dialect::K2, {"BELT_TENSION"}, true, true, true, false, false});
    INFO(row.name);

    std::optional<MacroCacheScope> k1_macros;
    std::unique_ptr<CfsRemapHelper> backend;
    if (row.dialect == Dialect::K1) {
        k1_macros.emplace(row.macros);
        backend = std::make_unique<CfsK1RemapHelper>();
    } else {
        backend = std::make_unique<CfsK2CalibHelper>(row.macros, row.dialect == Dialect::Fork,
                                                     row.belt_motors, row.motor_control);
    }

    struct Button {
        const char* id;
        const char* flow;
        bool present;
    };
    for (const Button& b : {Button{"tension_belts", "cfs_belt_tension", row.belts},
                            Button{"calibrate_cutter", "cfs_cutter", row.cutter},
                            Button{"calibrate_purge_chute", "cfs_purge_chute", row.chute}}) {
        INFO(b.id);
        const auto action = find_action(*backend, b.id);
        REQUIRE(action.has_value() == b.present);
        if (b.present) {
            CHECK(action->section == "calibration");
            CHECK(action->type == helix::printer::ActionType::BUTTON);
            CHECK(action->guided_flow == b.flow);
            CHECK(action->enabled);
            CHECK(action->moves_machine);
        }
    }
    const auto sections = backend->get_device_sections();
    CHECK(std::any_of(sections.begin(), sections.end(), [](const auto& s) {
              return s.id == "calibration";
          }) == (row.belts || row.cutter || row.chute));
    CHECK(backend->cutter_calibration_takes_a_minute() == (row.dialect == Dialect::K1));
    if (const auto rfid = find_action(*backend, "refresh_rfid")) {
        CHECK(rfid->guided_flow.empty());
    }

    if (row.dialect != Dialect::K1) {
        if (!row.belts) {
            CHECK(backend->tension_belts(nullptr).result == AmsResult::NOT_SUPPORTED);
        } else {
            REQUIRE(backend->execute_device_action("tension_belts", {}).success());
            CHECK(backend->captured == std::vector<std::string>{"BELT_TENSION"});
            drain_calib_queue();
            backend->captured.clear();
        }
        if (!row.cutter) {
            CHECK(backend->calibrate_cutter(nullptr).result == AmsResult::NOT_SUPPORTED);
            CHECK(backend->captured.empty());
        } else {
            REQUIRE(backend->execute_device_action("calibrate_cutter", {}).success());
            CHECK(backend->captured == std::vector<std::string>{"CALIBRATE_CUT_POS"});
            drain_calib_queue();
        }
    }
}

TEST_CASE("CFS calibration runs one at a time and never during a print",
          "[ams][cfs][calib][k2cal]") {
    const bool k2 = GENERATE(false, true);
    CAPTURE(k2);

    std::unique_ptr<CfsCalibHelper> backend;
    if (k2) {
        backend = std::make_unique<CfsK2CalibHelper>(
            std::unordered_set<std::string>{"BELT_TENSION", "CALIBRATE_CUT_POS"});
    } else {
        backend = std::make_unique<CfsCalibHelper>();
    }
    const std::string macro = k2 ? "BELT_TENSION" : "BOX_FIND_CUT_POS";
    const char* action = k2 ? "tension_belts" : "calibrate_cutter";
    int results = 0;
    bool last_ok = false;
    auto done = [&](bool ok, const std::string&) {
        ++results;
        last_ok = ok;
    };
    auto start = [&]() {
        return k2 ? backend->tension_belts(done) : backend->calibrate_cutter(done);
    };

    backend->hold = {macro};
    REQUIRE(start().success());
    REQUIRE(backend->captured == std::vector<std::string>{macro});
    CHECK(start().result == AmsResult::BUSY);
    CHECK((k2 ? backend->calibrate_cutter(nullptr) : backend->start_chute_calibration([] {
          })).result == AmsResult::BUSY);
    CHECK_FALSE(find_action(*backend, "calibrate_cutter")->enabled);
    CHECK(find_action(*backend, action)->disable_reason == "Calibration in progress");
    CHECK(backend->captured.size() == 1);
    backend->release_held();
    drain_calib_queue();
    CHECK(results == 1);
    CHECK(find_action(*backend, action)->enabled);

    backend->hold.clear();
    backend->fail = {macro};
    REQUIRE(start().success());
    drain_calib_queue();
    CHECK(results == 2);
    CHECK_FALSE(last_ok);
    CHECK(find_action(*backend, action)->enabled);

    backend->captured.clear();
    for (auto state : {helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED}) {
        helix::test::set_wire_state(backend->state, state);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(start().user_msg == "Printer is busy with a print");
        CHECK(backend->calibrate_cutter(nullptr).user_msg == "Printer is busy with a print");
    }
    CHECK(backend->captured.empty());

    helix::test::set_wire_state(backend->state, helix::PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain();
    backend->fail.clear();
    CHECK(start().success());
    CHECK(backend->captured == std::vector<std::string>{macro});
    drain_calib_queue();
}

TEST_CASE("CFS cutter calibration sends BOX_FIND_CUT_POS through the long-send path (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    bool got_result = false;
    std::string result_line;
    auto err = backend.calibrate_cutter([&](bool ok, const std::string& line) {
        got_result = ok;
        result_line = line;
    });
    REQUIRE(err.success());
    // The macro takes no parameters; the completion callback overload is what
    // carries the long (~60s) runtime without an RPC timeout failing it.
    REQUIRE(backend.captured == std::vector<std::string>{"BOX_FIND_CUT_POS"});
    drain_calib_queue();
    CHECK(got_result);
}

TEST_CASE("CFS chute start, save and exit send their commands in order (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    bool ready = false;
    REQUIRE(backend.start_chute_calibration([&] { ready = true; }).success());
    drain_calib_queue();
    CHECK(ready);
    bool saved = false;
    REQUIRE(backend.save_chute_position([&] { saved = true; }).success());
    drain_calib_queue();
    CHECK(saved);
    REQUIRE(backend.exit_chute_calibration().success());
    CHECK(backend.captured ==
          std::vector<std::string>({"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO",
                                    "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_PREPARE",
                                    "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS",
                                    "BOX_CUSTOM_COMMAND CMD=Y_SAFE",
                                    "BOX_CUSTOM_COMMAND CMD=Y_SAFE"}));
}

TEST_CASE("CFS chute jog sends the stock screen's exact script form (#1282)", "[ams][cfs][calib]") {
    struct Row {
        bool x_axis;
        float mm;
        const char* move;
    };
    const Row row = GENERATE(Row{false, -10.0f, "Y-10.000"}, Row{false, 0.5f, "Y0.500"},
                             Row{true, -0.1f, "X-0.100"});
    CAPTURE(row.move);

    CfsCalibHelper backend;
    REQUIRE((row.x_axis ? backend.jog_chute_x(row.mm) : backend.jog_chute_y(row.mm)).success());
    CHECK(backend.captured ==
          std::vector<std::string>{std::string("SAVE_GCODE_STATE NAME=myMoveState\n G91\n G0 ") +
                                   row.move +
                                   " F3000\n M400\n RESTORE_GCODE_STATE NAME=myMoveState"});
}

TEST_CASE("CFS chute jog refuses a print and a non-K1 dialect on both axes", "[ams][cfs][calib]") {
    SECTION("while a print owns the machine") {
        CfsCalibHelper backend;
        helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(backend.jog_chute_x(1.0f).success());
        CHECK_FALSE(backend.jog_chute_y(1.0f).success());
        CHECK(backend.captured.empty());
    }
    SECTION("on a dialect without the calibration") {
        CfsRemapHelper backend;
        CHECK(backend.jog_chute_x(1.0f).result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.jog_chute_y(1.0f).result == AmsResult::NOT_SUPPORTED);
    }
}

TEST_CASE("CFS chute calibration cancelled during the home stops before PREPARE (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.hold = {"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"};
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    bool ready = false;
    REQUIRE(backend.start_chute_calibration([&] { ready = true; }, nullptr, cancel).success());
    REQUIRE(backend.captured == std::vector<std::string>{"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"});

    cancel->store(true); // the user leaves while the home is still running
    backend.release_held();
    drain_calib_queue();

    // The home cannot be aborted, but nothing downstream may go out: no
    // PREPARE, so the box is never left in adjust mode at the chute.
    CHECK(backend.captured == std::vector<std::string>{"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"});
    CHECK_FALSE(ready);
}

TEST_CASE("CFS chute step failures report once and say whether the position was saved",
          "[ams][cfs][calib][1282][2007]") {
    struct Row {
        const char* failing;
        bool save; // false = the start step
        std::vector<std::string> sent;
        bool position_saved;
    };
    const std::string cmd = "BOX_CUSTOM_COMMAND CMD=";
    const Row row = GENERATE_REF(
        Row{"XYZ_ZERO", false, {cmd + "XYZ_ZERO"}, false},
        Row{"COORDINATES_ADJUST_SAVE_POS",
            true,
            {cmd + "COORDINATES_ADJUST_SAVE_POS", cmd + "Y_SAFE"},
            false},
        Row{"Y_SAFE", true, {cmd + "COORDINATES_ADJUST_SAVE_POS", cmd + "Y_SAFE"}, true});
    INFO(row.failing);

    helix::test::FakeMoonrakerClient console;
    CfsCalibHelper backend(nullptr, &console);
    const auto handlers = console.live_handlers();
    backend.fail = {cmd + row.failing};
    int done = 0;
    int reports = 0;
    bool position_saved = false;
    MoonrakerError failure;
    auto report = [&](const MoonrakerError& err, bool was_saved) {
        ++reports;
        failure = err;
        position_saved = was_saved;
    };
    if (row.save) {
        REQUIRE(backend.save_chute_position([&] { ++done; }, report).success());
    } else {
        REQUIRE(backend
                    .start_chute_calibration([&] { ++done; },
                                             [&](const MoonrakerError& err) { report(err, false); })
                    .success());
    }
    drain_calib_queue();

    CHECK(done == 0);
    CHECK(reports == 1);
    CHECK(position_saved == row.position_saved);
    CHECK_FALSE(failure.message.empty());
    CHECK(failure.type == MoonrakerErrorType::JSON_RPC_ERROR);
    CHECK(backend.captured == row.sent);
    CHECK(console.live_handlers() == handlers);
}

TEST_CASE("CFS calibration steps complete in the queue pass after each answer",
          "[ams][cfs][calib][threading][1761]") {
    using helix::ui::UpdateQueueTestAccess;
    CfsLiveAckBackend backend;

    SECTION("cutter calibration: one answer, one pass") {
        bool got_result = false;
        REQUIRE(backend.calibrate_cutter([&](bool ok, const std::string&) { got_result = ok; })
                    .success());
        CHECK(UpdateQueueTestAccess::passes_until([&] { return got_result; }) == 1);
    }
    SECTION("chute calibration: home then prepare, one pass each") {
        bool ready = false;
        REQUIRE(backend.start_chute_calibration([&] { ready = true; }).success());
        CHECK(UpdateQueueTestAccess::passes_until([&] { return ready; }) == 2);
    }
    SECTION("chute save: save then re-park, one pass each") {
        bool saved = false;
        REQUIRE(backend.save_chute_position([&] { saved = true; }).success());
        CHECK(UpdateQueueTestAccess::passes_until([&] { return saved; }) == 2);
    }
}

TEST_CASE("CFS chute park failure keeps the pair the save wrote (#2007)",
          "[ams][cfs][calib][2007]") {
    CfsLiveAckBackend backend;
    backend.set_client_for_test(&backend.printer.client);
    backend.printer.client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR,
                                                  "Must home axis first", "CMD=Y_SAFE");
    bool position_saved = false;
    REQUIRE(backend
                .save_chute_position(nullptr, [&](const MoonrakerError&,
                                                  bool was_saved) { position_saved = was_saved; })
                .success());
    backend.printer.client.dispatch_gcode_response("cmd_save_extrude_pos x=152.50 y=219.50");
    drain_calib_queue();
    REQUIRE(position_saved);
    double x = 0.0, y = 0.0;
    REQUIRE(backend.last_chute_saved_position(x, y));
    CHECK(x == Catch::Approx(152.5));
    CHECK(y == Catch::Approx(219.5));
}

TEST_CASE("CFS load that fails restores the gcode state and the part fan", "[ams][cfs]") {
    helix::test::StartedBackend<CfsLiveAckBackend> backend;
    auto& client = backend.printer.client;
    backend.fire_status(make_cfs_notification(
        make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"})));
    drain_calib_queue();

    client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR, "key849", "SAVE_GCODE_STATE");
    REQUIRE(backend.load_filament(0).success());
    // The script is out and has failed; only the cleanup is left to send.
    client.clear_gcode_script_history();
    drain_calib_queue();

    const auto& sent = client.gcode_script_history();
    CHECK(std::count(sent.begin(), sent.end(), "BOX_RESTORE_FAN") == 1);
    CHECK(std::count(sent.begin(), sent.end(), "RESTORE_GCODE_STATE NAME=helix_cfs_load") == 1);
}

TEST_CASE("CFS Endless Spool switch records the box's answer in the queue pass after it",
          "[ams][cfs][threading][1847]") {
    helix::test::StartedBackend<CfsLiveAckBackend> backend;
    backend.fire_status(make_cfs_notification(json::parse(
        R"({"state":"connect","filament":0,"auto_refill":0,"enable":1,
            "map":{"T1A":"T1A"},
            "T1":{"state":"connect","filament":"None","vender":["none"],
                  "remain_len":["-1"],"color_value":["-1"],
                  "material_type":["-1"]}})")));
    drain_calib_queue();
    REQUIRE_FALSE(backend.get_system_info().endless_spool_enabled);

    REQUIRE(backend.set_endless_spool_enabled(true).success());
    CHECK(helix::ui::UpdateQueueTestAccess::passes_until(
              [&] { return backend.get_system_info().endless_spool_enabled; }) == 1);
}

TEST_CASE("CFS chute flow sends no move once a print holds the machine", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    const std::string kHome = "BOX_CUSTOM_COMMAND CMD=XYZ_ZERO";
    const std::string kPrepare = "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_PREPARE";
    const std::string kSave = "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS";
    auto print_starts = [&] {
        helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
        helix::ui::UpdateQueue::instance().drain();
    };
    bool ready = false;
    std::string failure;

    SECTION("the exit re-park") {
        print_starts();
        CHECK_FALSE(backend.exit_chute_calibration().success());
        CHECK(backend.captured.empty());
    }
    SECTION("a save") {
        print_starts();
        CHECK_FALSE(backend.save_chute_position().success());
        CHECK(backend.captured.empty());
    }
    SECTION("prepare after a home the print arrived during") {
        backend.hold = {kHome};
        REQUIRE(backend
                    .start_chute_calibration([&] { ready = true; },
                                             [&](const MoonrakerError& e) { failure = e.message; })
                    .success());
        print_starts();
        backend.release_held();
        drain_calib_queue();
        CHECK(backend.captured == std::vector<std::string>{kHome});
        CHECK_FALSE(ready);
        CHECK_FALSE(failure.empty());
    }
    SECTION("ready and the re-park after a prepare the print arrived during") {
        backend.hold = {kPrepare};
        REQUIRE(backend
                    .start_chute_calibration([&] { ready = true; },
                                             [&](const MoonrakerError& e) { failure = e.message; })
                    .success());
        print_starts();
        backend.release_held();
        drain_calib_queue();
        CHECK(backend.captured == std::vector<std::string>{kHome, kPrepare});
        CHECK_FALSE(ready);
        CHECK_FALSE(failure.empty());
    }
    SECTION("the re-park after a save that fails once the print has arrived") {
        backend.fail_later = {kSave};
        REQUIRE(backend
                    .save_chute_position(
                        nullptr, [&](const MoonrakerError& e, bool) { failure = e.message; })
                    .success());
        print_starts();
        backend.fail_held();
        drain_calib_queue();
        CHECK(backend.captured == std::vector<std::string>{kSave});
        CHECK_FALSE(failure.empty());
    }
    SECTION("the park after a save the print arrived during") {
        backend.hold = {kSave};
        bool saved = false;
        REQUIRE(backend.save_chute_position([&] { saved = true; }).success());
        print_starts();
        backend.release_held();
        drain_calib_queue();
        CHECK(backend.captured == std::vector<std::string>{kSave});
        CHECK(saved);
    }
}

TEST_CASE("CFS chute save refuses a toolhead that lost its homing", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    for (const char* axes : {"", "z", "xz", "yz"}) {
        lv_subject_set_string(backend.state.motion_state().get_homed_axes_subject(), axes);
        CHECK_FALSE(backend.save_chute_position().success());
        CHECK(backend.captured.empty());
    }
    lv_subject_set_string(backend.state.motion_state().get_homed_axes_subject(), "xy");
    CHECK(backend.save_chute_position().success());
    CHECK_FALSE(backend.captured.empty());
}

TEST_CASE("CFS chute failure after the caller left is not reported to it", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.fail = {"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"};
    auto cancel = std::make_shared<std::atomic<bool>>(true);
    bool failed = false;
    REQUIRE(backend
                .start_chute_calibration(
                    nullptr, [&](const MoonrakerError&) { failed = true; }, cancel)
                .success());
    drain_calib_queue();
    CHECK_FALSE(failed);
}

TEST_CASE("CFS echo lines parse by scanf's rules, all or nothing (#2165)", "[ams][cfs][calib]") {
    struct Chute {
        const char* line;
        bool ok;
        double x, y;
    };
    // A refused line leaves both outputs alone.
    for (const Chute& row : {
             Chute{"cmd_save_extrude_pos x=184.50 y=304.00", true, 184.5, 304.0},
             Chute{"SAVE_BOX_CFG ok: extrude_pos_x=184.5,extrude_pos_y=-304.0", true, 184.5,
                   -304.0},
             Chute{"cmd_save_extrude_pos x=-1.5   y= 2e1 ok", true, -1.5, 20.0},
             Chute{"SAVE_BOX_CFG ok: cut_pos_y=223.5", false, -1, -2},
             Chute{"", false, -1, -2},
             Chute{"cmd_save_extrude_pos x=184.5 y=", false, -1, -2},
             Chute{"cmd_save_extrude_pos x=184.5", false, -1, -2},
             Chute{"SAVE_BOX_CFG ok: extrude_pos_x=184.5;extrude_pos_y=3", false, -1, -2},
             Chute{"cmd_save_extrude_pos x=abc y=1", false, -1, -2},
         }) {
        INFO(row.line);
        double x = -1.0, y = -2.0;
        CHECK(AmsBackendCfs::parse_chute_save_line(row.line, x, y) == row.ok);
        CHECK(x == Catch::Approx(row.x));
        CHECK(y == Catch::Approx(row.y));
    }

    struct Cut {
        const char* line;
        bool ok;
        char axis;
        double value;
    };
    for (const Cut& row : {
             Cut{"Found cut position y: 304.0", true, 'y', 304.0},
             Cut{"Found cut position   x:-12.5", true, 'x', -12.5},
             Cut{"SAVE_BOX_CFG ok: cut_pos_y=223.5", false, '?', 7.0},
             Cut{"", false, '?', 7.0},
             Cut{"Found cut position y 304.0", false, '?', 7.0},
             Cut{"Found cut position y: ", false, '?', 7.0},
             Cut{"Found cut position ", false, '?', 7.0},
         }) {
        INFO(row.line);
        char axis = '?';
        double value = 7.0;
        CHECK(AmsBackendCfs::parse_cut_found_line(row.line, axis, value) == row.ok);
        CHECK(axis == row.axis);
        CHECK(value == Catch::Approx(row.value));
    }
}

TEST_CASE("CFS names each lane by its box number and bay letter", "[ams][cfs][lane_name]") {
    const helix::printer::AmsBackendCfs backend(nullptr, nullptr);
    CHECK(backend.lane_name(0) == "1A");
    CHECK(backend.lane_name(3) == "1D");
    CHECK(backend.lane_name(5) == "2B");
    CHECK(backend.lane_name(15) == "4D");
    // No bay: the bypass sentinel and indexes past the fourth box have no name,
    // so the caller falls back to the numbered label.
    CHECK(backend.lane_name(-2).empty());
    CHECK(backend.lane_name(16).empty());
}

TEST_CASE("CFS material codes, colors and slot names", "[ams][cfs]") {
    const auto catalog = FilamentCatalog::load_codes("cfs");
    const auto* pla = catalog.resolve_code("cfs", "01001");
    REQUIRE(pla != nullptr);
    CHECK(pla->brand == "Creality");
    CHECK(pla->name == "Hyper PLA");
    CHECK(pla->type == "PLA");
    CHECK(pla->nozzle_min == 190);
    CHECK(pla->nozzle_max == 240);
    CHECK(catalog.resolve_code("cfs", "99999") == nullptr);
    CHECK(catalog.resolve_code("cfs", "00003") != nullptr); // K1 Generic (#968)

    struct Code {
        const char* raw;
        const char* code;
    };
    for (const Code& row : {Code{"101001", "01001"}, Code{"000001", "00001"},
                            Code{"000003", "00003"}, Code{"01001", "01001"}, Code{"-1", ""}}) {
        INFO(row.raw);
        CHECK(CfsMaterialDb::strip_code(row.raw) == row.code);
    }

    struct Color {
        const char* raw;
        uint32_t rgb;
    };
    for (const Color& row :
         {Color{"0C12E1F", 0xC12E1F}, Color{"0FFFFFF", 0xFFFFFF}, Color{"0000000", 0x000000},
          Color{"-1", 0x808080}, Color{"None", 0x808080}}) {
        INFO(row.raw);
        CHECK(CfsMaterialDb::parse_color(row.raw) == row.rgb);
    }

    struct Name {
        int slot;
        const char* tnn;
    };
    for (const Name& row : {Name{0, "T1A"}, Name{1, "T1B"}, Name{3, "T1D"}, Name{4, "T2A"},
                            Name{7, "T2D"}, Name{15, "T4D"}}) {
        INFO(row.tnn);
        CHECK(CfsMaterialDb::slot_to_tnn(row.slot) == row.tnn);
        CHECK(CfsMaterialDb::tnn_to_slot(row.tnn) == row.slot);
    }
    CHECK(CfsMaterialDb::tnn_to_slot("invalid") == -1);
    CHECK(CfsMaterialDb::tnn_to_slot("T5A") == -1);
}

TEST_CASE("CFS error codes carry their level and locator", "[ams][cfs]") {
    struct Alert {
        const char* code;
        int unit, slot;
        std::optional<AmsAlertLevel> level;
    };
    for (const Alert& row :
         {Alert{"key845", 0, -1, AmsAlertLevel::SYSTEM}, Alert{"key843", 0, 2, AmsAlertLevel::SLOT},
          Alert{"key853", 1, -1, AmsAlertLevel::UNIT}, Alert{"key999", 0, -1, std::nullopt}}) {
        INFO(row.code);
        const auto alert = CfsErrorDecoder::decode(row.code, row.unit, row.slot);
        REQUIRE(alert.has_value() == row.level.has_value());
        if (alert) {
            CHECK(alert->level == *row.level);
            CHECK_FALSE(alert->message.empty());
            CHECK_FALSE(alert->hint.empty());
            CHECK(alert->error_code == std::string("CFS-") + (row.code + 3));
            if (*row.level == AmsAlertLevel::SLOT) {
                CHECK(alert->slot_index == row.slot);
            }
            if (*row.level == AmsAlertLevel::UNIT) {
                CHECK(alert->unit_index == row.unit);
            }
        }
    }

    struct Message {
        const char* code;
        const char* values; // the firmware's locator values, as JSON
        const char* firmware_msg;
        const char* has;   // nullptr = unknown code
        const char* lacks; // nullptr = nothing to rule out
    };
    // Some codes prefer the firmware's own words; the rest keep the table text.
    for (const Message& row : {
             Message{"key849", R"([1,"B"])", "", "unit 1 slot B", nullptr},
             Message{"key851", R"([2,"C"])", "", "unit 2 slot C", nullptr},
             Message{"key840", "[3]", "", "on unit 3", nullptr},
             Message{"key838", R"([1,"A"])", "", "CFS hub", nullptr},
             Message{"key298", "[]", "", "", "unit"},
             Message{"key849", "[1,2]", "", "", "unit"},
             Message{"key999", R"([1,"A"])", "", nullptr, nullptr},
             Message{"key843", R"([1,"B"])", "read rfid failed, box is busy", "box is busy",
                     "Can't read filament RFID tag"},
             Message{"key843", R"([1,"B"])", "", "Can't read filament RFID tag", nullptr},
             Message{"key849", R"([1,"B"])", "retrude error", "Retract failed", nullptr},
         }) {
        INFO(row.code << " " << row.values << " " << row.firmware_msg);
        const auto out = CfsErrorDecoder::lookup_message_with_values(
            row.code, nlohmann::json::parse(row.values, nullptr, false), row.firmware_msg);
        REQUIRE(out.has_value() == (row.has != nullptr));
        if (out) {
            CHECK(out->first.find(row.has) != std::string::npos);
            if (row.lacks) {
                CHECK(out->first.find(row.lacks) == std::string::npos);
            }
        }
    }
}

TEST_CASE("CFS tag reading carries the Spoolman spool its record names", "[ams][cfs][tag_link]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_multi_unit_box(1);
    box["T1"]["vender"] = json::array({"AB1240276A21010010FFFFFF0165000042000000",
                                       "BB5250276A21010010FFFFFF0165000001000000", "none", "none"});
    box["T1"]["material_type"] = json::array({"101001", "101001", "-1", "-1"});
    box["T1"]["color_value"] = json::array({"0FFFFFF", "0FFFFFF", "-1", "-1"});
    backend.fire_status(make_cfs_notification(box));

    CHECK(backend.tags_name_spoolman_spools());
    const auto tagged = backend.tag_reading(0);
    REQUIRE(tagged);
    CHECK(tagged->spoolman_id == 42);
    const auto stock = backend.tag_reading(1);
    REQUIRE(stock);
    CHECK_FALSE(stock->spoolman_id);

    SECTION("a record naming no spool takes the id away") {
        box["T1"]["vender"][0] = "BB5250276A21010010FFFFFF0165000001000000";
        backend.fire_status(make_cfs_notification(box));
        const auto after = backend.tag_reading(0);
        REQUIRE(after);
        CHECK_FALSE(after->spoolman_id);
    }
}

// Klipper sends deltas, so one frame's presence gates read the frame while the
// values they guard can come from every frame before it.
TEST_CASE("CFS reads a stock delta against the frames before it", "[ams][cfs]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    json box = make_multi_unit_box(1);
    box["filament_useup"] = 1;
    box["T1"]["vender"] =
        json::array({"AB1240276A21010010FFFFFF0165000042000000", "none", "none", "none"});
    auto poll = [&backend](const json& frame) {
        backend.fire_status(make_cfs_notification(frame));
        helix::ui::UpdateQueue::instance().drain();
    };
    poll(box);
    REQUIRE(backend.get_system_info().filament_runout);
    REQUIRE(backend.get_system_info().endless_spool_enabled);
    backend.captured.clear();

    SECTION("a unit delta that omits a field keeps what it said") {
        poll(json{{"T1", {{"remain_len", json::array({"40", "-1", "-1", "-1"})}}}});
        const auto tagged = backend.tag_reading(0);
        REQUIRE(tagged);
        CHECK(tagged->spoolman_id == 42);
        CHECK(backend.get_system_info().filament_runout);
        CHECK(backend.get_system_info().endless_spool_enabled);
        CHECK(backend.captured.empty());
    }

    SECTION("a delta that states a field replaces it") {
        poll(json{{"filament_useup", 0}, {"auto_refill", 0}, {"filament", 0}});
        CHECK_FALSE(backend.get_system_info().filament_runout);
        CHECK_FALSE(backend.get_system_info().endless_spool_enabled);
    }

    SECTION("a vender delta alone is an insert edge") {
        poll(json{{"filament_useup", 0}, {"filament", 0}}); // a latched runout defers the probe
        poll(json{{"T1",
                   {{"vender", json::array({"AB1240276A21010010FFFFFF0165000042000000", "unknown",
                                            "none", "none"})}}}});
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=2");
    }
}

TEST_CASE("CFS boxes converge on one toolhead, in address order",
          "[ams][cfs][tool_layout][ams_draw]") {
    auto [boxes, gap] = GENERATE(std::pair{1, 0}, std::pair{2, 0}, std::pair{4, 0}, std::pair{2, 1},
                                 std::pair{4, 2}, std::pair{4, 3});
    INFO(boxes << " boxes, absent address " << gap);
    json box = make_multi_unit_box(boxes);
    if (gap > 0) {
        box["T" + std::to_string(gap)]["state"] = "None";
    }
    const auto info = AmsBackendCfs::parse_box_status(box);
    const auto layout = ams_draw::compute_system_tool_layout(info, nullptr);

    CHECK(layout.total_physical_tools == 1);
    REQUIRE(layout.units.size() == info.units.size());
    int routed = 0;
    for (size_t u = 0; u < info.units.size(); ++u) {
        INFO("unit " << u);
        CHECK(layout.units[u].tool_count == (info.units[u].absent ? 0 : 1));
        if (!info.units[u].absent) {
            CHECK(layout.units[u].first_physical_tool == 0);
            ++routed;
        }
    }
    CHECK(routed == boxes - (gap > 0 ? 1 : 0));
    int previous_address = 0;
    for (int i : layout.display_order) {
        const auto& unit = info.units[static_cast<size_t>(i)];
        CHECK(unit.unit_index + 1 > previous_address);
        previous_address = unit.unit_index + 1;
        CHECK(unit.absent == (unit.unit_index + 1 == gap));
    }
    CHECK(layout.display_order.size() == info.units.size());
    for (const auto& unit : info.units) {
        for (const auto& slot : unit.slots) {
            if (slot.mapped_tool >= 0) {
                CHECK(layout.virtual_to_physical.at(slot.mapped_tool) == 0);
            }
        }
    }
}
