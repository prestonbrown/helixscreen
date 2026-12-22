// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_optimistic_action.cpp
 * @brief A UI-started load or unload must not read as Idle before the backend
 *        has said anything about it (prestonbrown/helixscreen#1057).
 *
 * The production sidebar marks the operation busy (HEATING) the moment the
 * user taps, then waits for a UI preheat or for the backend's first frame.
 * Every sync in that window copies the backend's action, and the sidebar's own
 * stall watchdog syncs every 1.5s while the action is busy. A backend that
 * publishes nothing at dispatch still reports IDLE there.
 *
 * Each case builds the real sidebar over a real backend, drives the backend's
 * own status parser, and lets the real watchdog timer fire.
 */

#include "ui_ams_sidebar.h"
#include "ui_obj_flags.h"

#include "../test_fixtures.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/widget_in_tree.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_snapmaker.h"
#include "ams_error_bridge.h"
#include "ams_state.h"
#include "ams_step_operation.h"
#include "ams_types.h"
#include "core/timer_guard.h"
#include "core/update_queue.h"
#include "fault_surface_correlation.h"
#include "filament_op_heater.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "post_op_cooldown_manager.h"
#include "printer_temperature_state.h"
#include "recovery_modal_presenter.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/ams_sidebar_xml.h"
#include "test_helpers/ams_state_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/gcode_recording_api.h"
#include "test_helpers/happy_hare_test_access.h"
#include "test_helpers/scoped_shared_resource.h"
#include "test_helpers/snapmaker_test_access.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsError;
using helix::AmsErrorHelper;
using helix::AmsState;
using helix::SlotStatus;

namespace helix {

/// Happy Hare with four available gates and running, sending through @p api.
/// HH sets no action of its own at dispatch: mmu.action is the only thing that
/// moves it.
class HhOptimisticBackend : public AmsBackendHappyHare {
  public:
    explicit HhOptimisticBackend(IMoonrakerAPI* api) : AmsBackendHappyHare(api, nullptr) {
        std::vector<std::string> names{"0", "1", "2", "3"};
        HappyHareTestAccess::slots(*this).initialize("MMU", names);
        AmsUnit unit;
        unit.name = "Happy Hare MMU";
        unit.slot_count = 4;
        for (int i = 0; i < 4; ++i) {
            if (auto* entry = HappyHareTestAccess::slots(*this).get_mut(i)) {
                entry->info.status = SlotStatus::AVAILABLE;
            }
            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = SlotStatus::AVAILABLE;
            unit.slots.push_back(slot);
        }
        system_info_.units.push_back(unit);
        system_info_.total_slots = 4;
        // Happy Hare always publishes ttg_map; a gate the selector is not on
        // loads through the tool mapped to it.
        system_info_.tool_to_slot_map = {0, 1, 2, 3};
        running_ = true;
    }

    bool toolhead_homed() const override {
        return homed;
    }

    void seat(int slot) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.filament_loaded = true;
        system_info_.current_slot = slot;
    }

    void stop_for_test() {
        running_ = false;
    }

    /// A printer.mmu delta through the real notification handler.
    void feed_mmu(const nlohmann::json& mmu) {
        nlohmann::json params;
        params["mmu"] = mmu;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    bool homed = true;
};

/// AFC with four lanes, running, gcode captured.
class AfcOptimisticBackend : public AmsBackendAfc {
  public:
    AfcOptimisticBackend() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> lanes{"lane1", "lane2", "lane3", "lane4"};
        AfcTestAccess::initialize_slots(*this, lanes);
        for (int i = 0; i < 4; ++i) {
            if (auto* entry = AfcTestAccess::slots(*this).get_mut(i)) {
                entry->info.status = SlotStatus::AVAILABLE;
            }
        }
        running_ = true;
    }

    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    bool toolhead_homed() const override {
        return true;
    }

    void seat(int slot) {
        std::lock_guard<std::mutex> lock(mutex_);
        AfcTestAccess::system_info(*this).filament_loaded = true;
        AfcTestAccess::system_info(*this).current_slot = slot;
    }

    void feed_afc(const nlohmann::json& afc) {
        nlohmann::json params;
        params["AFC"] = afc;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    std::vector<std::string> sent;
};

/// Snapmaker U1, running, sending through @p api. The firmware publishes
/// nothing for an AUTO_FEEDING it has accepted until its channel_state moves,
/// and the AUTO_FEEDING answer arrives only when the feed is over.
class U1OptimisticBackend : public test::StartedBackend<AmsBackendSnapmaker> {
  public:
    explicit U1OptimisticBackend(IMoonrakerAPI* api)
        : test::StartedBackend<AmsBackendSnapmaker>(api) {}

    /// One head's filament_feed channel and motion sensor through the real
    /// status parser: a fitted module in automatic mode with its sensor armed,
    /// unless @p auto_mode says otherwise.
    void feed(int extruder, const std::string& channel_state, bool auto_mode = true) {
        const char* feed_key = (extruder <= 1) ? "filament_feed left" : "filament_feed right";
        nlohmann::json status = {
            {feed_key,
             {{"extruder" + std::to_string(extruder),
               {{"filament_detected", true},
                {"channel_state", channel_state},
                {"channel_error", "ok"},
                {"module_exist", true},
                {"disable_auto", !auto_mode}}}}},
            {"filament_motion_sensor e" + std::to_string(extruder) + "_filament",
             {{"enabled", true}}}};
        fire_status(status);
    }

    /// Head @p extruder loaded to its nozzle and active.
    void seat(int extruder) {
        feed(extruder, "load_finish");
        SnapmakerTestAccess::set_current_slot(*this, extruder);
        SnapmakerTestAccess::set_current_tool(*this, extruder);
    }
};

namespace printer {

/// CFS, running, with the action script captured instead of sent.
class CfsOptimisticBackend : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    bool toolhead_homed() const override {
        return true;
    }

    std::vector<std::string> dispatched;

  private:
    AmsError dispatch_action_script(std::string gcode) override {
        dispatched.push_back(std::move(gcode));
        return AmsErrorHelper::success();
    }
};

} // namespace printer
} // namespace helix

