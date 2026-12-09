// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tip_forming_runner.cpp
 * @brief TipFormRunner against a filament system that records what it is asked:
 *        the order of a pass, the print guard, leaving mid-pass and saving (#2187).
 *
 * Run with: ./build/bin/helix-tests "[tip_forming_runner]"
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/process_async_timers.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_tip_forming.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tip_forming_runner.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using helix::ITipForming;
using helix::tip::TipFormRefusal;
using helix::tip::TipFormStage;
using helix::tip::TipShape;
using helix::ui::TipFormRunner;

namespace {

/// A four-lane filament system whose tip forming records each request and holds
/// each lane operation's answer for the test to give.
class RecordingTipBackend : public helix::AmsBackendMock, public ITipForming {
  public:
    RecordingTipBackend() : AmsBackendMock(4) {}

    void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<ITipForming>()) {
            return static_cast<ITipForming*>(this);
        }
        return AmsBackendMock::capability(tag);
    }

    helix::AmsSystemInfo get_system_info() const override {
        helix::AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.current_slot = loaded;
        info.filament_loaded = loaded >= 0;
        info.action = action;
        return info;
    }
    bool is_filament_loaded() const override {
        return loaded >= 0;
    }

    std::string tip_forming_unavailable_reason() const override {
        return {};
    }
    bool tip_forming_cutter_on() const override {
        return false;
    }
    bool tip_forming_enabled() const override {
        return enabled;
    }
    helix::tip::TipFormValues tip_forming_values() const override {
        return values;
    }
    bool tip_forming_enabled_in_config() const override {
        return false;
    }
    void refresh_tip_forming(std::function<void()> done) override {
        log.push_back("refresh");
        done();
    }
    std::string tip_forming_system_name() const override {
        return "AFC";
    }
    std::string tip_forming_config_file() const override {
        return "AFC.cfg";
    }
    void apply_tip_forming(const helix::tip::TipFormValues& v, Done done) override {
        const bool loaded_values = v.cooling_moves == helix::tip::TipFormValues{}.cooling_moves;
        log.push_back(loaded_values ? "apply loaded" : "apply trial");
        done(!(refuse_trial && !loaded_values), "Unknown command");
    }
    void set_tip_forming_enabled(bool on, Done done) override {
        enabled = on;
        log.push_back(on ? "form_tip on" : "form_tip off");
        done(true, {});
    }
    void run_tip_forming_step(Step step, int slot, Done done) override {
        static const char* kNames[] = {"load", "unload", "eject"};
        log.push_back(std::string(kNames[static_cast<int>(step)]) + " " + std::to_string(slot));
        pending = std::move(done);
        pending_step = step;
        pending_slot = slot;
    }
    void save_tip_forming(const helix::tip::TipFormValues&, bool turn_on, Done done) override {
        log.push_back(turn_on ? "save with form_tip" : "save");
        if (hold_save) {
            held_save = std::move(done);
            return;
        }
        done(true, {});
    }

    /// The firmware finishes the held operation, the lane moving as it would.
    void finish(bool ok = true) {
        REQUIRE(pending);
        if (ok) {
            if (pending_step == Step::Load) {
                loaded = pending_slot;
            } else if (pending_step == Step::Unload) {
                loaded = -1;
            } else {
                // AFC's LANE_UNLOAD leaves the lane empty until the strand goes back in.
                force_slot_status(pending_slot, helix::SlotStatus::EMPTY);
            }
        }
        Done d = std::move(pending);
        pending = nullptr;
        d(ok, ok ? "" : "Hub not clear");
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    int loaded = -1;
    bool enabled = false;
    bool refuse_trial = false; ///< the firmware refuses SET_TIP_FORMING with trial values
    bool hold_save = false;    ///< keep the save's answer for the test to give
    Done held_save;
    helix::tip::TipFormValues values; ///< what the firmware runs, as read
    helix::AmsAction action = helix::AmsAction::IDLE;
    std::vector<std::string> log;
    Done pending;
    Step pending_step = Step::Load;
    int pending_slot = -1;
};

class TipRunnerFixture : public LVGLTestFixture {
  public:
    TipRunnerFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.temperature_state().init_extruders({"extruder"});
        state.set_klippy_state_sync(helix::KlippyState::READY);
        state.set_printer_connection_state(2, "Connected");
        helix::ui::UpdateQueue::instance().drain_until_empty();
        runner = std::make_unique<TipFormRunner>(state);
        runner->set_backend_for_test(&backend);
        runner->prepare_setup();
    }
    ~TipRunnerFixture() override {
        runner.reset();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void printing() {
        state.update_from_status({{"print_stats", {{"state", "printing"}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Setup -> Confirm -> the pass's first operation.
    void run_to_first_step() {
        REQUIRE(runner->start() == TipFormRefusal::Ok);
        REQUIRE(runner->flow()->stage() == TipFormStage::Confirm);
        runner->confirm();
    }

    MoonrakerClientMock client;
    helix::PrinterState state;
    RecordingTipBackend backend;
    std::unique_ptr<TipFormRunner> runner;
};

} // namespace

TEST_CASE_METHOD(TipRunnerFixture, "a pass tries the values, then loads, forms and ejects",
                 "[tip_forming_runner]") {
    run_to_first_step();
    backend.finish(); // loaded
    backend.finish(); // tip formed and unloaded
    backend.finish(); // ejected
    CHECK(runner->flow()->stage() == TipFormStage::Judge);
    CHECK(backend.log ==
          std::vector<std::string>{"apply trial", "form_tip on", "load 0", "unload 0", "eject 0"});
}

TEST_CASE_METHOD(TipRunnerFixture, "nothing starts while a print holds the printer",
                 "[tip_forming_runner]") {
    printing();
    CHECK(runner->start() == TipFormRefusal::JobHoldsMachine);
    CHECK(backend.log.empty());
}

TEST_CASE_METHOD(TipRunnerFixture, "a print starting at the confirm sends nothing",
                 "[tip_forming_runner]") {
    REQUIRE(runner->start() == TipFormRefusal::Ok);
    printing();
    runner->confirm();
    CHECK(backend.log.empty());
    CHECK(runner->flow()->stage() == TipFormStage::Failed);
}

TEST_CASE_METHOD(TipRunnerFixture, "a confirm while the filament system is busy sends nothing",
                 "[tip_forming_runner]") {
    REQUIRE(runner->start() == TipFormRefusal::Ok);
    backend.action = helix::AmsAction::LOADING;
    runner->confirm();
    CHECK(backend.log.empty());
    CHECK(runner->flow()->stage() == TipFormStage::Setup);
}

TEST_CASE_METHOD(TipRunnerFixture, "a print starting mid-pass puts the values back, moving no more",
                 "[tip_forming_runner]") {
    run_to_first_step();
    printing();
    CHECK(runner->flow()->stage() == TipFormStage::Failed);
    backend.finish(); // the firmware still finishes the load it had
    CHECK(runner->flow()->stage() == TipFormStage::Failed);
    CHECK(backend.log == std::vector<std::string>{"apply trial", "form_tip on", "load 0",
                                                  "apply loaded", "form_tip off"});
}

TEST_CASE_METHOD(TipRunnerFixture, "a print starting between passes puts the values back",
                 "[tip_forming_runner]") {
    run_to_first_step();
    backend.finish();
    backend.finish();
    backend.finish();
    runner->judge(TipShape::Blob);
    printing();
    CHECK(runner->flow()->stage() == TipFormStage::Failed);
    CHECK(backend.log.back() == "form_tip off");
    CHECK(backend.log[backend.log.size() - 2] == "apply loaded");
}

TEST_CASE_METHOD(TipRunnerFixture, "refused trial values stop the pass and are put back",
                 "[tip_forming_runner]") {
    backend.refuse_trial = true;
    run_to_first_step();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(runner->flow()->stage() == TipFormStage::Failed);
    CHECK(runner->flow()->error() == "Unknown command");
    CHECK(backend.log.back() == "form_tip off");
    backend.finish(); // the load already sent finishes; it moves nothing more
    CHECK(backend.log.back() == "form_tip off");
}

TEST_CASE_METHOD(TipRunnerFixture, "closing while another lane unloads keeps the tune",
                 "[tip_forming_runner]") {
    backend.loaded = 2;
    runner->prepare_setup();
    runner->select_lane(1);
    run_to_first_step();
    REQUIRE(runner->flow()->stage() == TipFormStage::Clearing);
    CHECK(runner->running());
    runner->prepare_setup(); // the overlay opened again
    REQUIRE(runner->flow() != nullptr);
    CHECK(runner->flow()->stage() == TipFormStage::Clearing);
    backend.finish();
    CHECK(runner->flow()->stage() == TipFormStage::Loading);
}

TEST_CASE_METHOD(TipRunnerFixture, "a load the firmware answers before the lane arrives waits",
                 "[tip_forming_runner]") {
    run_to_first_step();
    ITipForming::Done d = std::move(backend.pending);
    backend.pending = nullptr;
    d(true, {});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(runner->flow()->stage() == TipFormStage::Loading);
    // The settle poll is periodic, which the test pump never runs: fire it by hand.
    const auto polls = helix::test::armed_timers_for(runner.get());
    REQUIRE(polls.size() == 1);
    lv_timer_resume(polls.front());
    helix::test::fire_timer_once(polls.front());
    CHECK(runner->flow()->stage() == TipFormStage::Loading); // not there yet
    backend.loaded = 0;
    lv_timer_resume(polls.front());
    helix::test::fire_timer_once(polls.front());
    CHECK(runner->flow()->stage() == TipFormStage::Forming);
    CHECK(backend.log.back() == "unload 0");
}

TEST_CASE_METHOD(TipRunnerFixture, "another lane in the toolhead is unloaded first",
                 "[tip_forming_runner]") {
    backend.loaded = 2;
    runner->prepare_setup(); // picks the loaded lane
    REQUIRE(runner->slot() == 2);
    runner->select_lane(1);
    const int chosen = runner->slot();
    REQUIRE(chosen != 2);
    run_to_first_step();
    CHECK(backend.log == std::vector<std::string>{"unload 2"});
    backend.finish();
    CHECK(backend.log.back() == "load " + std::to_string(chosen));
}

TEST_CASE_METHOD(TipRunnerFixture, "leaving mid-pass puts the values back when the move ends",
                 "[tip_forming_runner]") {
    run_to_first_step();
    backend.finish(); // now forming
    runner->leave();
    CHECK(backend.log.back() == "unload 0");
    backend.finish();
    CHECK(runner->flow()->ended());
    CHECK(backend.log == std::vector<std::string>{"apply trial", "form_tip on", "load 0",
                                                  "unload 0", "apply loaded", "form_tip off"});
}

TEST_CASE_METHOD(TipRunnerFixture, "saving after a clean tip asks the system to keep the values",
                 "[tip_forming_runner]") {
    run_to_first_step();
    backend.finish();
    backend.finish();
    backend.finish();
    runner->judge(TipShape::CleanTaper);
    runner->save(true);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(runner->flow()->stage() == TipFormStage::Saved);
    CHECK(backend.log.back() == "save with form_tip");
    runner->leave();
    CHECK(backend.log.back() == "save with form_tip"); // nothing put back
}

TEST_CASE_METHOD(TipRunnerFixture, "a second pass waits for the strand back in its lane",
                 "[tip_forming_runner]") {
    run_to_first_step();
    backend.finish();
    backend.finish();
    backend.finish(); // ejected: the lane reads empty
    runner->judge(TipShape::Blob);
    runner->try_again();
    const size_t sent = backend.log.size();
    runner->confirm();
    CHECK(runner->flow()->stage() == TipFormStage::Result);
    CHECK_FALSE(runner->flow()->error().empty());
    CHECK(backend.log.size() == sent);

    backend.force_slot_status(0, helix::SlotStatus::AVAILABLE); // the strand is back
    runner->try_again();
    runner->confirm();
    CHECK(runner->flow()->stage() == TipFormStage::Loading);
    CHECK(runner->flow()->pass() == 2);
}

TEST_CASE_METHOD(TipRunnerFixture, "a dropped link owes the restore to the reconnect, sent once",
                 "[tip_forming_runner]") {
    run_to_first_step();
    state.set_printer_connection_state(0, "Disconnected");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(runner->flow()->stage() == TipFormStage::Failed);
    CHECK(backend.log.back() == "load 0"); // nothing can reach the printer yet
    CHECK(runner->owes_restore());
    runner->leave(); // the owed restore outlives the tune
    CHECK(runner->owes_restore());

    state.set_printer_connection_state(2, "Connected");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(backend.log.back() == "load 0"); // not before the settle
    process_lvgl(TipFormRunner::kOwedSettleMs + 100);
    CHECK(backend.log == std::vector<std::string>{"apply trial", "form_tip on", "load 0", "refresh",
                                                  "apply loaded", "form_tip off"});
    CHECK_FALSE(runner->owes_restore());
    process_lvgl(TipFormRunner::kOwedSettleMs + 100);
    CHECK(backend.log.size() == 6);
}

TEST_CASE_METHOD(TipRunnerFixture, "start reads the firmware's values again",
                 "[tip_forming_runner]") {
    backend.values.final_cooling_speed = 60; // AFC.cfg edited and Klipper restarted
    REQUIRE(runner->start() == TipFormRefusal::Ok);
    CHECK(runner->flow()->setup().loaded.final_cooling_speed == Approx(60.0f));
}

TEST_CASE_METHOD(TipRunnerFixture, "a restart while Setup is open shows the new config",
                 "[tip_forming_runner]") {
    backend.values.final_cooling_speed = 60;
    state.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    state.set_klippy_state_sync(helix::KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(backend.log == std::vector<std::string>{"refresh"});
    CHECK(runner->suggested().final_cooling_speed == Approx(60.0f));
}

TEST_CASE_METHOD(TipRunnerFixture, "a pass run before an owed restore lands cancels it",
                 "[tip_forming_runner]") {
    run_to_first_step();
    state.set_printer_connection_state(0, "Disconnected");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(runner->owes_restore());
    state.set_printer_connection_state(2, "Connected");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    runner->retry(); // inside the settle
    runner->confirm();
    REQUIRE(runner->flow()->stage() == TipFormStage::Loading);
    const size_t sent = backend.log.size();
    process_lvgl(TipFormRunner::kOwedSettleMs + 100);
    CHECK_FALSE(runner->owes_restore());
    CHECK(backend.log.size() == sent);
    CHECK(backend.log.back() == "load 0");
}

TEST_CASE_METHOD(TipRunnerFixture, "a link dropped mid-save owes nothing that undoes the save",
                 "[tip_forming_runner]") {
    run_to_first_step();
    backend.finish();
    backend.finish();
    backend.finish();
    runner->judge(TipShape::CleanTaper);
    backend.hold_save = true;
    runner->save(false);
    REQUIRE(runner->flow()->stage() == TipFormStage::Saving);
    state.set_printer_connection_state(0, "Disconnected");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(runner->owes_restore());
    state.set_printer_connection_state(2, "Connected");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(backend.held_save);
    backend.held_save(true, {});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(runner->flow()->stage() == TipFormStage::Saved);
    const size_t sent = backend.log.size();
    process_lvgl(TipFormRunner::kOwedSettleMs + 100);
    CHECK(backend.log.size() == sent);
}

TEST_CASE_METHOD(TipRunnerFixture, "the lane line numbers the lane as the numbering setting does",
                 "[tip_forming_runner]") {
    runner->init_subjects();
    struct RestoreNumbering {
        ~RestoreNumbering() {
            helix::ui::set_lane_numbering_from_zero(false);
        }
    } restore;
    const auto lane_text = [] {
        return std::string(
            lv_subject_get_string(lv_xml_get_subject(nullptr, "tip_form_lane_text")));
    };
    REQUIRE(runner->slot() == 0);

    helix::ui::set_lane_numbering_from_zero(true);
    runner->prepare_setup();
    CHECK(lane_text().find('0') != std::string::npos);
    CHECK(lane_text().find('1') == std::string::npos);

    helix::ui::set_lane_numbering_from_zero(false);
    runner->prepare_setup();
    CHECK(lane_text().find('1') != std::string::npos);
    CHECK(lane_text().find('0') == std::string::npos);
}
