// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// BedDryingController: the clearance move, the persisted latch, the timer, the flip
// reminder, the end of the run and the cool-down (#1730).

#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "bed_drying_controller.h"
#include "chamber_heater_backend.h"
#include "config.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "temperature_controller.h"
#include "test_helpers/config_test_access.h"
#include "test_helpers/configfile_mock_client.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::bed_drying;

namespace {

constexpr long long kStart = 1'000'000;
constexpr long long kHours12 = 12 * 3600;

void drain() {
    ui::UpdateQueue::instance().drain_until_empty();
}

struct BedDryingFixture : public LVGLTestFixture {
    helix::testing::ShutdownFirst<ConfigfileMockClient> client;
    PrinterState state;
    MoonrakerAPI api;
    TemperatureController tc;
    long long now = kStart;
    std::unique_ptr<BedDryingController> ctrl;
    std::vector<std::string> infos;

    BedDryingFixture()
        : client(MoonrakerClientMock::PrinterType::VORON_24), api(client, state), tc(state, &api) {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        SettingsManager::instance().clear_bed_drying_record();
        SettingsManager::instance().set_bed_drying_custom({});
        client.config_sections = {{"idle_timeout", {{"timeout", "300"}}}};
        frame({{"toolhead",
                {{"axis_minimum", {-175, -175, 0, 0}},
                 {"axis_maximum", {175, 175, 240, 0}},
                 {"homed_axes", "xyz"}}},
               {"heater_bed", {{"target", 0.0}, {"temperature", 25.0}}}});
        ctrl = make_controller();
        ui::set_test_notification_info_hook([this](const std::string& m) { infos.push_back(m); });
        client.clear_gcode_script_history();
    }

    ~BedDryingFixture() override {
        ui::set_test_notification_info_hook(nullptr);
        ctrl.reset();
        state.print_state().set_spool_latch(false);
        SettingsManager::instance().clear_bed_drying_record();
        SettingsManager::instance().set_bed_drying_custom({});
        drain();
    }

    std::unique_ptr<BedDryingController> make_controller() {
        auto c = std::make_unique<BedDryingController>(state, &api, &tc, [this] { return now; });
        c->init_subjects();
        return c;
    }

    void frame(const nlohmann::json& status) {
        state.update_from_status(status);
        drain();
    }

    void bed(double target, double temp) {
        frame({{"heater_bed", {{"target", target}, {"temperature", temp}}}});
    }

    bool sent(const std::string& needle) const {
        const auto& h = client.gcode_script_history();
        return std::any_of(h.begin(), h.end(), [&](const std::string& l) {
            return l.find(needle) != std::string::npos;
        });
    }

    /// A plain chamber heater, no dryer, whose config caps it at 60 C.
    void discover_chamber_heater() {
        SettingsManager::instance().set_chamber_heater_assignment("auto");
        client.config_sections["heater_generic chamber"] = {{"max_temp", "60"}};
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json{"heater_generic chamber", "extruder", "heater_bed"});
        state.set_hardware(hw);
        REQUIRE(tc.resolved_name(HeaterType::Chamber) == "heater_generic chamber");
    }

    void chamber_target(double target) {
        frame({{"heater_generic chamber", {{"target", target}, {"temperature", 30.0}}}});
    }

    /// Prepare and place a run of @p m with the chamber option on.
    void start_with_chamber(const Material& m) {
        bool ready = false;
        ctrl->prepare(m, true, [&] { ready = true; }, nullptr);
        drain();
        REQUIRE(ready);
        REQUIRE(ctrl->confirm_placed());
        drain();
    }

    /// Prepare and place a PLA run.
    void start_pla() {
        bool ready = false;
        ctrl->prepare(kMaterials[0], false, [&] { ready = true; }, nullptr);
        drain();
        REQUIRE(ready);
        REQUIRE(ctrl->confirm_placed());
        drain();
    }
};

} // namespace