namespace {

/// The production sidebar over a chosen backend, built the way ams_panel.xml
/// builds it.
struct OptimisticSidebarFixture : public XMLTestFixture {
    template <typename BackendT, typename... Args> BackendT& build(Args&&... args) {
        auto owned = std::make_unique<BackendT>(std::forward<Args>(args)...);
        BackendT& backend = *owned;
        AmsState::instance().set_backend(std::move(owned));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();

        helix::test::register_ams_sidebar_xml();
        panel_ = lv_obj_create(test_screen());
        const char* attrs[] = {"name", "ams_operation_sidebar", nullptr};
        REQUIRE(lv_xml_create(panel_, "ams_sidebar", attrs) != nullptr);
        sidebar_ = std::make_unique<helix::ui::AmsOperationSidebar>(state());
        REQUIRE(sidebar_->setup(panel_));
        sidebar_->init_observers(); // as the AMS panels do after setup()
        return backend;
    }

    ~OptimisticSidebarFixture() override {
        sidebar_.reset();
        if (panel_ && helix::test::widget_in_tree(panel_)) {
            lv_obj_delete(panel_);
        }
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().set_backend(nullptr);
    }

    [[nodiscard]] static AmsAction shown_action() {
        return static_cast<AmsAction>(
            lv_subject_get_int(AmsState::instance().get_ams_action_subject()));
    }

    /// One tick of the sidebar's 1.5s stall watchdog, after the queue drains.
    /// The test pump runs only one-shot timers, so the periodic watchdog is
    /// found by its owner and fired directly.
    void let_watchdog_run() {
        // A deferred callback can queue another, so drain until quiet.
        helix::ui::UpdateQueue::instance().drain_until_empty();
        const auto armed = helix::test::armed_timers_for(sidebar_.get());
        REQUIRE(armed.size() == 1);
        armed[0]->timer_cb(armed[0]);
    }

    [[nodiscard]] helix::HhOptimisticBackend& build_hh() {
        return build<helix::HhOptimisticBackend>(&api_);
    }

    [[nodiscard]] helix::U1OptimisticBackend& build_u1() {
        return build<helix::U1OptimisticBackend>(&api_);
    }

    [[nodiscard]] bool steps_shown() const {
        lv_obj_t* container = lv_obj_find_by_name(panel_, "progress_stepper_container");
        REQUIRE(container != nullptr);
        return !lv_obj_is_hidden(container);
    }

    /// The step bar widget the sidebar has built, or null.
    [[nodiscard]] lv_obj_t* stepper() const {
        lv_obj_t* container = lv_obj_find_by_name(panel_, "progress_stepper_container");
        REQUIRE(container != nullptr);
        return lv_obj_get_child_count(container) > 0 ? lv_obj_get_child(container, 0) : nullptr;
    }

    [[nodiscard]] static helix::StepOperationType shown_steps() {
        return AmsState::instance().get_active_step_operation();
    }

    [[nodiscard]] static bool held() {
        return AmsState::instance().optimistic_action_held();
    }

    void set_nozzle(int temp_c, int target_c) {
        lv_subject_set_int(state().temperature_state().get_active_extruder_target_subject(),
                           target_c * 10);
        lv_subject_set_int(state().temperature_state().get_active_extruder_temp_subject(),
                           temp_c * 10);
        // The sidebar's temperature observers run deferred, one frame at a time.
        helix::ui::UpdateQueue::instance().drain();
    }

    /// A nozzle already at temperature, so an op dispatches with no preheat.
    void hot_nozzle() {
        set_nozzle(250, 250);
    }

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    helix::test::GcodeRecordingApi api_{client_, state()};
    helix_test::ScopedSharedResource<helix::ui::FilamentOpHeater> heater_{
        std::make_shared<helix::ui::FilamentOpHeater>(state())};
    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;
    lv_obj_t* panel_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare load: the UI preheat window does not read as Idle",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();

    // HH does not heat for a load, so the sidebar preheats first. The extruder
    // reads 0C here, so the load waits on the preheat and HH is not called.
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(shown_action() == AmsAction::HEATING);
    REQUIRE(api_.sent.empty());

    // HH has nothing to say while the nozzle heats: its stored action is the
    // Idle from before the tap. A gate_status delta still reaches the parser
    // and queues a sync, as does the watchdog.
    hh.feed_mmu({{"gate_status", {1, 1, 1, 1}}});
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::HEATING);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare unload: the gap before mmu.action moves does not read as Idle",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();
    api_.hold_acks = true; // Happy Hare answers MMU_UNLOAD only when it finishes
    hh.seat(1);
    AmsState::instance().sync_from_backend();

    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(api_.sent == std::vector<std::string>{"MMU_UNLOAD"});
    REQUIRE(shown_action() == AmsAction::HEATING);

    // MMU_UNLOAD is queued, HH has not started it yet.
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::HEATING);

    // HH's first real signal drives from here on, through its Idle and answer at the end.
    hh.feed_mmu({{"action", "Unloading"}});
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::UNLOADING);
    CHECK(AmsState::instance().is_filament_operation_active());

    hh.feed_mmu({{"action", "Idle"}});
    api_.ack_held();
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare load: the step list runs forward once through HH's Idle gaps",
                 "[ams][optimistic_action][happy_hare][2329]") {
    // Happy Hare's frames for a load from another gate: it selects, goes Idle,
    // loads, heats again inside its extruder load, purges, and answers at the end.
    auto& hh = build_hh();
    api_.hold_acks = true;
    hot_nozzle();
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(api_.sent == std::vector<std::string>{"T1"});

    lv_subject_t* shown = lv_xml_get_subject(nullptr, "ams_sidebar_stepper_shown");
    REQUIRE(shown != nullptr);
    lv_subject_t* step = AmsState::instance().get_toolchange_step_subject();
    int furthest = lv_subject_get_int(step);
    for (const char* frame : {"Selecting", "Idle", "Loading", "Loading Ext", "Heating",
                              "Loading Ext", "Purging", "Idle"}) {
        INFO(frame);
        hh.feed_mmu({{"action", frame}});
        let_watchdog_run();
        CHECK(shown_action() != AmsAction::IDLE);
        CHECK(lv_subject_get_int(shown) == 1);
        CHECK(lv_subject_get_int(step) >= furthest);
        furthest = std::max(furthest, lv_subject_get_int(step));
    }
    CHECK(furthest > 0);

    api_.ack_held();
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture, "AFC unload: AFC's own dispatch action holds the window",
                 "[ams][optimistic_action][afc]") {
    auto& afc = build<helix::AfcOptimisticBackend>();
    afc.seat(1);
    AmsState::instance().sync_from_backend();

    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(afc.sent == std::vector<std::string>{"TOOL_UNLOAD LANE=lane2"});

    // A delta in the window carries no current_state: AFC publishes a field only
    // when it changes, and its state has not moved yet.
    afc.feed_afc({{"current_toolchange", 0}});
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::UNLOADING);
}

