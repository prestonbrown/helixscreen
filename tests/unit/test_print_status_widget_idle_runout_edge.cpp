// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_widget_idle_runout_edge.cpp
 * @brief Who removed the filament decides whether the home card asks about it.
 *
 * Run with: ./build/bin/helix-tests "[print_status_widget][runout][1497]"
 *
 * Nothing extrudes while the printer is idle, so a runout sensor that goes from
 * detected to not-detected in that state was emptied by a person standing at the
 * machine. Telling them so under a warning icon reading "Filament Runout" reports
 * a fault that cannot have happened. Finding the sensor already empty on arrival
 * is the opposite case: the operator may not know, and offering Load is the point
 * of the dialog.
 *
 * The distinction has to hold on a printer with a plain filament_switch_sensor
 * and no filament system, because every other suppression in the guard chain
 * reads AmsState::ams_action_, which only an AMS backend ever writes. This
 * fixture is that printer: one RUNOUT-roled sensor, no backend, idle.
 *
 * Driven through the observer on an attached widget rather than through
 * check_and_show_idle_runout_modal() directly, because the arrival-vs-edge
 * distinction is only expressible in the sequence of sensor readings.
 */

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/post_unload_grace_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/print_status_widget_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "print_lifecycle_state.h"
#include "printer_cache_registry.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "src/ui/panel_widgets/print_status_model.h"
#include "src/ui/panel_widgets/print_status_widget.h"

#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// A bare root: the assertions read widget state, not the tree.
lv_obj_t* create_print_card_tree(lv_obj_t* parent) {
    return lv_obj_create(parent);
}

class IdleRunoutEdgeFixture : public LVGLTestFixture {
  public:
    IdleRunoutEdgeFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        PanelWidgetManager::instance().init_widget_subjects();
        helix::print_status_model_init_subjects();

        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, get_printer_state());
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());

        auto& ps = get_printer_state();
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();

        auto& fsm = FilamentSensorManager::instance();
        // Without this, update_subjects() returns at its subjects_initialized_
        // guard and any_runout never leaves its initial 0, so the observer under
        // test would never be called at all.
        fsm.init_subjects();
        PostUnloadGraceTestAccess::reset(fsm);
        fsm.set_master_enabled(true);
        discover_filament_sensors(fsm, {SENSOR});
        fsm.set_role(SENSOR, static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
        PostUnloadGraceTestAccess::clear_startup_grace(fsm);

        set_idle();
        REQUIRE(get_runtime_config()->should_show_runout_modal());
    }

    ~IdleRunoutEdgeFixture() override {
        set_moonraker_api(previous_api_);
        AmsState::instance().clear_backends();
        settle();
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    /// One drain is not enough: a handler running during a drain queues more,
    /// and the runout observer defers its body through the queue.
    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static void set_idle() {
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        settle();
    }

    /// Publish a sensor reading the way Moonraker does, then let the observer run.
    ///
    /// The grace is cleared after draining rather than once in the constructor:
    /// anything still queued from the mock connection can call discover(),
    /// which re-anchors the grace to that moment, and update_subjects() pins
    /// any_runout to 0 for as long as it is armed.
    static void set_filament(bool detected) {
        auto& fsm = FilamentSensorManager::instance();
        settle();
        PostUnloadGraceTestAccess::clear_startup_grace(fsm);
        fsm.update_from_status(
            nlohmann::json{{SENSOR, {{"filament_detected", detected}, {"enabled", true}}}});
        settle();
        // The widget observes this subject and nothing else, so a reading that
        // failed to reach it would leave every assertion below asserting an
        // absence that no code path could have produced.
        REQUIRE(lv_subject_get_int(fsm.get_any_runout_subject()) == (detected ? 0 : 1));
    }

    lv_obj_t* create_mock_tree() {
        return create_print_card_tree(test_screen());
    }

    /// What a printer switch does to the sensors: the per-printer caches are
    /// dropped while the old printer's readings are still held.
    static void switch_printer() {
        auto& fsm = FilamentSensorManager::instance();
        REQUIRE(PrinterCacheRegistry::instance().invalidate_one(fsm.name()));
        settle();
    }

    /// The next printer's discovery lands with the same runout sensor.
    static void rediscover() {
        auto& fsm = FilamentSensorManager::instance();
        discover_filament_sensors(fsm, {SENSOR});
        fsm.set_role(SENSOR, static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
        settle();
    }

    static constexpr const char* SENSOR = "filament_switch_sensor runout_sensor";

    MoonrakerClientMock mock_client;
    std::unique_ptr<MoonrakerAPI> api;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(IdleRunoutEdgeFixture, "Filament pulled out while idle stays quiet (1497)",
                 "[print_status_widget][runout][1497]") {
    struct Row {
        const char* name;
        bool loaded_before; ///< the sensor read filament before the card was built
        bool restart;       ///< Klipper restarted and discovery ran again, still loaded
        bool loaded_after;  ///< a loaded reading arrives after the card is built
        int pulls;
    };
    // Built before the first reading: that reading leaves any_runout at the 0 it already
    // held, so the widget hears nothing until the filament comes out.
    const Row row = GENERATE(Row{"loaded on arrival", true, false, false, 1},
                             Row{"card built before the first reading", false, false, true, 1},
                             Row{"after a Klipper restart", true, true, true, 1},
                             Row{"reloaded and pulled again", true, false, false, 3});
    CAPTURE(row.name);
    if (row.loaded_before) {
        set_filament(true);
    }
    if (row.restart) {
        rediscover();
    }
    PrintStatusWidget widget("print_status");
    widget.attach(create_mock_tree(), test_screen());
    settle();
    REQUIRE_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(widget));
    if (row.loaded_after) {
        set_filament(true);
    }

    for (int cycle = 0; cycle < row.pulls; ++cycle) {
        set_filament(false);
        REQUIRE(FilamentSensorManager::instance().has_real_runout());
        CHECK_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(widget));
        set_filament(true);
    }
}