TEST_CASE_METHOD(BedDryingFixture, "prepare moves the plate to the far end of Z and parks",
                 "[bed_drying][1730]") {
    bool ready = false;
    ctrl->prepare(kMaterials[0], false, [&] { ready = true; }, nullptr);
    drain();

    CHECK(ready);
    CHECK_FALSE(sent("G28"));
    CHECK(sent("G1 Z220.0 F600"));
    CHECK(sent("G1 X0.0 Y165.0 F6000"));
    CHECK(sent("M400"));
    // Spools can land on the plate once the place prompt is up, so the latch is
    // set and saved before it opens; nothing heats yet.
    CHECK(state.print_state().spool_latch_active());
    CHECK(SettingsManager::instance().get_bed_drying_record().placing);
    CHECK(ctrl->state() == BedDryingController::State::Placing);
    CHECK_FALSE(sent("heater_bed"));
    // The motors stay held while the spools go on.
    CHECK(sent("SET_IDLE_TIMEOUT TIMEOUT=86400"));
}

TEST_CASE_METHOD(BedDryingFixture, "only 'no spools placed' clears the latch from placing",
                 "[bed_drying][1730]") {
    ctrl->prepare(kMaterials[0], false, nullptr, nullptr);
    drain();
    REQUIRE(state.print_state().spool_latch_active());
    ctrl->cancel_placement();
    drain();
    CHECK_FALSE(state.print_state().spool_latch_active());
    CHECK_FALSE(SettingsManager::instance().get_bed_drying_record().latched);
    CHECK(sent("SET_IDLE_TIMEOUT TIMEOUT=300"));
}

TEST_CASE("a restore after the planned end finishes the run once Klipper is ready",
          "[bed_drying][1730]") {
    for (KlippyState at_restore : {KlippyState::READY, KlippyState::STARTUP}) {
        CAPTURE(static_cast<int>(at_restore));
        BedDryingFixture f;
        f.start_pla();
        f.ctrl.reset();
        f.state.print_state().set_spool_latch(false);
        f.client.clear_gcode_script_history();
        f.state.set_klippy_state_sync(at_restore);

        f.now = kStart + kHours12 + 60; // power came back after the run should have ended
        f.ctrl = f.make_controller();
        f.ctrl->restore();
        drain();
        CHECK(f.state.print_state().spool_latch_active());
        if (at_restore == KlippyState::STARTUP) {
            CHECK_FALSE(f.sent("SET_IDLE_TIMEOUT"));
            CHECK(f.ctrl->state() == BedDryingController::State::Running);
            f.state.set_klippy_state_sync(KlippyState::READY);
            f.ctrl->tick(f.now);
            drain();
        }
        CHECK(f.ctrl->state() != BedDryingController::State::Running);
        CHECK(f.sent("SET_IDLE_TIMEOUT TIMEOUT=86400"));
    }
}

TEST_CASE_METHOD(BedDryingFixture, "prepare parks over the plate, not in overtravel past it",
                 "[bed_drying][1730]") {
    // Snapmaker U1: Y travels to 335 past a 270 mm plate into the tool docks,
    // and homing_origin shifts G-code space off machine space.
    frame({{"toolhead",
            {{"axis_minimum", {0, 0, -6, 0}},
             {"axis_maximum", {271, 335, 275, 0}},
             {"homed_axes", "xyz"}}},
           {"gcode_move", {{"homing_origin", {-0.088928, -0.016043, 0.06, 0}}}}});
    BuildVolume vol;
    vol.x_max = 271;
    vol.y_max = 335;
    vol.plate_x_min = 3;
    vol.plate_x_max = 267;
    vol.plate_y_min = 3;
    vol.plate_y_max = 267;
    helix::writable_hardware(api).set_build_volume(vol);

    ctrl->prepare(kMaterials[0], false, nullptr, nullptr);
    drain();

    CHECK(sent("G1 Z254.9 F600"));
    CHECK(sent("G1 X135.1 Y257.0 F6000"));
}

TEST_CASE_METHOD(BedDryingFixture, "prepare homes first when an axis is unhomed",
                 "[bed_drying][1730]") {
    frame({{"toolhead", {{"homed_axes", "xy"}}}});
    ctrl->prepare(kMaterials[0], false, nullptr, nullptr);
    drain();
    const auto& h = client.gcode_script_history();
    auto home = std::find_if(h.begin(), h.end(),
                             [](const std::string& l) { return l.rfind("G28", 0) == 0; });
    auto move = std::find_if(h.begin(), h.end(), [](const std::string& l) {
        return l.find("G1 Z220.0") != std::string::npos;
    });
    REQUIRE(home != h.end());
    REQUIRE(move != h.end());
    CHECK(home < move);
}