TEST_CASE_METHOD(OptimisticSidebarFixture, "CFS unload: CFS's own dispatch action holds the window",
                 "[ams][optimistic_action][cfs]") {
    auto& cfs = build<helix::test::WiredBackend<helix::printer::CfsOptimisticBackend>>();
    REQUIRE(cfs.start().success());
    helix::CfsTestAccess::set_loaded_state(cfs, true, 1);
    AmsState::instance().sync_from_backend();

    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(cfs.dispatched.size() == 1);

    // The K2 streams extruder temperatures while it heats for the cut.
    cfs.fire_status(
        {{"params", nlohmann::json::array(
                        {{{"extruder", {{"temperature", 180.0}, {"target", 220.0}}}}, 0.0})}});
    let_watchdog_run();
    CHECK(shown_action() != AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: an expired hold lets the backend's Idle through",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();
    api_.hold_acks = true; // Happy Hare answers MMU_UNLOAD only when it finishes
    hh.seat(1);
    AmsState::instance().sync_from_backend();

    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(held());
    let_watchdog_run();
    REQUIRE(shown_action() == AmsAction::HEATING);

    // HH never reports the operation at all. The guardrail is what ends it.
    helix::AmsStateTestAccess::age_optimistic_action(AmsState::instance(), std::chrono::hours(1));
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::IDLE);
    CHECK_FALSE(held());
}

TEST_CASE_METHOD(OptimisticSidebarFixture, "Happy Hare: a refused unload does not hold the action",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();
    hh.seat(1);
    AmsState::instance().sync_from_backend();
    // A stopped backend refuses the op after the sidebar has marked it busy.
    hh.stop_for_test();

    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(api_.sent.empty());
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture, "Happy Hare: a refused load does not hold the action",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();
    hh.stop_for_test();
    // Hot already, so the load dispatches at once and the refusal reaches
    // fail_started_operation().
    set_nozzle(300, 300);

    sidebar_->handle_load_with_preheat(1);
    REQUIRE(api_.sent.empty());
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a gcode error from MMU_UNLOAD ends the held action",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();
    hh.seat(1);
    AmsState::instance().sync_from_backend();
    // Paused, disabled or bypass selected: HH answers with an error and never
    // moves mmu.action.
    api_.fail = {"MMU_UNLOAD"};

    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(api_.sent == std::vector<std::string>{"MMU_UNLOAD"});
    let_watchdog_run();
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture, "Happy Hare: a failed pre-op G28 ends the held action",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();
    hh.seat(1);
    hh.homed = false;
    AmsState::instance().sync_from_backend();
    api_.fail = {"G28"};

    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(api_.sent == std::vector<std::string>{"G28"});
    let_watchdog_run();
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a preheat whose nozzle target is taken away abandons the load",
                 "[ams][optimistic_action][happy_hare]") {
    build_hh();
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(held());

    // The target lands, then disappears: the user cleared it, or Klipper shut down.
    set_nozzle(100, 300);
    REQUIRE(held());
    set_nozzle(100, 0);
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);

    // A later heat-up for something else must not fire the abandoned load.
    set_nozzle(300, 300);
    CHECK(api_.sent.empty());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: tearing the sidebar down mid-preheat ends the held action",
                 "[ams][optimistic_action][happy_hare]") {
    build_hh();
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(held());
    REQUIRE(shown_action() == AmsAction::HEATING);

    sidebar_->cleanup();
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture, "Happy Hare: a backend swap ends the held action",
                 "[ams][optimistic_action][happy_hare]") {
    auto& hh = build_hh();
    hh.seat(1);
    AmsState::instance().sync_from_backend();
    hot_nozzle();
    sidebar_->handle_unload(1);
    REQUIRE(held());

    AmsState::instance().clear_backends();
    CHECK_FALSE(held());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a sidebar preheat cancels a cooldown left from the last op",
                 "[ams][optimistic_action][happy_hare]") {
    build_hh();
    // The previous load or unload armed a cooldown that would zero the nozzle
    // target mid-preheat.
    auto& cd = PostOpCooldownManager::instance();
    cd.init();
    cd.schedule();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(cd.has_pending_timer());

    sidebar_->handle_load_with_preheat(1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(cd.has_pending_timer());
    CHECK(held());
    cd.cancel();
    helix::ui::UpdateQueue::instance().drain();
}

// The sidebar on a cold nozzle: FilamentOpHeater runs the wait

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare cold load: the Heat step follows the heater, then the load runs",
                 "[ams][optimistic_action][happy_hare][preheat]") {
    build_hh();
    set_nozzle(25, 0);

    sidebar_->handle_load_with_preheat(1);
    REQUIRE(heater_.get().pending());
    REQUIRE(shown_action() == AmsAction::HEATING);
    REQUIRE(api_.sent.empty());

    // The heater's progress reports reach the status line while it climbs.
    set_nozzle(150, 220);
    const std::string detail =
        lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject());
    CHECK_FALSE(detail.empty());

    set_nozzle(220, 220);
    CHECK_FALSE(heater_.get().pending());
    REQUIRE(api_.sent.size() == 1);
    CHECK(api_.sent[0] == "T1"); // the selector is on no gate
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare cold load: a second tap withdraws the preheat and unwinds the step",
                 "[ams][optimistic_action][happy_hare][preheat]") {
    build_hh();
    set_nozzle(25, 0);

    sidebar_->handle_load_with_preheat(1);
    REQUIRE(held());

    sidebar_->handle_load_with_preheat(1);
    CHECK_FALSE(heater_.get().pending());
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);

    set_nozzle(220, 220);
    CHECK(api_.sent.empty());
}