// The filament left while nobody at this UI could see it go, so the empty sensor is news.
TEST_CASE_METHOD(IdleRunoutEdgeFixture, "An empty sensor found on arrival offers Load",
                 "[print_status_widget][runout][1497]") {
    enum class Arrival { AlreadyEmpty, EmptiedOverRestart, BuiltBeforeReading };
    const Arrival arrival =
        GENERATE(Arrival::AlreadyEmpty, Arrival::EmptiedOverRestart, Arrival::BuiltBeforeReading);
    CAPTURE(static_cast<int>(arrival));
    if (arrival == Arrival::AlreadyEmpty) {
        set_filament(false);
        REQUIRE(get_printer_state().print_state().get_print_lifecycle() == PrintState::Idle);
    } else if (arrival == Arrival::EmptiedOverRestart) {
        set_filament(true);
    } else {
        // A switch or a boot: the widget's first look at the subject is a zero.
        switch_printer();
    }

    PrintStatusWidget widget("print_status");
    widget.attach(create_mock_tree(), test_screen());
    settle();
    if (arrival != Arrival::AlreadyEmpty) {
        rediscover();
        set_filament(false);
    }

    CHECK(PrintStatusWidgetTestAccess::runout_modal_shown(widget));
}

TEST_CASE_METHOD(IdleRunoutEdgeFixture, "Nothing the previous printer's sensor read carries over",
                 "[print_status_widget][runout][idle_runout_switch]") {
    set_filament(false);

    switch_printer();
    auto& fsm = FilamentSensorManager::instance();
    CHECK(lv_subject_get_int(fsm.get_any_runout_subject()) == 0);
    CHECK_FALSE(fsm.has_real_runout());

    PrintStatusWidget widget("print_status");
    widget.attach(create_mock_tree(), test_screen());
    settle();
    CHECK_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(widget));

    // A same-named sensor on the next printer has said nothing yet.
    rediscover();
    CHECK_FALSE(fsm.has_real_runout());
}

TEST_CASE_METHOD(IdleRunoutEdgeFixture,
                 "A dismissed idle runout stays dismissed across switches until filament returns",
                 "[print_status_widget][runout][idle_runout_switch]") {
    set_filament(false);
    {
        PrintStatusWidget first("print_status");
        first.attach(create_mock_tree(), test_screen());
        settle();
        REQUIRE(PrintStatusWidgetTestAccess::runout_modal_shown(first));
    }

    // Away and back: the widget is rebuilt and the sensor rediscovered, still
    // empty. That is no new information.
    switch_printer();
    rediscover();
    set_filament(false);
    {
        PrintStatusWidget second("print_status");
        second.attach(create_mock_tree(), test_screen());
        settle();
        CHECK_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(second));

        // Filament goes back in, then comes out while this widget watches:
        // a hand-pull, quiet as ever.
        set_filament(true);
        set_filament(false);
        CHECK_FALSE(PrintStatusWidgetTestAccess::runout_modal_shown(second));
    }

    // The filament reading re-armed it: the next arrival on an empty sensor asks.
    switch_printer();
    rediscover();
    set_filament(false);
    PrintStatusWidget third("print_status");
    third.attach(create_mock_tree(), test_screen());
    settle();
    CHECK(PrintStatusWidgetTestAccess::runout_modal_shown(third));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A dialog already open acknowledges no sensor it was not raised for",
                 "[print_status_widget][runout][idle_runout_switch]") {
    // Two heads with their own runout sensors, on a fixture whose XML makes
    // the dialog real. The first head empties and raises it; the second
    // empties while it is still up.
    static constexpr const char* kFirst = "filament_switch_sensor runout_sensor";
    static constexpr const char* kSecond = "filament_switch_sensor second_runout";
    auto settle = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };
    auto report = [&](const char* sensor, bool detected) {
        auto& fsm = FilamentSensorManager::instance();
        PostUnloadGraceTestAccess::clear_startup_grace(fsm);
        fsm.update_from_status(
            nlohmann::json{{sensor, {{"filament_detected", detected}, {"enabled", true}}}});
        settle();
    };

    PanelWidgetManager::instance().init_widget_subjects();
    helix::print_status_model_init_subjects();
    AmsState::instance().clear_backends();
    auto& fsm = FilamentSensorManager::instance();
    fsm.init_subjects();
    PostUnloadGraceTestAccess::reset(fsm);
    fsm.set_master_enabled(true);
    discover_filament_sensors(fsm, {kFirst, kSecond});
    PostUnloadGraceTestAccess::force_role(fsm, kFirst, FilamentSensorRole::RUNOUT);
    PostUnloadGraceTestAccess::force_role(fsm, kSecond, FilamentSensorRole::RUNOUT);
    helix::test::set_wire_state(state(), PrintJobState::STANDBY);
    settle();
    report(kSecond, true);
    report(kFirst, false);

    {
        PrintStatusWidget widget("print_status");
        widget.attach(create_print_card_tree(test_screen()), test_screen());
        settle();
        REQUIRE(PrintStatusWidgetTestAccess::runout_modal_visible(widget));

        report(kSecond, false);
        // The wizard's deferred check runs the chain again over the open
        // dialog, which shows nothing new about the second head.
        widget.trigger_idle_runout_check();
        settle();

        CHECK_FALSE(fsm.idle_runout_acknowledged());
    }
    AmsState::instance().clear_backends();
    settle();
}