TEST_CASE_METHOD(BedDryingFixture, "confirming the spools persists the latch, then heats",
                 "[bed_drying][1730]") {
    start_pla();

    const RunRecord r = SettingsManager::instance().get_bed_drying_record();
    CHECK(r.latched);
    CHECK(r.start_s == kStart);
    CHECK(r.end_s == kStart + kHours12);
    CHECK(r.bed_c == 70);
    CHECK(r.idle_restore_s == 300);
    CHECK(state.print_state().spool_latch_active());
    CHECK(ctrl->state() == BedDryingController::State::Running);
    CHECK(sent("heater_bed"));
    // Held to the planned end plus the 10 minute dead-man margin.
    CHECK(sent("SET_IDLE_TIMEOUT TIMEOUT=43800"));
}

TEST_CASE_METHOD(BedDryingFixture, "the flip reminder fires once, at the midpoint",
                 "[bed_drying][1730]") {
    start_pla();
    bed(70, 70);
    ctrl->tick(kStart + kHours12 / 2 - 1);
    CHECK(infos.empty());
    ctrl->tick(kStart + kHours12 / 2);
    CHECK(infos.size() == 1);
    ctrl->tick(kStart + kHours12 / 2 + 60);
    CHECK(infos.size() == 1);
    CHECK(SettingsManager::instance().get_bed_drying_record().flip_notified);
}

TEST_CASE_METHOD(BedDryingFixture, "a running cycle publishes minutes left and progress",
                 "[bed_drying][1730][progress]") {
    CHECK(lv_subject_get_int(ctrl->get_remaining_min_subject()) == -1);
    CHECK(lv_subject_get_int(ctrl->get_progress_pct_subject()) == -1);

    start_pla();
    bed(70, 70);
    now = kStart + kHours12 / 4;
    ctrl->tick(now);
    CHECK(lv_subject_get_int(ctrl->get_remaining_min_subject()) == 9 * 60);
    CHECK(lv_subject_get_int(ctrl->get_progress_pct_subject()) == 25);

    // A partial minute left still reads as a minute.
    now = kStart + kHours12 - 30;
    ctrl->tick(now);
    CHECK(lv_subject_get_int(ctrl->get_remaining_min_subject()) == 1);

    now = kStart + kHours12;
    ctrl->tick(now);
    drain();
    CHECK(lv_subject_get_int(ctrl->get_remaining_min_subject()) == -1);
    CHECK(lv_subject_get_int(ctrl->get_progress_pct_subject()) == -1);
}

TEST_CASE_METHOD(BedDryingFixture, "the run ends at its planned end and the latch stays",
                 "[bed_drying][1730]") {
    start_pla();
    bed(70, 70);
    client.clear_gcode_script_history();

    ctrl->tick(kStart + kHours12);
    drain();

    CHECK(ctrl->state() == BedDryingController::State::Cooling);
    // Spools still on the plate: the motors stay held, the timeout is not restored.
    CHECK(sent("SET_IDLE_TIMEOUT TIMEOUT=86400"));
    CHECK_FALSE(sent("SET_IDLE_TIMEOUT TIMEOUT=300"));
    CHECK(sent("heater_bed"));
    CHECK(state.print_state().spool_latch_active());
    CHECK(SettingsManager::instance().get_bed_drying_record().ended);
}

TEST_CASE_METHOD(BedDryingFixture, "the remove prompt waits for the bed to cool below 40 C",
                 "[bed_drying][1730]") {
    int prompts = 0;
    ctrl->set_on_ready_to_remove([&] { ++prompts; });
    start_pla();
    ctrl->stop();

    bed(0, 60);
    ctrl->tick(kStart + 60);
    CHECK(prompts == 0);
    CHECK(ctrl->state() == BedDryingController::State::Cooling);

    bed(0, 35);
    ctrl->tick(kStart + 120);
    ctrl->tick(kStart + 121);
    CHECK(prompts == 1);
    CHECK(ctrl->state() == BedDryingController::State::ReadyToRemove);

    client.clear_gcode_script_history();
    ctrl->confirm_removed();
    drain();
    // The configured timeout comes back only once the spools are off.
    CHECK(sent("SET_IDLE_TIMEOUT TIMEOUT=300"));
    CHECK_FALSE(state.print_state().spool_latch_active());
    CHECK_FALSE(SettingsManager::instance().get_bed_drying_record().latched);
    CHECK(ctrl->state() == BedDryingController::State::Idle);
}