TEST_CASE_METHOD(OptimisticSidebarFixture, "Happy Hare cold unload: heats first, then unloads",
                 "[ams][optimistic_action][happy_hare][preheat]") {
    auto& hh = build_hh();
    hh.seat(1);
    AmsState::instance().sync_from_backend();
    set_nozzle(25, 0);

    sidebar_->handle_unload(1);
    REQUIRE(heater_.get().pending());
    REQUIRE(api_.sent.empty());
    REQUIRE(shown_action() == AmsAction::HEATING);

    set_nozzle(220, 220);
    CHECK(api_.sent == std::vector<std::string>{"MMU_UNLOAD"});
}

namespace {
int ignored_ticks() {
    return lv_subject_get_int(AmsState::instance().get_ams_operation_ignored_subject());
}
void settle_queue() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}
} // namespace

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a load answered without starting is reported, once",
                 "[ams][happy_hare][backend_ignored]") {
    auto& hh = build_hh();
    api_.hold_acks = true;
    const int before = ignored_ticks();

    SECTION("the firmware ignores it: ok with the action still Idle") {
        REQUIRE(hh.load_filament(1).success());
        api_.ack_held();
        settle_queue();
        CHECK(ignored_ticks() == before + 1);
    }
    SECTION("an unhomed printer homes first, then the load runs") {
        hh.homed = false;
        REQUIRE(hh.load_filament(1).success());
        REQUIRE(api_.sent.size() == 1);
        CHECK(api_.sent[0] == "G28");
        api_.ack_held(); // the G28 answers about 19 s later
        settle_queue();
        REQUIRE(api_.sent.size() == 2);
        CHECK(api_.sent[1] == "T1");
        hh.feed_mmu({{"action", "Loading"}});
        hh.feed_mmu({{"action", "Idle"}});
        api_.ack_held();
        settle_queue();
        CHECK(ignored_ticks() == before);
        CHECK(api_.sent.size() == 2);
    }
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a preheat that ends during the firmware's own load waits for it",
                 "[ams][optimistic_action][happy_hare][preheat][busy_dispatch]") {
    // Happy Hare starts a load of its own while the sidebar preheats. Sending T0
    // then is refused as busy; the load waits for Idle and is sent once.
    auto& hh = build_hh();
    std::vector<std::string> errors;
    helix::ui::set_test_notification_error_hook(
        [&errors](const std::string& msg) { errors.push_back(msg); });
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& msg) { warnings.push_back(msg); });
    auto settle = [&]() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        AmsState::instance().sync_from_backend();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    set_nozzle(25, 0);
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(heater_.get().pending());

    hh.feed_mmu({{"action", "Loading"}});
    settle();
    set_nozzle(220, 220);
    settle();
    REQUIRE_FALSE(heater_.get().pending());
    CHECK(api_.sent.empty());

    SECTION("the firmware's load ends elsewhere: ours is sent once") {
        hh.feed_mmu({{"action", "Idle"}});
        settle();
        REQUIRE(api_.sent.size() == 1);
        CHECK(api_.sent[0] == "T1");
    }
    SECTION("the firmware loaded the lane we wanted: nothing is sent") {
        hh.seat(1);
        hh.feed_mmu({{"action", "Idle"}});
        settle();
        CHECK(api_.sent.empty());
    }
    SECTION("the printer is switched during the wait: nothing reaches the new one") {
        // Another printer's filament system: a new backend generation.
        auto owned = std::make_unique<helix::HhOptimisticBackend>(&api_);
        auto& other = *owned;
        AmsState::instance().set_backend(std::move(owned));
        AmsState::instance().sync_from_backend();
        other.feed_mmu({{"action", "Idle"}});
        settle();
        CHECK(api_.sent.empty());
    }
    SECTION("the firmware never returns to Idle: the load is dropped, not sent") {
        process_lvgl(helix::ui::AmsOperationSidebar::kBackendBusyWaitMs + 200);
        settle();
        CHECK(api_.sent.empty());
        CHECK_FALSE(held());
        hh.feed_mmu({{"action", "Idle"}});
        settle();
        CHECK(api_.sent.empty());
    }
    SECTION("the firmware's load failed with a console fault: nothing is sent") {
        // Happy Hare's failure goes Loading -> Idle; its `!!` reached the user.
        helix::fault_surface_correlation::record_surfaced(
            "Load sequence failed: filament did not reach the extruder");
        hh.feed_mmu({{"action", "Idle"}});
        settle();
        CHECK(api_.sent.empty());
        CHECK_FALSE(held());
        CHECK(warnings.size() == 1);
    }
    SECTION("a console fault processed just after the Idle status still stops it") {
        hh.feed_mmu({{"action", "Idle"}});
        // Three ticks behind the status frame, as a `!!` line read off the
        // socket just after it is: one tick later than the Idle's own handler.
        helix::ui::queue_update("test::late_fault", []() {
            helix::ui::queue_update("test::late_fault_2", []() {
                helix::ui::queue_update("test::late_fault_3", []() {
                    helix::fault_surface_correlation::record_surfaced("Load sequence failed");
                });
            });
        });
        settle();
        CHECK(api_.sent.empty());
    }
    CHECK(errors.empty());
    helix::ui::set_test_notification_error_hook(nullptr);
    helix::ui::set_test_notification_warning_hook(nullptr);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: the load still runs after the sidebar closes mid-preheat",
                 "[ams][optimistic_action][happy_hare][preheat]") {
    build_hh();
    set_nozzle(25, 0);
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(heater_.get().pending());

    sidebar_->cleanup();
    sidebar_.reset();

    set_nozzle(220, 220);
    REQUIRE(api_.sent.size() == 1);
    CHECK(api_.sent[0] == "T1");
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a load on another lane keeps the step the new load armed",
                 "[ams][optimistic_action][happy_hare][preheat]") {
    build_hh();
    set_nozzle(25, 0);
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(held());

    // The second load replaces the first; the first's Cancelled must not tear
    // down the step the second has just armed.
    sidebar_->handle_load_with_preheat(2);
    CHECK(heater_.get().pending());
    CHECK(held());
    CHECK(shown_action() == AmsAction::HEATING);

    set_nozzle(220, 220);
    REQUIRE(api_.sent.size() == 1);
    CHECK(api_.sent[0] == "T2");
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a withdrawn preheat leaves no Heat step to redraw",
                 "[ams][optimistic_action][happy_hare][preheat]") {
    build_hh();
    set_nozzle(25, 0);
    sidebar_->handle_load_with_preheat(1);
    REQUIRE(heater_.get().pending());
    const std::string heating =
        lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject());
    REQUIRE_FALSE(heating.empty());

    sidebar_->handle_load_with_preheat(1); // re-tap withdraws it
    REQUIRE_FALSE(heater_.get().pending());
    AmsState::instance().set_action_detail("");

    // Reactivating the panel redraws a preheat only if one is waiting.
    sidebar_->sync_from_state();
    CHECK(std::string(lv_subject_get_string(
              AmsState::instance().get_ams_action_detail_subject())) != heating);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: a load refused while an unload heats leaves the unload's step",
                 "[ams][optimistic_action][happy_hare][preheat]") {
    // The context menu reaches handle_load_with_preheat() with no busy check of
    // its own, so a Load can arrive while this sidebar's Unload heats.
    auto& hh = build_hh();
    hh.seat(1);
    AmsState::instance().sync_from_backend();
    set_nozzle(25, 0);
    sidebar_->handle_unload(1);
    REQUIRE(heater_.get().pending());
    REQUIRE(held());

    sidebar_->handle_load_with_preheat(2);
    CHECK(heater_.get().pending());
    CHECK(held());
    CHECK(shown_action() == AmsAction::HEATING);

    set_nozzle(220, 220);
    CHECK(api_.sent == std::vector<std::string>{"MMU_UNLOAD"});
}