TEST_CASE_METHOD(BedDryingFixture, "Klipper dropping the bed target ends the run",
                 "[bed_drying][1730]") {
    start_pla();
    bed(70, 50);
    ctrl->tick(kStart + 60);
    CHECK(ctrl->state() == BedDryingController::State::Running);
    bed(0, 50);
    ctrl->tick(kStart + 61);
    CHECK(ctrl->state() == BedDryingController::State::Cooling);
    CHECK(state.print_state().spool_latch_active());
}

TEST_CASE_METHOD(BedDryingFixture, "nothing latches or heats when the drying state cannot be saved",
                 "[bed_drying][1730]") {
    bool& read_only = ConfigTestAccess::read_only_mode(*Config::get_instance());
    read_only = true;
    std::string error;
    bool ready = false;
    ctrl->prepare(
        kMaterials[0], false, [&] { ready = true; }, [&](const std::string& e) { error = e; });
    drain();
    read_only = false;

    CHECK_FALSE(ready);
    CHECK_FALSE(error.empty());
    CHECK_FALSE(state.print_state().spool_latch_active());
    CHECK_FALSE(ctrl->confirm_placed());
    CHECK_FALSE(sent("heater_bed"));
}

TEST_CASE_METHOD(BedDryingFixture, "an app restart brings the latch and the chosen run back",
                 "[bed_drying][1730]") {
    const size_t custom = kMaterials.size();
    ctrl->choose(custom);
    CHECK(lv_subject_get_int(ctrl->get_custom_shown_subject()) == 1);
    ctrl->pick_custom_temp(3);  // 45, 50, 55, 60
    ctrl->pick_custom_hours(4); // 1, 2, 3, 4, 6
    CHECK(lv_subject_get_int(ctrl->get_custom_temp_index_subject()) == 3);
    CHECK(lv_subject_get_int(ctrl->get_custom_hours_index_subject()) == 4);
    ctrl->choose(0);
    CHECK(lv_subject_get_int(ctrl->get_custom_shown_subject()) == 0);

    auto restart = [&] {
        ctrl.reset();
        state.print_state().set_spool_latch(false);
        ctrl = make_controller();
        ctrl->restore();
        CHECK(state.print_state().spool_latch_active());
    };
    // Chosen again, then the app restarts before the spools are confirmed.
    ctrl->prepare(ctrl->choice(custom), false, nullptr, nullptr);
    drain();
    REQUIRE(ctrl->state() == BedDryingController::State::Placing);
    restart();
    CHECK(ctrl->state() == BedDryingController::State::Placing);
    REQUIRE(ctrl->confirm_placed());
    drain();
    const RunRecord r = SettingsManager::instance().get_bed_drying_record();
    CHECK(r.bed_c == 60);
    CHECK(r.end_s == kStart + 6 * 3600);

    // And again mid-run.
    now = kStart + 3600;
    restart();
    CHECK(ctrl->state() == BedDryingController::State::Running);
    CHECK(lv_subject_get_int(state.print_state().get_machine_motion_blocked_subject()) == 1);
}

TEST_CASE_METHOD(BedDryingFixture,
                 "removal restores Klipper's default when the timeout was never read",
                 "[bed_drying][1730]") {
    client.fail_configfile = true;
    start_pla();
    REQUIRE(SettingsManager::instance().get_bed_drying_record().idle_restore_s == 0);
    ctrl->stop();
    client.clear_gcode_script_history();
    ctrl->confirm_removed();
    drain();
    CHECK(sent("SET_IDLE_TIMEOUT TIMEOUT=600"));
}

// The unload and the plate move before the spools go on
//
// Both take a minute or more with nothing else on screen, so the banner shows
// each step, and stopping from it must stop the flow for good.

namespace {

void publish_ams_action(AmsAction action) {
    lv_subject_set_int(AmsState::instance().get_ams_action_subject(), static_cast<int>(action));
    drain();
}

/// AmsState's action subject is what an unload wait watches.
struct AmsSubjects {
    AmsSubjects() {
        AmsState::instance().init_subjects(true);
    }
    ~AmsSubjects() {
        AmsState::instance().deinit_subjects();
    }
    AmsSubjects(const AmsSubjects&) = delete;
    AmsSubjects& operator=(const AmsSubjects&) = delete;
};

std::string banner_text(BedDryingController& c) {
    return lv_subject_get_string(c.get_text_subject());
}

} // namespace

TEST_CASE_METHOD(BedDryingFixture, "the banner shows the unload, then the plate move",
                 "[bed_drying][1730]") {
    AmsSubjects ams;
    publish_ams_action(AmsAction::IDLE);
    bool ready = false;
    ctrl->await_unload([&] { ctrl->prepare(kMaterials[0], false, [&] { ready = true; }, nullptr); },
                       nullptr);

    CHECK(ctrl->state() == BedDryingController::State::Unloading);
    CHECK(lv_subject_get_int(ctrl->get_state_subject()) ==
          static_cast<int>(BedDryingController::State::Unloading));
    CHECK_FALSE(banner_text(*ctrl).empty());

    publish_ams_action(AmsAction::UNLOADING);
    CHECK(ctrl->state() == BedDryingController::State::Unloading);
    publish_ams_action(AmsAction::IDLE);
    CHECK(ready);
    CHECK(ctrl->state() == BedDryingController::State::Placing);
}

TEST_CASE_METHOD(BedDryingFixture, "stopping during the plate move or the unload ends the flow",
                 "[bed_drying][1730]") {
    bool moved_on = false;
    ctrl->prepare(kMaterials[0], false, [&] { moved_on = true; }, nullptr);
    ctrl->cancel_preparation();
    drain();
    CHECK_FALSE(moved_on);
    CHECK(ctrl->state() == BedDryingController::State::Idle);
    CHECK_FALSE(state.print_state().spool_latch_active());
    CHECK_FALSE(SettingsManager::instance().get_bed_drying_record().latched);

    AmsSubjects ams;
    publish_ams_action(AmsAction::IDLE);
    ctrl->await_unload([&] { moved_on = true; }, nullptr);
    publish_ams_action(AmsAction::UNLOADING);
    ctrl->cancel_preparation();
    CHECK(ctrl->state() == BedDryingController::State::Idle);
    publish_ams_action(AmsAction::IDLE);
    CHECK_FALSE(moved_on);
    CHECK(ctrl->state() == BedDryingController::State::Idle);
}

TEST_CASE_METHOD(BedDryingFixture, "a second start while the plate moves is refused",
                 "[bed_drying][1730]") {
    ctrl->prepare(kMaterials[0], false, nullptr, nullptr);
    std::string error;
    ctrl->prepare(kMaterials[0], false, nullptr, [&](const std::string& m) { error = m; });

    CHECK_FALSE(error.empty());
    const auto& h = client.gcode_script_history();
    CHECK(std::count_if(h.begin(), h.end(), [](const std::string& l) {
              return l.find("G1 Z220.0") != std::string::npos;
          }) == 1);
}