// Snapmaker U1: silent until its firmware starts, one toolhead per lane

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1 unload: the gap before channel_state moves keeps the unload steps",
                 "[ams][optimistic_action][snapmaker]") {
    auto& u1 = build_u1();
    u1.seat(1);
    AmsState::instance().sync_from_backend();
    hot_nozzle();
    api_.hold_acks = true;

    sidebar_->handle_unload(1);
    REQUIRE(api_.sent == std::vector<std::string>{"AUTO_FEEDING EXTRUDER=1 UNLOAD=1"});
    REQUIRE(shown_steps() == helix::StepOperationType::UNLOAD);

    // The firmware has accepted the command and not started it yet.
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::UNLOADING);
    CHECK(steps_shown());

    u1.feed(1, "unload_homing");
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::UNLOADING);
    CHECK(shown_steps() == helix::StepOperationType::UNLOAD);
    CHECK(steps_shown());

    u1.feed(1, "unload_heating");
    let_watchdog_run();
    CHECK(shown_steps() == helix::StepOperationType::UNLOAD);
    CHECK(lv_subject_get_int(AmsState::instance().get_ams_operation_phase_subject()) == 2);

    // The macro answers after its last frame; neither one reopens the other.
    u1.feed(1, "unload_finish");
    api_.ack_held();
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::IDLE);
    CHECK_FALSE(steps_shown());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1: the AUTO_FEEDING answer arriving before the last frame keeps "
                 "the operation",
                 "[ams][optimistic_action][snapmaker]") {
    auto& u1 = build_u1();
    u1.seat(1);
    AmsState::instance().sync_from_backend();
    hot_nozzle();
    api_.hold_acks = true;

    sidebar_->handle_unload(1);
    u1.feed(1, "unload_doing");
    let_watchdog_run();
    REQUIRE(shown_action() == AmsAction::UNLOADING);

    // Status frames are batched, so the answer can overtake unload_finish.
    api_.ack_held();
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::UNLOADING);
    CHECK(steps_shown());

    u1.feed(1, "unload_finish");
    let_watchdog_run();
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1 load: the gap before channel_state moves keeps the load steps",
                 "[ams][optimistic_action][snapmaker]") {
    auto& u1 = build_u1();
    u1.feed(2, "preload_finish");
    AmsState::instance().sync_from_backend();
    hot_nozzle();
    api_.hold_acks = true;

    sidebar_->handle_load_with_preheat(2);
    REQUIRE(api_.sent == std::vector<std::string>{"AUTO_FEEDING EXTRUDER=2 LOAD=1"});

    // A cancelled, not yet reaped timer at the sidebar's address is not its
    // watchdog.
    lv_timer_t* reused = lv_timer_create([](lv_timer_t*) {}, 1000, sidebar_.get());
    helix::ui::lv_timer_cancel_safe(reused);
    let_watchdog_run();
    CHECK(shown_action() != AmsAction::IDLE);
    CHECK(steps_shown());

    u1.feed(2, "load_homing");
    let_watchdog_run();
    CHECK(shown_steps() == helix::StepOperationType::LOAD_FRESH);
    CHECK(steps_shown());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1: an AUTO_FEEDING answered with no frame ends the held action",
                 "[ams][optimistic_action][snapmaker]") {
    // FEED_AUTO answers OK without moving channel_state when it declines a load
    // (already loaded, no runout sensor), and the AUTO_FEEDING macro answers OK
    // after a RESPOND TYPE=error. Its answer means the feed is over either way.
    auto& u1 = build_u1();
    u1.feed(2, "preload_finish");
    AmsState::instance().sync_from_backend();
    hot_nozzle();

    sidebar_->handle_load_with_preheat(2);
    REQUIRE(api_.sent == std::vector<std::string>{"AUTO_FEEDING EXTRUDER=2 LOAD=1"});
    let_watchdog_run();
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
    CHECK_FALSE(steps_shown());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1: a load on a head out of automatic mode is refused before sending",
                 "[ams][optimistic_action][snapmaker]") {
    auto& u1 = build_u1();
    u1.feed(2, "preload_finish", /*auto_mode=*/false);
    AmsState::instance().sync_from_backend();
    hot_nozzle();

    sidebar_->handle_load_with_preheat(2);
    CHECK(api_.sent.empty());
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1: a timed-out AUTO_FEEDING keeps the held action",
                 "[ams][optimistic_action][snapmaker]") {
    // The RPC gave up waiting; the feed may still be running.
    auto& u1 = build_u1();
    u1.seat(1);
    AmsState::instance().sync_from_backend();
    hot_nozzle();
    api_.time_out = {"AUTO_FEEDING EXTRUDER=1 UNLOAD=1"};

    sidebar_->handle_unload(1);
    REQUIRE(api_.sent == std::vector<std::string>{"AUTO_FEEDING EXTRUDER=1 UNLOAD=1"});
    let_watchdog_run();
    CHECK(held());
    CHECK(shown_action() == AmsAction::UNLOADING);
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1: an unload started elsewhere keeps one unload step bar",
                 "[ams][optimistic_action][snapmaker]") {
    // The Filament panel, the batch picker, a macro or Fluidd: the sidebar did
    // not start it, and the head it empties is loaded.
    auto& u1 = build_u1();
    u1.seat(0);
    AmsState::instance().sync_from_backend();
    let_watchdog_run();
    REQUIRE_FALSE(steps_shown());

    u1.feed(0, "unload_homing");
    let_watchdog_run();
    CHECK(shown_steps() == helix::StepOperationType::UNLOAD);
    CHECK(steps_shown());

    // Mark the bar, so a rebuilt one cannot pass for it at a reused address.
    lv_obj_t* bar = stepper();
    REQUIRE(bar != nullptr);
    helix::ui::obj_set_flags(bar, LV_OBJ_FLAG_USER_1, true);

    for (const char* phase : {"unload_heating", "unload_doing"}) {
        u1.feed(0, phase);
        let_watchdog_run();
        INFO("phase=" << phase);
        CHECK(shown_steps() == helix::StepOperationType::UNLOAD);
        CHECK(steps_shown());
        REQUIRE(stepper() == bar);
        CHECK(helix::ui::obj_has_flags(bar, LV_OBJ_FLAG_USER_1));
        CHECK(lv_obj_get_child_count(lv_obj_find_by_name(panel_, "progress_stepper_container")) ==
              1);
    }

    u1.feed(0, "unload_finish");
    let_watchdog_run();
    CHECK_FALSE(steps_shown());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1: a refused AUTO_FEEDING ends the held action",
                 "[ams][optimistic_action][snapmaker]") {
    auto& u1 = build_u1();
    u1.seat(1);
    AmsState::instance().sync_from_backend();
    // The firmware answers with an error and its channel_state never moves.
    api_.fail = {"AUTO_FEEDING EXTRUDER=1 UNLOAD=1"};
    hot_nozzle();

    sidebar_->handle_unload(1);
    REQUIRE(api_.sent == std::vector<std::string>{"AUTO_FEEDING EXTRUDER=1 UNLOAD=1"});
    let_watchdog_run();
    CHECK_FALSE(held());
    CHECK(shown_action() == AmsAction::IDLE);
    CHECK_FALSE(steps_shown());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Snapmaker U1: a batch the firmware never reports holds only the dispatch budget",
                 "[ams][optimistic_action][snapmaker][batch]") {
    auto& u1 = build_u1();
    u1.seat(0);
    u1.seat(1);
    AmsState::instance().sync_from_backend();
    hot_nozzle();
    api_.hold_acks = true;

    std::vector<helix::ui::HeadPickRow> chosen = {{0, 0, true, "", true}, {1, 1, true, "", true}};
    sidebar_->run_picked(helix::ui::HeadPickOp::Unload, chosen);
    REQUIRE_FALSE(api_.sent.empty()); // the batch reached the firmware
    REQUIRE(held());

    // Accepted and then silent: past the dispatch hold, well inside the preheat one.
    helix::AmsStateTestAccess::age_optimistic_action(AmsState::instance(), std::chrono::minutes(2));
    let_watchdog_run();
    CHECK_FALSE(held());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: ejecting the loaded gate homes first and runs as one operation",
                 "[ams][optimistic_action][happy_hare][2330]") {
    auto& hh = build_hh();
    api_.hold_acks = true;
    hh.seat(1);
    hh.homed = false;

    SECTION("the loaded gate") {
        REQUIRE(hh.eject_lane(1).success());
        REQUIRE(api_.sent == std::vector<std::string>{"G28"});
        api_.ack_held();
        settle_queue();
        REQUIRE(api_.sent == std::vector<std::string>{"G28", "MMU_EJECT GATE=1 FORCE=1"});
        // HH goes Idle between its unload and its eject; the answer ends it.
        hh.feed_mmu({{"action", "Unloading"}});
        hh.feed_mmu({{"action", "Idle"}});
        CHECK(hh.get_system_info().action == AmsAction::UNLOADING);
        api_.ack_held();
        settle_queue();
        CHECK(hh.get_system_info().action == AmsAction::IDLE);
    }
    SECTION("another gate moves no toolhead") {
        REQUIRE(hh.eject_lane(2).success());
        CHECK(api_.sent == std::vector<std::string>{"MMU_EJECT GATE=2"});
    }
    SECTION("a print refuses the loaded gate's eject, as it refuses Unload") {
        state().update_from_status(nlohmann::json{{"print_stats", {{"state", "printing"}}}});
        CHECK_FALSE(hh.eject_lane(1).success());
        CHECK(api_.sent.empty());
        state().update_from_status(nlohmann::json{{"print_stats", {{"state", "standby"}}}});
    }
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: Load on a gate's menu loads that gate, through the planner",
                 "[ams][optimistic_action][happy_hare][2328]") {
    // The menu's Load reaches the sidebar's handle_load_with_preheat(), then
    // plan_load(), then the backend. HH's MMU_LOAD loads only the selected gate.
    struct Row {
        const char* name;
        int selector_gate;
        int current_tool;
        std::vector<int> ttg_map;
        int target;
        const char* sent;
    };
    const Row rows[] = {
        {"#2328: selector on gate 3, load gate 0", 3, 3, {0, 1, 2, 3}, 0, "T0"},
        {"the selected gate", 0, 0, {0, 1, 2, 3}, 0, "MMU_LOAD"},
        {"two tools on the gate: the current one", 3, 1, {0, 0, 2, 3}, 0, "T1"},
        {"two tools on the gate: else the lowest", 3, 3, {0, 0, 2, 3}, 0, "T0"},
        {"no gate selected", -1, -1, {0, 1, 2, 3}, 2, "T2"},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.name) {
            auto& hh = build_hh();
            hh.feed_mmu({{"gate", row.selector_gate},
                         {"tool", row.current_tool},
                         {"ttg_map", row.ttg_map},
                         {"filament", "Unloaded"},
                         {"filament_pos", 0},
                         {"action", "Idle"}});
            AmsState::instance().sync_from_backend();
            helix::ui::UpdateQueue::instance().drain();
            hot_nozzle();
            sidebar_->handle_load_with_preheat(row.target);
            helix::ui::UpdateQueue::instance().drain();
            CHECK(api_.sent == std::vector<std::string>{row.sent});
        }
    }
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "Happy Hare: the Idle-gap hold ends on an error and on a stop",
                 "[ams][optimistic_action][happy_hare][2329]") {
    auto& hh = build_hh();
    SECTION("the command fails: HH's Idle reads Idle") {
        api_.fail = {"T1"};
        (void)hh.load_filament(1);
        settle_queue(); // the refusal reaches the backend on the main thread
        REQUIRE(api_.sent == std::vector<std::string>{"T1"});
        hh.feed_mmu({{"action", "Idle"}});
        CHECK(hh.get_system_info().action == AmsAction::IDLE);
    }
    SECTION("the backend stops with no answer: the hold goes with it") {
        api_.hold_acks = true;
        REQUIRE(hh.load_filament(1).success());
        hh.feed_mmu({{"action", "Idle"}});
        REQUIRE(hh.get_system_info().action == AmsAction::LOADING);
        hh.stop();
        CHECK(hh.get_system_info().action == AmsAction::IDLE);
    }
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "AFC: a Load on another lane while one is seated shows a swap's steps",
                 "[ams][optimistic_action][afc][swap]") {
    // AFC's load swaps the seated lane itself (CHANGE_TOOL LANE=), so the plan is
    // a Load, and AFC's own frames name the run a LOAD_SWAP.
    auto& afc = build<helix::AfcOptimisticBackend>();
    SECTION("a lane is seated: a swap") {
        afc.seat(1);
        AmsState::instance().sync_from_backend();
        hot_nozzle();
        sidebar_->handle_load_with_preheat(2);
        REQUIRE_FALSE(afc.sent.empty());
        CHECK(AmsState::instance().get_active_step_operation() ==
              helix::StepOperationType::LOAD_SWAP);
    }
    SECTION("nothing is seated: a fresh load") {
        AmsState::instance().sync_from_backend();
        hot_nozzle();
        sidebar_->handle_load_with_preheat(2);
        REQUIRE_FALSE(afc.sent.empty());
        CHECK(AmsState::instance().get_active_step_operation() ==
              helix::StepOperationType::LOAD_FRESH);
    }
}