TEST_CASE("a plain chamber heater holds the air temperature and is turned off while ours",
          "[bed_drying][chamber_heater]") {
    struct Row {
        const char* name;
        size_t material;
        bool wanted;
        double reported_target; // what the heater reads once running
        bool restart;           // the app restarts mid-run and the run ends on time
        int recorded_c;         // 0: the chamber is never driven
        const char* start_gcode;
        bool turned_off;
    };
    const Row rows[] = {
        {"PLA, Stop", 0, true, 50, false, 50, "HEATER=chamber TARGET=50", true},
        // ABS asks for 80 C; the config caps the heater at 60.
        {"ABS capped, changed by hand", 4, true, 45, false, 60, "HEATER=chamber TARGET=60", false},
        {"restart mid-run", 0, true, 50, true, 50, "HEATER=chamber TARGET=50", true},
        {"option off", 0, false, 0, false, 0, nullptr, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        BedDryingFixture f;
        f.discover_chamber_heater();
        if (row.wanted) {
            f.start_with_chamber(kMaterials[row.material]);
        } else {
            f.start_pla();
        }
        CHECK(f.sent("heater_bed"));
        if (row.start_gcode) {
            CHECK(f.sent(std::string("SET_HEATER_TEMPERATURE ") + row.start_gcode));
        } else {
            CHECK_FALSE(f.sent("HEATER=chamber"));
        }
        CHECK_FALSE(f.sent("HEATER=chamber TARGET=80"));
        CHECK(SettingsManager::instance().get_bed_drying_record().chamber_c == row.recorded_c);

        if (row.restart) {
            f.ctrl.reset();
            f.state.print_state().set_spool_latch(false);
            f.ctrl = f.make_controller();
            f.ctrl->restore();
        }
        f.bed(70, 70);
        f.chamber_target(row.reported_target);
        f.client.clear_gcode_script_history();
        if (row.restart) {
            f.ctrl->tick(kStart + kHours12);
        } else {
            f.ctrl->stop();
        }
        drain();

        CHECK(f.ctrl->state() == BedDryingController::State::Cooling);
        // Sent while the spool latch is still set, so the latch lets it through.
        CHECK(f.state.print_state().spool_latch_active());
        CHECK(f.sent("HEATER=chamber TARGET=0") == row.turned_off);
    }
}

TEST_CASE_METHOD(BedDryingFixture, "a chamber dryer wins over the plain heater",
                 "[bed_drying][chamber_heater]") {
    discover_chamber_heater();
    tc.set_chamber_dryer(chamber::backend_by_id("panda_breath"), true);
    start_with_chamber(kMaterials[0]);
    CHECK(sent("PANDA_BREATH_DRY_START TEMP=50"));
    CHECK_FALSE(sent("HEATER=chamber"));
    CHECK(SettingsManager::instance().get_bed_drying_record().chamber_c == 0);
    tc.set_chamber_dryer(nullptr);
}

TEST_CASE_METHOD(BedDryingFixture, "a temperature_fan chamber is not driven as a heater",
                 "[bed_drying][chamber_heater]") {
    SettingsManager::instance().set_chamber_heater_assignment("auto");
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json{"temperature_fan chamber", "extruder", "heater_bed"});
    state.set_hardware(hw);
    REQUIRE(tc.resolved_name(HeaterType::Chamber) == "temperature_fan chamber");

    CHECK(ctrl->chamber_assist_available() == ChamberAssist::None);
    start_with_chamber(kMaterials[0]);
    CHECK_FALSE(sent("TEMPERATURE_FAN=chamber"));
    CHECK(SettingsManager::instance().get_bed_drying_record().chamber_c == 0);
}

TEST_CASE_METHOD(BedDryingFixture, "Stop while placing sends no chamber off",
                 "[bed_drying][chamber_heater]") {
    discover_chamber_heater();
    bool ready = false;
    ctrl->prepare(kMaterials[0], true, [&] { ready = true; }, nullptr);
    drain();
    REQUIRE(ready);
    REQUIRE(ctrl->state() == BedDryingController::State::Placing);
    client.clear_gcode_script_history();

    ctrl->stop();
    drain();

    CHECK_FALSE(sent("HEATER=chamber"));
}

TEST_CASE_METHOD(BedDryingFixture,
                 "a print taking the machine while spools are latched raises one alarm",
                 "[bed_drying][print_alarm]") {
    int alarms = 0;
    ctrl->set_on_print_while_latched([&] { ++alarms; });
    start_pla();
    REQUIRE(alarms == 0);

    // Started from another client: the latch cannot refuse it.
    frame({{"print_stats", {{"state", "printing"}, {"filename", "part.gcode"}}}});
    CHECK(alarms == 1);

    // Once per print, not once per status frame.
    frame({{"print_stats", {{"state", "printing"}, {"filename", "part.gcode"}}}});
    CHECK(alarms == 1);

    frame({{"print_stats", {{"state", "cancelled"}, {"filename", "part.gcode"}}}});
    frame({{"print_stats", {{"state", "printing"}, {"filename", "part.gcode"}}}});
    CHECK(alarms == 2);
}

TEST_CASE_METHOD(BedDryingFixture,
                 "a restart into a running print with spools latched raises the alarm",
                 "[bed_drying][print_alarm]") {
    start_pla();
    ctrl.reset();
    state.print_state().set_spool_latch(false);
    frame({{"print_stats", {{"state", "printing"}, {"filename", "part.gcode"}}}});

    int alarms = 0;
    ctrl = make_controller();
    ctrl->set_on_print_while_latched([&] { ++alarms; });
    ctrl->restore();
    drain();
    CHECK(alarms == 1);
}