namespace {

nlohmann::json load_cfs_fixture(const char* name) {
    const std::string src = __FILE__;
    const std::string path = src.substr(0, src.rfind("tests/unit/")) + "tests/fixtures/" + name;
    std::ifstream f(path);
    INFO("fixture missing: " << path);
    REQUIRE(f.is_open());
    nlohmann::json j;
    f >> j;
    return j;
}

/// Jacobean's box.py module with slot 1 loaded and at the toolhead sensor.
using ForkCfs = helix::test::WiredBackend<helix::printer::CfsOptimisticBackend>;

/// box.py, refusing the unload when the sidebar dispatches it.
class RefusingForkCfs : public ForkCfs {
  public:
    AmsError do_unload_filament(int /*slot_index*/) override {
        return AmsError(AmsResult::WRONG_STATE, "refused", "refused", "");
    }
};

template <typename Cfs = ForkCfs> Cfs& build_fork_cfs(OptimisticSidebarFixture& fx) {
    auto& cfs = fx.build<Cfs>();
    REQUIRE(cfs.start().success());
    for (const nlohmann::json& params :
         {nlohmann::json{{"box", load_cfs_fixture("cfs_fork_four_box_L8MMBCCK.json")}},
          nlohmann::json{
              {"box", {{"loaded_slot", 1}, {"filament_detected", true}}},
              {"filament_switch_sensor filament_sensor", {{"filament_detected", true}}}}}) {
        cfs.fire_status(nlohmann::json{{"params", nlohmann::json::array({params, 0.0})}});
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();
    AmsState::instance().sync_from_backend();
    return cfs;
}

} // namespace

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "CFS box.py unload: the step list shows from the preheat to the end",
                 "[ams][optimistic_action][cfs][preheat]") {
    auto& cfs = build_fork_cfs(*this);
    const nlohmann::json stall = load_cfs_fixture("cfs_k2plus_unload_hub_stall.json");
    set_nozzle(25, 0);

    sidebar_->handle_unload(1);
    REQUIRE(heater_.get().pending());
    REQUIRE(cfs.dispatched.empty());
    // The sidebar's preheat: the module has said nothing yet.
    let_watchdog_run();
    settle_queue();
    CHECK(shown_action() != AmsAction::IDLE);
    CHECK(shown_steps() == helix::StepOperationType::UNLOAD);
    CHECK(steps_shown());

    set_nozzle(220, 220);
    REQUIRE(cfs.dispatched.size() == 1);
    cfs.fire_status(nlohmann::json{{"params", nlohmann::json::array({stall["running"], 0.0})}});
    let_watchdog_run();
    settle_queue();
    CHECK(shown_action() == AmsAction::UNLOADING);
    CHECK(shown_steps() == helix::StepOperationType::UNLOAD);
    CHECK(steps_shown());
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "CFS box.py: a retried unload heats past the fault the box still holds",
                 "[ams][optimistic_action][cfs][preheat]") {
    auto& cfs = build_fork_cfs(*this);
    const nlohmann::json stall = load_cfs_fixture("cfs_k2plus_unload_hub_stall.json");
    const auto fault_frame = [&]() {
        cfs.fire_status(nlohmann::json{{"params", nlohmann::json::array({stall["failed"], 0.0})}});
        let_watchdog_run();
        settle_queue();
    };
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::AmsErrorBridge bridge(presenter);
    bridge.start();
    set_nozzle(25, 0);

    // The stall the last unload left latched, shown and then closed.
    fault_frame();
    REQUIRE(shown_action() == AmsAction::ERROR);
    REQUIRE(presenter.is_visible());
    presenter.dismiss();

    // The user cleared the jam and unloads again on a cold nozzle; the box
    // keeps reporting the old fault until a command takes the path.
    sidebar_->handle_unload(1);
    REQUIRE(heater_.get().pending());
    fault_frame();
    CHECK(shown_action() != AmsAction::ERROR);
    CHECK(steps_shown());
    CHECK_FALSE(presenter.is_visible());
}

namespace {

/// The stall frame with its fault moved to the box at @p index of two.
nlohmann::json fault_on_box(const nlohmann::json& stall, int index) {
    nlohmann::json frame = stall["failed"];
    nlohmann::json faulted = frame["box"]["boxes"][0];
    nlohmann::json clear = faulted;
    clear["fault"] = nullptr;
    clear["state"] = "IDLE";
    clear["status"] = "OK";
    clear["status_code"] = 0;
    nlohmann::json second = index == 1 ? faulted : clear;
    second["address"] = 2;
    second["slots"] = nlohmann::json::array({4, 5, 6, 7});
    frame["box"]["boxes"] = nlohmann::json::array({index == 0 ? faulted : clear, second});
    return frame;
}

} // namespace

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "CFS box.py: the latched fault comes back when the retry never runs",
                 "[ams][optimistic_action][cfs][preheat]") {
    const nlohmann::json stall = load_cfs_fixture("cfs_k2plus_unload_hub_stall.json");
    const auto frame = [&](auto& cfs, const nlohmann::json& f) {
        cfs.fire_status(nlohmann::json{{"params", nlohmann::json::array({f, 0.0})}});
        let_watchdog_run();
        settle_queue();
    };
    set_nozzle(25, 0);

    SECTION("the preheat is canceled") {
        auto& cfs = build_fork_cfs(*this);
        frame(cfs, stall["failed"]);
        REQUIRE(shown_action() == AmsAction::ERROR);
        sidebar_->handle_unload(1);
        REQUIRE(heater_.get().pending());
        REQUIRE(heater_.get().cancel());
        settle_queue();
        frame(cfs, stall["failed"]);
        CHECK(shown_action() == AmsAction::ERROR);
    }
    SECTION("the backend refuses the dispatch") {
        auto& cfs = build_fork_cfs<RefusingForkCfs>(*this);
        frame(cfs, stall["failed"]);
        REQUIRE(shown_action() == AmsAction::ERROR);
        set_nozzle(220, 220);
        sidebar_->handle_unload(1);
        settle_queue();
        frame(cfs, stall["failed"]);
        CHECK(shown_action() == AmsAction::ERROR);
    }
    SECTION("the retry runs and stops with nothing said of its outcome") {
        auto& cfs = build_fork_cfs(*this);
        frame(cfs, stall["failed"]);
        REQUIRE(shown_action() == AmsAction::ERROR);
        sidebar_->handle_unload(1);
        set_nozzle(220, 220);
        REQUIRE(cfs.dispatched.size() == 1);
        helix::CfsTestAccess::fail_action(cfs,
                                          MoonrakerError::timeout("printer.gcode.script", 1000));
        settle_queue();
        frame(cfs, stall["failed"]);
        CHECK(shown_action() == AmsAction::ERROR);
    }
    SECTION("the sidebar closes before the heater reports, then the preheat is canceled") {
        auto& cfs = build_fork_cfs(*this);
        frame(cfs, stall["failed"]);
        REQUIRE(shown_action() == AmsAction::ERROR);
        sidebar_->handle_unload(1);
        REQUIRE(heater_.get().pending());
        sidebar_->cleanup();
        sidebar_.reset();
        REQUIRE(heater_.get().cancel());
        settle_queue();
        // No sidebar is left to run its watchdog.
        cfs.fire_status(nlohmann::json{{"params", nlohmann::json::array({stall["failed"], 0.0})}});
        settle_queue();
        CHECK(shown_action() == AmsAction::ERROR);
    }
    SECTION("the same fault on another box is a new one") {
        auto& cfs = build_fork_cfs(*this);
        frame(cfs, fault_on_box(stall, 0));
        REQUIRE(shown_action() == AmsAction::ERROR);
        sidebar_->handle_unload(1);
        REQUIRE(heater_.get().pending());
        frame(cfs, fault_on_box(stall, 0));
        REQUIRE(shown_action() != AmsAction::ERROR);
        frame(cfs, fault_on_box(stall, 1));
        CHECK(shown_action() == AmsAction::ERROR);
    }
}

TEST_CASE_METHOD(OptimisticSidebarFixture,
                 "CFS box.py: no Reset button where the module has no error clear",
                 "[ams][cfs][reset]") {
    (void)build_fork_cfs(*this);
    let_watchdog_run();
    lv_subject_t* reset_shown = lv_xml_get_subject(nullptr, "ams_sidebar_supports_reset");
    REQUIRE(reset_shown != nullptr);
    CHECK(lv_subject_get_int(reset_shown) == 0);
}
