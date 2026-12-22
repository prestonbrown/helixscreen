// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_op_heater.cpp
 * @brief The nozzle heat around a filament op: FilamentOpHeater, and every surface going through
 *        it, with a real TemperatureController and the G-code Moonraker receives.
 */

#include "ui_ams_sidebar.h"
#include "ui_filament_runout_handler.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/filament_runout_handler_test_access.h"
#include "../test_helpers/filament_sensor_widget_test_access.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "ams_backend_cfs.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "cleanup_hold.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_op_heater.h"
#include "filament_op_router.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "post_op_cooldown_manager.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "safety_settings_manager.h"
#include "standard_macros.h"
#include "system/usage_actions.h"
#include "temperature_controller.h"
#include "tool_state.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::FilamentSensorWidget;
using helix::FilamentSensorWidgetTestAccess;

static const auto press_load = [](auto& tile) {
    FilamentSensorWidgetTestAccess::dispatch_load(tile);
};
using helix::ui::decide_preheat;
using helix::ui::FilamentOpHeater;
using helix::ui::PreheatDecision;
using helix::ui::PreheatInputs;

namespace {

PreheatInputs nozzle(int current, int target, std::optional<int> material = std::nullopt,
                     int held = 0) {
    PreheatInputs in;
    in.current_c = current;
    in.target_c = target;
    in.material_c = material;
    in.held_c = held;
    in.floor_c = 170;
    in.ceiling_c = 300;
    return in;
}

} // namespace

// A load or unload heats to the material. An op that honors the live target (a paused print's
// reload, purge, extrude, retract) runs at a target that is set and reached. `held` is the swap
// latch: the previous material's temperature, to purge it out.
TEST_CASE("decide_preheat: whether to heat, what to send and what to wait for",
          "[filament][preheat][heater]") {
    struct Row {
        const char* name;
        int current, target;
        std::optional<int> material;
        int held;
        bool honor, heat;
        int send, wait; ///< 0: not pinned
    };
    const Row rows[] = {
        {"cold", 25, 0, 240, 0, false, true, 240, 240},
        {"cold, no material", 25, 0, std::nullopt, 0, false, true, 220, 220},
        {"honored, reached", 210, 210, 240, 0, true, false, 0, 0},
        {"honored, within the margin", 206, 210, 240, 0, true, false, 0, 0},
        {"honored, still heating", 150, 210, 240, 0, true, true, 0, 0},
        {"not honored", 210, 210, 240, 0, false, true, 0, 240},
        {"held below the floor", 150, 150, 210, 0, false, true, 210, 0},
        {"off, near the material", 206, 0, 210, 0, false, false, 0, 0},
        {"off, short of the material", 204, 0, 210, 0, false, true, 0, 0},
        {"no material, at the floor", 170, 0, std::nullopt, 0, false, false, 0, 0},
        {"no material, under the floor", 169, 0, std::nullopt, 0, false, true, 0, 0},
        // The controller's keep_previous_hot holds the sent 210 at 250.
        {"swap latch", 215, 0, 210, 250, false, true, 210, 250},
        {"over the maximum", 25, 0, 350, 0, false, true, 300, 300},
        {"under the floor", 25, 0, 150, 0, false, true, 170, 170},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PreheatInputs in = nozzle(row.current, row.target, row.material, row.held);
        in.honor_live_target = row.honor;
        const PreheatDecision d = decide_preheat(in);
        CHECK(d.heat == row.heat);
        if (row.send)
            CHECK(d.send_c == row.send);
        if (row.wait)
            CHECK(d.wait_c == row.wait);
    }
}

TEST_CASE("preheat_reached: within the margin, never below the extrusion floor",
          "[filament][preheat][heater]") {
    CHECK(helix::ui::preheat_reached(216, 220, 170));
    CHECK_FALSE(helix::ui::preheat_reached(214, 220, 170));
    // A wait at the floor reaches only at the floor: Klipper refuses below it.
    CHECK_FALSE(helix::ui::preheat_reached(166, 170, 170));
    CHECK(helix::ui::preheat_reached(170, 170, 170));
}

namespace {

constexpr const char* kHeatGcode = "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=";

/// A filament system that records the loads it is handed.
class LoadRecordingBackend : public helix::AmsBackendMock {
  public:
    LoadRecordingBackend() : helix::AmsBackendMock(4) {}
    helix::AmsError load_filament(int slot_index) override {
        loads.push_back(slot_index);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError change_tool(int tool) override {
        loads.push_back(tool);
        return helix::AmsErrorHelper::success();
    }
    std::vector<int> loads;
};

/// Callbacks the sidebar's lifetime guard dropped since the last call.
uint64_t sidebar_skips() {
    uint64_t n = 0;
    for (const auto& e : helix::async_lifetime::take_snapshot().entries) {
        if (e.tag == "AmsOperationSidebar::load_macro") {
            n += e.count;
        }
    }
    return n;
}

/// The requests a table row can make, each through its own surface.
enum class Ask {
    TileLoad,
    TileUnload,
    TilePurge,
    RunoutLoad,
    RunoutUnload,
    RunoutPurge,
    Lane2,
    Lane3
};

class HeaterFixture : public LVGLTestFixture {
  public:
    HeaterFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.temperature_state().init_extruders({"extruder"});
        state.set_klippy_state_sync(helix::KlippyState::READY);
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(client, state);
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());
        controller =
            std::make_unique<helix_test::ScopedSharedResource<helix::TemperatureController>>(
                std::make_shared<helix::TemperatureController>(state, api.get()));
        heater = std::make_unique<helix_test::ScopedSharedResource<FilamentOpHeater>>(
            std::make_shared<FilamentOpHeater>(state, [this]() { return fake_now; }));

        helix::AmsState::instance().init_subjects(true);
        helix::AmsState::instance().clear_backends();
        helix::AmsState::instance().clear_external_spool_info();
        helix::MacroParamCache::instance().clear();
        configure_filament_macros();
        cold_extrude_was_ = helix::SafetySettingsManager::instance().get_allow_cold_extrude();
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(false);
        PostOpCooldownManager::instance().init();
        runout = std::make_unique<helix::ui::FilamentRunoutHandler>(api.get());
        client.clear_gcode_script_history();
    }

    ~HeaterFixture() override {
        runout.reset();
        heater.reset();
        controller.reset();
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(cold_extrude_was_);
        PostOpCooldownManager::instance().cancel();
        set_moonraker_api(previous_api_);
        StandardMacros::instance().reset();
        helix::MacroParamCache::instance().clear();
        helix::AmsState::instance().clear_backends();
        helix::AmsState::instance().clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
        client.disconnect();
        api.reset();
    }

    void configure_filament_macros() {
        helix::PrinterDiscovery hardware;
        nlohmann::json objects = {"extruder", "gcode_macro LOAD_FILAMENT",
                                  "gcode_macro UNLOAD_FILAMENT", "gcode_macro PURGE"};
        hardware.parse_objects(objects);
        StandardMacros::instance().reset();
        StandardMacros::instance().init(hardware);
        REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::LoadFilament).is_empty());
        REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::UnloadFilament).is_empty());
    }

    /// Klipper's report for the extruder, through the real status path.
    void feed_nozzle(double actual_c, double target_c) {
        state.update_from_status({{"extruder", {{"temperature", actual_c}, {"target", target_c}}}});
        helix::ui::UpdateQueue::instance().drain();
    }

    /// The heater's handlers run deferred and queue the cooldown's own work, so
    /// drain until quiet.
    static void drain_all() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Assign an external spool of @p material, which a load with no lane heats for.
    void set_spool(const char* material) {
        helix::SlotInfo spool;
        spool.material = material;
        helix::AmsStateTestAccess::seed_external_spool(spool);
    }

    void set_print_state(const char* wire) {
        state.update_from_status({{"print_stats", {{"state", wire}}}});
        drain_all();
    }

    /// Fire the heater's deadline check, as its LVGL timer does every second.
    void fire_deadline_timer() {
        for (lv_timer_t* t : helix::test::armed_timers_for(heater->ptr())) {
            t->timer_cb(t);
        }
        drain_all();
    }

    /// A ticket the heater heated for: a cold request, run once hot.
    helix::ui::FilamentOpTicket heated_ticket() {
        feed_nozzle(25, 0);
        helix::ui::FilamentOpTicket ticket = 0;
        helix::ui::PreheatRequest req;
        req.op = helix::ui::FilamentHeatOp::Extrude;
        req.run = [&ticket](helix::ui::FilamentOpTicket t) { ticket = t; };
        REQUIRE(heater->get().run_after_preheat(std::move(req)) ==
                FilamentOpHeater::Outcome::Heating);
        feed_nozzle(220, 220);
        REQUIRE(ticket != 0);
        return ticket;
    }

    /// Index of the first script containing @p needle, or -1.
    [[nodiscard]] int sent_at(const std::string& needle) const {
        const auto& hist = client.gcode_script_history();
        for (size_t i = 0; i < hist.size(); ++i) {
            if (hist[i].find(needle) != std::string::npos) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }
    /// Scripts that start with @p prefix: "LOAD_FILAMENT" without "UNLOAD_FILAMENT".
    [[nodiscard]] int count_starting(const std::string& prefix) const {
        int n = 0;
        for (const auto& script : client.gcode_script_history()) {
            if (script.rfind(prefix, 0) == 0) {
                ++n;
            }
        }
        return n;
    }
    [[nodiscard]] bool sent(const std::string& needle) const {
        return sent_at(needle) >= 0;
    }

    void ask(Ask what) {
        switch (what) {
        case Ask::TileLoad:
            FilamentSensorWidgetTestAccess::dispatch_load(tile);
            break;
        case Ask::TileUnload:
            FilamentSensorWidgetTestAccess::dispatch_unload(tile);
            break;
        case Ask::TilePurge:
            FilamentSensorWidgetTestAccess::dispatch_purge(tile);
            break;
        case Ask::RunoutLoad:
            helix::ui::FilamentRunoutHandlerTestAccess::dispatch_load(*runout);
            break;
        case Ask::RunoutUnload:
            helix::ui::FilamentRunoutHandlerTestAccess::dispatch_unload(*runout);
            break;
        case Ask::RunoutPurge:
            helix::ui::FilamentRunoutHandlerTestAccess::dispatch_purge(*runout);
            break;
        case Ask::Lane2:
        case Ask::Lane3:
            helix::ui::execute_filament_load(helix::AmsState::instance().get_backend(),
                                             what == Ask::Lane2 ? 2 : 3, "[FilamentSensorWidget]");
            break;
        }
        drain_all();
    }

    std::chrono::steady_clock::time_point fake_now = std::chrono::steady_clock::now();
    MoonrakerClientMock client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
    std::unique_ptr<helix_test::ScopedSharedResource<helix::TemperatureController>> controller;
    std::unique_ptr<helix_test::ScopedSharedResource<FilamentOpHeater>> heater;
    FilamentSensorWidget tile{"filament"};
    std::unique_ptr<helix::ui::FilamentRunoutHandler> runout;

  private:
    helix::IMoonrakerAPI* previous_api_ = nullptr;
    bool cold_extrude_was_ = false;
};

} // namespace

TEST_CASE_METHOD(HeaterFixture, "The home tile heats a cold nozzle before its macro",
                 "[filament][preheat][heater][tile]") {
    struct Row {
        const char* macro;
        Ask ask;
        const char* target; ///< pinned digits of the heat command
    };
    const Row row = GENERATE(values<Row>({
        {"LOAD_FILAMENT", Ask::TileLoad, "220"},
        {"UNLOAD_FILAMENT", Ask::TileUnload, ""},
        {"PURGE", Ask::TilePurge, ""},
    }));
    CAPTURE(row.macro);
    feed_nozzle(25, 0);

    ask(row.ask);

    REQUIRE(heater->get().pending());
    CHECK(sent(std::string(kHeatGcode) + row.target));
    CHECK_FALSE(sent(row.macro));

    feed_nozzle(150, 220);
    CHECK_FALSE(sent(row.macro)); // still heating

    feed_nozzle(218, 220);
    CHECK_FALSE(heater->get().pending());
    REQUIRE(sent(row.macro));
    CHECK(sent_at(kHeatGcode) < sent_at(row.macro));
}

TEST_CASE_METHOD(HeaterFixture, "A hot nozzle, or cold loads allowed, loads at once unheated",
                 "[filament][preheat][heater][tile]") {
    const bool allow_cold = GENERATE(false, true);
    CAPTURE(allow_cold);
    helix::SafetySettingsManager::instance().set_allow_cold_extrude(allow_cold);
    feed_nozzle(allow_cold ? 25 : 215, allow_cold ? 0 : 215);
    client.clear_gcode_script_history();

    ask(Ask::TileLoad);

    CHECK_FALSE(heater->get().pending());
    CHECK(sent("LOAD_FILAMENT"));
    CHECK_FALSE(sent(kHeatGcode));
}

// A paused print holds its own temperature, and the reload runs at it even for a spool whose
// material names a hotter one. Idle, a nozzle left at the last material's heats to the spool's.
TEST_CASE_METHOD(HeaterFixture, "A runout reload waits for the spool's heat only when idle",
                 "[filament][preheat][heater][runout]") {
    const bool paused = GENERATE(true, false);
    CAPTURE(paused);
    set_print_state(paused ? "paused" : "standby");
    set_spool("PETG");
    feed_nozzle(210, 210);
    client.clear_gcode_script_history();

    ask(Ask::RunoutLoad);

    CHECK(heater->get().pending() == !paused);
    CHECK(sent("LOAD_FILAMENT") == paused);
    if (paused)
        CHECK_FALSE(sent(kHeatGcode));
}

TEST_CASE_METHOD(HeaterFixture, "The load runs after the surface that asked for it is gone",
                 "[filament][preheat][heater][tile]") {
    feed_nozzle(25, 0);
    {
        FilamentSensorWidget closing_tile("filament");
        press_load(closing_tile);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(heater->get().pending());
    }
    feed_nozzle(220, 220);
    CHECK(sent("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(HeaterFixture, "A second tap while heating cancels and turns the heater back off",
                 "[filament][preheat][heater][cancel]") {
    feed_nozzle(25, 0);
    press_load(tile);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater->get().pending());
    client.clear_gcode_script_history();

    press_load(tile);
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(heater->get().pending());
    CHECK(sent(std::string(kHeatGcode) + "0")); // it was off when the user asked

    // Heat arriving later for any other reason runs nothing.
    feed_nozzle(220, 220);
    CHECK_FALSE(sent("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(HeaterFixture, "A preheat that turned the heater on holds it until it ends",
                 "[filament][preheat][heater][sigterm]") {
    feed_nozzle(25, 0);
    REQUIRE_FALSE(helix::CleanupHold::any_held_signal_safe());
    press_load(tile);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater->get().pending());
    REQUIRE(helix::CleanupHold::any_held_signal_safe());
    client.clear_gcode_script_history();

    SECTION("teardown sends the off and drops the op") {
        heater->get().before_disconnect();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(sent(std::string(kHeatGcode) + "0"));
        CHECK_FALSE(heater->get().pending());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
        feed_nozzle(220, 220);
        CHECK_FALSE(sent("LOAD_FILAMENT"));
    }
    SECTION("cancel") {
        REQUIRE(heater->get().cancel());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
    SECTION("the heater is destroyed") {
        heater.reset();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
}

TEST_CASE_METHOD(HeaterFixture, "A preheat on someone else's target holds nothing and leaves it on",
                 "[filament][preheat][heater][sigterm]") {
    feed_nozzle(25, 200);
    press_load(tile);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater->get().pending());
    CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    client.clear_gcode_script_history();

    heater->get().before_disconnect();
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(heater->get().pending());
    CHECK_FALSE(sent(std::string(kHeatGcode) + "0"));
}

TEST_CASE_METHOD(HeaterFixture, "A pending cooldown holds the heater and flushes before disconnect",
                 "[filament][preheat][heater][sigterm]") {
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    heater->get().op_succeeded(heated_ticket());
    drain_all();
    REQUIRE(cd.has_pending_timer());
    REQUIRE(helix::CleanupHold::any_held_signal_safe());
    client.clear_gcode_script_history();

    SECTION("flushed: the off goes out now") {
        // The cooldown reads the app's printer state, so it sees the target there.
        helix::PrinterState& app = get_printer_state();
        app.temperature_state().init_extruders({"extruder"});
        app.update_from_status({{"extruder", {{"target", 220.0}}}});
        cd.flush_before_disconnect();
        drain_all();
        app.update_from_status({{"extruder", {{"target", 0.0}}}});
        CHECK(sent(std::string(kHeatGcode) + "0"));
        CHECK_FALSE(cd.has_pending_timer());
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
    SECTION("flushed while a print holds the machine: the hold ends, nothing is sent") {
        get_printer_state().update_from_status({{"print_stats", {{"state", "printing"}}}});
        drain_all();
        cd.flush_before_disconnect();
        drain_all();
        CHECK_FALSE(sent(std::string(kHeatGcode) + "0"));
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
        get_printer_state().update_from_status({{"print_stats", {{"state", "standby"}}}});
        drain_all();
    }
    SECTION("cancelled") {
        cd.cancel();
        drain_all();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
    SECTION("cancelled for its one heater") {
        cd.cancel("extruder");
        drain_all();
        CHECK_FALSE(helix::CleanupHold::any_held_signal_safe());
    }
}

TEST_CASE_METHOD(HeaterFixture, "Cancelling leaves alone a target someone else had set",
                 "[filament][preheat][heater][cancel]") {
    feed_nozzle(25, 200); // the user's own preheat, still climbing
    press_load(tile);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater->get().pending());
    client.clear_gcode_script_history();

    REQUIRE(heater->get().cancel());
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(sent(std::string(kHeatGcode) + "0"));
}

TEST_CASE_METHOD(HeaterFixture, "A preheat whose target is taken away runs nothing",
                 "[filament][preheat][heater][cancel]") {
    feed_nozzle(25, 0);
    press_load(tile);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater->get().pending());

    feed_nozzle(100, 220); // the target lands
    REQUIRE(heater->get().pending());
    feed_nozzle(100, 0); // and is cleared: the user, a heater fault, a shutdown
    CHECK_FALSE(heater->get().pending());

    feed_nozzle(220, 220);
    CHECK_FALSE(sent("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(HeaterFixture, "A new op cancels the previous op's cooldown",
                 "[filament][preheat][heater][cooldown]") {
    const bool cold = GENERATE(true, false);
    CAPTURE(cold);
    auto& cd = PostOpCooldownManager::instance();
    cd.schedule();
    drain_all();
    REQUIRE(cd.has_pending_timer());

    feed_nozzle(cold ? 25 : 215, cold ? 0 : 215);
    ask(Ask::TileLoad);

    CHECK(heater->get().pending() == cold);
    CHECK(sent("LOAD_FILAMENT") == !cold);
    CHECK_FALSE(cd.has_pending_timer());
}

TEST_CASE_METHOD(HeaterFixture, "A finished op the heater heated for cools down only when idle",
                 "[filament][preheat][heater][cooldown]") {
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");

    const auto ticket = heated_ticket();
    heater->get().op_succeeded(ticket);
    drain_all();
    CHECK(cd.has_pending_timer());
    // Named, so a tool change before it fires cannot redirect it.
    CHECK(cd.pending_heaters() == std::vector<std::string>{"extruder"});

    cd.cancel();
    drain_all();
    REQUIRE_FALSE(cd.has_pending_timer());

    // A paused print resumes at its own temperature.
    const auto paused_ticket = heated_ticket();
    set_print_state("paused");
    heater->get().op_succeeded(paused_ticket);
    drain_all();
    CHECK_FALSE(cd.has_pending_timer());
}

TEST_CASE_METHOD(HeaterFixture, "An op the heater did not heat for is not cooled down",
                 "[filament][preheat][heater][cooldown]") {
    // A hand preheat, or a backend that heats for itself: not ours to turn off.
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    feed_nozzle(215, 215);

    helix::ui::FilamentOpTicket ticket = 0;
    helix::ui::PreheatRequest req;
    req.op = helix::ui::FilamentHeatOp::Extrude;
    req.run = [&ticket](helix::ui::FilamentOpTicket t) { ticket = t; };
    REQUIRE(heater->get().run_after_preheat(std::move(req)) == FilamentOpHeater::Outcome::Ran);
    REQUIRE(ticket != 0);

    heater->get().op_succeeded(ticket);
    drain_all();
    CHECK_FALSE(cd.has_pending_timer());
}

TEST_CASE_METHOD(HeaterFixture, "A preheat waiting when an op finishes takes over its cooldown",
                 "[filament][preheat][heater][cooldown]") {
    // The finished op's heat is still on: the waiting preheat read it as the
    // prior target, and must turn the heater off if it is withdrawn.
    set_print_state("standby");
    const auto ticket = heated_ticket(); // leaves the nozzle at 220/220
    set_spool("PETG");                   // which the next load must climb past
    press_load(tile);
    drain_all();
    REQUIRE(heater->get().pending());

    heater->get().op_succeeded(ticket);
    drain_all();
    client.clear_gcode_script_history();
    REQUIRE(heater->get().cancel());
    drain_all();
    CHECK(sent(std::string(kHeatGcode) + "0"));
}

TEST_CASE_METHOD(HeaterFixture, "A replacement that runs on the replaced heat keeps it, then cools",
                 "[filament][preheat][heater][cooldown]") {
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    set_spool("PETG");
    feed_nozzle(25, 0);
    press_load(tile);
    drain_all();
    REQUIRE(heater->get().pending());
    // A target below the load's wait lands and is reached: not enough for the
    // load, enough for a purge, which runs at the temperature set.
    const auto petg = helix::ui::preheat_material_for_slot(-1);
    REQUIRE(petg.has_value());
    feed_nozzle(petg->temp_c - 10, petg->temp_c - 10);
    REQUIRE(heater->get().pending());
    client.clear_gcode_script_history();

    helix::ui::FilamentRunoutHandler handler(api.get()); // another surface
    helix::ui::FilamentRunoutHandlerTestAccess::dispatch_purge(handler);
    drain_all();
    REQUIRE_FALSE(heater->get().pending());
    REQUIRE(count_starting("PURGE") == 1);
    CHECK_FALSE(sent(std::string(kHeatGcode) + "0")); // not taken away mid-purge

    CHECK(wait_until(
        [&cd]() {
            helix::ui::UpdateQueue::instance().drain_until_empty();
            return cd.has_pending_timer();
        },
        3000));
}

// A fire-and-forget backend op ends when its action feed goes busy and then IDLE. ERROR leaves
// the heat for the recovery.
TEST_CASE_METHOD(HeaterFixture, "A backend op's end on the action feed schedules the cooldown",
                 "[filament][preheat][heater][cooldown]") {
    enum class Step { Watch, WatchUnheated, Loading, Idle, Error, OtherOp, Expire, Ignored };
    using S = Step;
    struct Row {
        const char* name;
        std::vector<Step> steps;
        bool cools; ///< once the last step ran, and never before
    };
    const Row row = GENERATE(values<Row>({
        {"busy, then IDLE", {S::Watch, S::Loading, S::Idle}, true},
        {"busy, then ERROR", {S::Watch, S::Loading, S::Error}, false},
        {"a new request keeps the watch", {S::Watch, S::Loading, S::OtherOp, S::Idle}, true},
        {"past the watch deadline", {S::Watch, S::Expire, S::Loading, S::Idle}, false},
        {"answered without starting", {S::Watch, S::Ignored, S::Loading, S::Idle}, false},
        {"ignored report while running", {S::Watch, S::Loading, S::Ignored, S::Idle}, true},
        {"an unheated ticket", {S::WatchUnheated, S::Loading, S::Idle}, false},
        {"busy from before the dispatch", {S::Loading, S::Watch, S::Idle}, false},
        {"then its own busy", {S::Loading, S::Watch, S::Idle, S::Loading, S::Idle}, true},
    }));
    CAPTURE(row.name);
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    lv_subject_t* action = helix::AmsState::instance().get_ams_action_subject();
    const auto set_action = [action](helix::AmsAction a) {
        lv_subject_set_int(action, static_cast<int>(a));
    };
    set_action(helix::AmsAction::IDLE);
    const auto ticket = heated_ticket();

    for (const Step step : row.steps) {
        CHECK_FALSE(cd.has_pending_timer());
        if (step == S::Watch) {
            heater->get().watch_backend_completion(ticket);
        } else if (step == S::WatchUnheated) {
            heater->get().watch_backend_completion(0);
        } else if (step == S::Loading) {
            set_action(helix::AmsAction::LOADING);
        } else if (step == S::Idle) {
            set_action(helix::AmsAction::IDLE);
        } else if (step == S::Error) {
            set_action(helix::AmsAction::ERROR);
        } else if (step == S::OtherOp) {
            helix::ui::PreheatRequest other;
            other.op = helix::ui::FilamentHeatOp::Extrude;
            other.run = [](helix::ui::FilamentOpTicket) {};
            REQUIRE(heater->get().run_after_preheat(std::move(other)) ==
                    FilamentOpHeater::Outcome::Ran);
        } else if (step == S::Expire) {
            fake_now += FilamentOpHeater::kBackendWatchTimeout + std::chrono::seconds(1);
        } else {
            lv_subject_t* ignored = helix::AmsState::instance().get_ams_operation_ignored_subject();
            lv_subject_set_int(ignored, lv_subject_get_int(ignored) + 1);
        }
        drain_all();
    }
    CHECK(cd.has_pending_timer() == row.cools);
}

// A queued op must not run into a print that started or resumed, and no TARGET=0 goes into a
// running print. A print that ends hands the heater back.
TEST_CASE_METHOD(HeaterFixture, "A print starting, resuming or ending drops the waiting op",
                 "[filament][preheat][heater][print_guard][runout]") {
    struct Row {
        const char* before;
        Ask ask;
        const char* after;
        bool heater_off;
    };
    const Row row = GENERATE(values<Row>({
        {"standby", Ask::TileLoad, "printing", false},
        {"standby", Ask::TilePurge, "printing", false},
        {"paused", Ask::RunoutLoad, "printing", false},
        {"paused", Ask::RunoutUnload, "printing", false},
        {"paused", Ask::RunoutPurge, "printing", false},
        {"paused", Ask::RunoutLoad, "cancelled", true},
    }));
    CAPTURE(row.before, static_cast<int>(row.ask), row.after);
    set_print_state(row.before);
    feed_nozzle(25, 0);
    ask(row.ask);
    REQUIRE(heater->get().pending());
    client.clear_gcode_script_history();

    set_print_state(row.after);
    CHECK_FALSE(heater->get().pending());
    CHECK(sent(std::string(kHeatGcode) + "0") == row.heater_off);

    feed_nozzle(220, 220);
    CHECK(count_starting("LOAD_FILAMENT") == 0);
    CHECK(count_starting("UNLOAD_FILAMENT") == 0);
    CHECK_FALSE(sent("PURGE"));
}

TEST_CASE_METHOD(HeaterFixture, "A reload requested during a pause is not abandoned by the job",
                 "[filament][preheat][heater][print_guard][runout]") {
    set_print_state("paused");
    feed_nozzle(25, 0); // the paused print let the nozzle cool

    helix::ui::FilamentRunoutHandler handler(api.get());
    helix::ui::FilamentRunoutHandlerTestAccess::dispatch_load(handler);
    drain_all();
    REQUIRE(heater->get().pending());

    feed_nozzle(220, 220);
    CHECK(sent("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(HeaterFixture, "A preheat that never completes times out and turns the heat off",
                 "[filament][preheat][heater][timeout]") {
    // A target that landed gets the long limit: the heater may plateau.
    const bool target_lands = GENERATE(false, true);
    CAPTURE(target_lands);
    feed_nozzle(25, 0);
    ask(Ask::TileLoad);
    if (target_lands)
        feed_nozzle(120, 220);
    REQUIRE(heater->get().pending());

    fire_deadline_timer(); // within the window: still waiting
    REQUIRE(heater->get().pending());
    fake_now += FilamentOpHeater::kTargetLandTimeout + std::chrono::seconds(1);
    if (target_lands) {
        fire_deadline_timer();
        REQUIRE(heater->get().pending());
        fake_now += FilamentOpHeater::kPreheatTimeout;
    }
    client.clear_gcode_script_history();
    fire_deadline_timer();
    CHECK_FALSE(heater->get().pending());
    CHECK(sent(std::string(kHeatGcode) + "0")); // the heater was off before the request

    feed_nozzle(220, 220);
    CHECK_FALSE(sent("LOAD_FILAMENT"));
}

TEST_CASE_METHOD(HeaterFixture, "Never runs below the extrusion floor",
                 "[filament][preheat][heater][floor]") {
    // A printer whose min_extrude_temp sits above the default load temperature:
    // the wait is the floor itself, and the margin must not undercut it.
    SafetyLimits limits = api->get_safety_limits();
    limits.min_extrude_temp_celsius = 230.0;
    api->set_safety_limits(limits);
    feed_nozzle(25, 0);
    press_load(tile);
    drain_all();
    REQUIRE(heater->get().pending());

    feed_nozzle(227, 230);
    CHECK(heater->get().pending());
    CHECK_FALSE(sent("LOAD_FILAMENT"));

    feed_nozzle(230, 230);
    CHECK(sent("LOAD_FILAMENT"));
}

// Another surface's op, or another lane, replaces a pending preheat. The runout dialog stays open
// after Load, so a second op from it is refused and the load still runs.
TEST_CASE_METHOD(HeaterFixture, "A second request replaces the pending op or is refused",
                 "[filament][preheat][heater][cancel][runout]") {
    struct Row {
        const char* name;
        bool paused;
        Ask first, second;
        int hot;
        int loads, unloads;     ///< macros run
        std::vector<int> lanes; ///< lanes the filament system loaded
    };
    const Row row = GENERATE(values<Row>({
        {"another surface's op", false, Ask::TileLoad, Ask::RunoutUnload, 220, 0, 1, {}},
        {"another lane", false, Ask::Lane2, Ask::Lane3, 280, 0, 0, {3}},
        {"runout reload over a tile load", true, Ask::TileLoad, Ask::RunoutLoad, 220, 1, 0, {}},
        {"same dialog's purge", true, Ask::RunoutLoad, Ask::RunoutPurge, 220, 1, 0, {}},
    }));
    CAPTURE(row.name);
    if (row.paused)
        set_print_state("paused");
    feed_nozzle(25, 0);
    LoadRecordingBackend* backend = nullptr;
    if (row.first == Ask::Lane2) {
        auto owned = std::make_unique<LoadRecordingBackend>();
        backend = owned.get();
        helix::AmsState::instance().set_backend(std::move(owned));
    }
    ask(row.first);
    REQUIRE(heater->get().pending());
    client.clear_gcode_script_history();

    ask(row.second);
    REQUIRE(heater->get().pending());
    CHECK_FALSE(sent(std::string(kHeatGcode) + "0"));

    feed_nozzle(row.hot, row.hot);
    CHECK(count_starting("LOAD_FILAMENT") == row.loads);
    CHECK(count_starting("UNLOAD_FILAMENT") == row.unloads);
    CHECK_FALSE(sent("PURGE"));
    if (backend)
        CHECK(backend->loads == row.lanes);
}

// Bed drying moves on only once its unload finishes; it must hear that the unload is not coming.
TEST_CASE_METHOD(HeaterFixture, "A surface waiting on the op hears when it will not run",
                 "[filament][preheat][heater][cancel]") {
    enum class How { Withdrawn, Replaced, TimedOut, ReTapped, Refused };
    struct Row {
        const char* name;
        How how;
        int ended;
        bool pending;
        int loads;
    };
    const Row row = GENERATE(values<Row>({
        {"withdrawn", How::Withdrawn, 1, false, 0},
        {"another op replaces it", How::Replaced, 1, true, 1},
        {"timed out", How::TimedOut, 1, false, 0},
        {"re-tap: both requests", How::ReTapped, 2, false, 0},
        {"refused behind a load: only the unload", How::Refused, 1, true, 1},
    }));
    CAPTURE(row.name);
    feed_nozzle(25, 0);
    int ended = 0;
    helix::ui::FilamentOpSurface surface;
    surface.log_tag = "[Test]";
    surface.on_preheat_ended = [&ended]() { ++ended; };
    const auto unload = [&surface]() {
        helix::ui::execute_filament_unload(nullptr, -1, true, surface);
        drain_all();
    };
    if (row.how == How::Refused) {
        helix::ui::execute_filament_load(nullptr, -1, surface);
        drain_all();
    }
    unload();
    REQUIRE(heater->get().pending());

    if (row.how == How::Withdrawn) {
        REQUIRE(heater->get().cancel());
    } else if (row.how == How::Replaced) {
        ask(Ask::TileLoad);
    } else if (row.how == How::TimedOut) {
        fake_now += FilamentOpHeater::kTargetLandTimeout + std::chrono::seconds(1);
        fire_deadline_timer();
    } else if (row.how == How::ReTapped) {
        unload();
    }
    drain_all();
    CHECK(ended == row.ended);
    CHECK(heater->get().pending() == row.pending);

    feed_nozzle(220, 220);
    CHECK(count_starting("LOAD_FILAMENT") == row.loads);
    CHECK(count_starting("UNLOAD_FILAMENT") == 0);
}

TEST_CASE_METHOD(HeaterFixture, "A progress report that starts another op leaves the heater sane",
                 "[filament][preheat][heater]") {
    feed_nozzle(25, 0);
    int first_ran = 0;
    int second_ran = 0;
    helix::ui::PreheatRequest first;
    first.op = helix::ui::FilamentHeatOp::Load;
    first.run = [&first_ran](helix::ui::FilamentOpTicket) { ++first_ran; };
    first.on_progress = [this, &second_ran](const helix::ui::PreheatProgress& p) {
        if (p.phase != helix::ui::PreheatPhase::Reached) {
            return;
        }
        helix::ui::PreheatRequest second;
        second.op = helix::ui::FilamentHeatOp::Purge;
        second.run = [&second_ran](helix::ui::FilamentOpTicket) { ++second_ran; };
        heater->get().run_after_preheat(std::move(second));
    };
    REQUIRE(heater->get().run_after_preheat(std::move(first)) ==
            FilamentOpHeater::Outcome::Heating);

    feed_nozzle(220, 220);
    CHECK(first_ran == 1);
    CHECK(second_ran == 1);
    CHECK_FALSE(heater->get().pending());
}

TEST_CASE_METHOD(HeaterFixture, "A load that waited re-plans against the backend there is now",
                 "[filament][preheat][heater][replan]") {
    // A filament system when the load was asked for; gone by the time the nozzle
    // is hot. The load goes to the LOAD_FILAMENT macro instead of a freed backend.
    feed_nozzle(25, 0);
    auto owned = std::make_unique<LoadRecordingBackend>();
    LoadRecordingBackend* backend = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));

    helix::ui::execute_filament_load(backend, 1, "[Test]");
    drain_all();
    REQUIRE(heater->get().pending());
    REQUIRE(backend->loads.empty());

    helix::AmsState::instance().clear_backends();
    feed_nozzle(220, 220);
    drain_all();
    CHECK(sent("LOAD_FILAMENT"));
}

// With no filament system the sidebar's load is the LOAD_FILAMENT macro. It still runs after the
// AMS panel closes, raising no prompt (it would land on whatever screen is up) and reaching no
// hook into the sidebar.
TEST_CASE_METHOD(HeaterFixture, "A sidebar closed mid-preheat still loads, unprompted",
                 "[filament][preheat][heater][threading]") {
    const bool takes_params = GENERATE(false, true);
    const bool closed = GENERATE(false, true);
    CAPTURE(takes_params, closed);
    nlohmann::json config;
    // LENGTH is a parameter nothing prefills, so a live sidebar has to ask.
    config["gcode_macro LOAD_FILAMENT"]["gcode"] =
        takes_params ? "{% set t = params.TEMP|default(220)|int %}\n"
                       "{% set l = params.LENGTH|default(50)|int %}\nM109 S{t}\nG1 E{l} F300"
                     : "G1 E50 F300";
    helix::MacroParamCache::instance().populate_from_configfile(config, {"LOAD_FILAMENT"});
    int prompts = 0;
    helix::ui::set_filament_param_prompter([&prompts](const std::string&,
                                                      const helix::CachedMacroInfo&,
                                                      const std::map<std::string, std::string>&,
                                                      helix::MacroExecuteCallback on_execute) {
        ++prompts;
        on_execute({});
    });
    feed_nozzle(25, 0);
    set_spool("PETG");
    sidebar_skips();

    auto sidebar = std::make_unique<helix::ui::AmsOperationSidebar>(state);
    sidebar->handle_load_with_preheat(0);
    drain_all();
    REQUIRE(heater->get().pending());
    if (closed)
        sidebar.reset();
    feed_nozzle(280, 280);
    drain_all();

    CHECK(prompts == (takes_params && !closed ? 1 : 0));
    CHECK(sidebar_skips() == 0);
    REQUIRE(count_starting("LOAD_FILAMENT") == 1);
    if (takes_params && closed) {
        // The spool's material, not the macro's own default of 220.
        for (const auto& script : client.gcode_script_history()) {
            if (script.rfind("LOAD_FILAMENT", 0) == 0) {
                CHECK(script.find("TEMP=") != std::string::npos);
                CHECK(script.find("TEMP=220") == std::string::npos);
            }
        }
    }
    helix::ui::set_filament_param_prompter({});
}

TEST_CASE_METHOD(HeaterFixture, "A second surface's unload proceeds, and the first hears it ended",
                 "[filament][preheat][heater][cancel]") {
    // Bed drying asking for an unload while another surface's waits.
    feed_nozzle(25, 0);
    int first_ended = 0;
    int second_ended = 0;
    helix::ui::FilamentOpSurface first;
    first.log_tag = "[First]";
    first.on_preheat_ended = [&first_ended]() { ++first_ended; };
    helix::ui::FilamentOpSurface second;
    second.log_tag = "[Second]";
    second.on_preheat_ended = [&second_ended]() { ++second_ended; };

    helix::ui::execute_filament_unload(nullptr, -1, true, first);
    drain_all();
    helix::ui::execute_filament_unload(nullptr, -1, true, second);
    drain_all();
    CHECK(first_ended == 1);
    REQUIRE(heater->get().pending());

    feed_nozzle(220, 220);
    CHECK(count_starting("UNLOAD_FILAMENT") == 1);
    CHECK(second_ended == 0);
}

TEST_CASE_METHOD(HeaterFixture, "A request that cannot take the heater is told so",
                 "[filament][preheat][heater][cancel]") {
    // The replaced request's surface starts another op from its report; that
    // one holds the heater, and the newcomer is not run.
    feed_nozzle(25, 0);
    int third_ran = 0;
    helix::ui::PreheatRequest first;
    first.op = helix::ui::FilamentHeatOp::Load;
    first.owner = "first";
    first.run = [](helix::ui::FilamentOpTicket) {};
    first.on_progress = [this, &third_ran](const helix::ui::PreheatProgress& p) {
        if (p.phase != helix::ui::PreheatPhase::Cancelled) {
            return;
        }
        helix::ui::PreheatRequest third;
        third.op = helix::ui::FilamentHeatOp::Purge;
        third.run = [&third_ran](helix::ui::FilamentOpTicket) { ++third_ran; };
        heater->get().run_after_preheat(std::move(third));
    };
    REQUIRE(heater->get().run_after_preheat(std::move(first)) ==
            FilamentOpHeater::Outcome::Heating);

    bool second_ran = false;
    helix::ui::PreheatRequest second;
    second.op = helix::ui::FilamentHeatOp::Unload;
    second.owner = "second";
    second.run = [&second_ran](helix::ui::FilamentOpTicket) { second_ran = true; };
    CHECK(heater->get().run_after_preheat(std::move(second)) ==
          FilamentOpHeater::Outcome::Cancelled);
    REQUIRE(heater->get().pending());

    feed_nozzle(220, 220);
    CHECK(third_ran == 1);
    CHECK_FALSE(second_ran);
}

TEST_CASE_METHOD(HeaterFixture, "A replace that skips its preheat takes the heat over, then cools",
                 "[filament][preheat][heater][cancel]") {
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    feed_nozzle(25, 0);
    press_load(tile);
    drain_all();
    REQUIRE(heater->get().pending());
    client.clear_gcode_script_history();

    // The replacing op skips its preheat on the same nozzle: the load's heat is
    // its to cool down after, not to take away while it runs.
    helix::SafetySettingsManager::instance().set_allow_cold_extrude(true);
    helix::ui::FilamentRunoutHandler handler(api.get()); // another surface
    helix::ui::FilamentRunoutHandlerTestAccess::dispatch_unload(handler);
    drain_all();

    CHECK_FALSE(heater->get().pending());
    REQUIRE(sent("UNLOAD_FILAMENT"));
    CHECK_FALSE(sent(std::string(kHeatGcode) + "0"));
    CHECK(wait_until(
        [&cd]() {
            helix::ui::UpdateQueue::instance().drain_until_empty();
            return cd.has_pending_timer();
        },
        3000));
}

TEST_CASE_METHOD(HeaterFixture, "An op on a nozzle owed a cooldown takes the cooldown over",
                 "[filament][preheat][heater][cooldown]") {
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    heater->get().op_succeeded(heated_ticket());
    drain_all();
    REQUIRE(cd.has_pending_timer());

    helix::ui::FilamentOpTicket ticket = 0;
    helix::ui::PreheatRequest req;
    req.op = helix::ui::FilamentHeatOp::Purge;
    req.run = [&ticket](helix::ui::FilamentOpTicket t) { ticket = t; };
    REQUIRE(heater->get().run_after_preheat(std::move(req)) == FilamentOpHeater::Outcome::Ran);
    drain_all();
    CHECK_FALSE(cd.has_pending_timer()); // not mid-op

    heater->get().op_succeeded(ticket);
    drain_all();
    CHECK(cd.has_pending_timer()); // and still owed after
}

TEST_CASE_METHOD(HeaterFixture, "A purge right after a heated load still cools down after",
                 "[filament][preheat][heater][cooldown]") {
    // Load, then purge inside the cooldown delay: the purge takes over the heat
    // the load's cooldown was owed for, and is cooled down after in its place.
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    const auto cooldown_pending = [this, &cd]() {
        return wait_until(
            [&cd]() {
                helix::ui::UpdateQueue::instance().drain_until_empty();
                return cd.has_pending_timer();
            },
            3000);
    };
    feed_nozzle(25, 0);
    press_load(tile);
    drain_all();
    feed_nozzle(220, 220);
    REQUIRE(sent("LOAD_FILAMENT"));
    REQUIRE(cooldown_pending());

    FilamentSensorWidgetTestAccess::dispatch_purge(tile);
    drain_all();
    REQUIRE(count_starting("PURGE") == 1);
    REQUIRE_FALSE(heater->get().pending());
    // Cancelled so it cannot cool the nozzle mid-purge, then owed again after.
    CHECK(cooldown_pending());
}

TEST_CASE_METHOD(HeaterFixture, "An op finishing while a preheat waits schedules no cooldown",
                 "[filament][preheat][heater][cooldown]") {
    auto& cd = PostOpCooldownManager::instance();
    set_print_state("standby");
    const auto ticket = heated_ticket();

    feed_nozzle(25, 0);
    press_load(tile);
    drain_all();
    REQUIRE(heater->get().pending());

    heater->get().op_succeeded(ticket);
    drain_all();
    CHECK_FALSE(cd.has_pending_timer());
}

namespace {

/// Lane 1 feeds tool 1.
class MappedLaneBackend : public LoadRecordingBackend {
  public:
    helix::SlotInfo get_slot_info(int slot_index) const override {
        helix::SlotInfo info = LoadRecordingBackend::get_slot_info(slot_index);
        if (slot_index == 1) {
            info.mapped_tool = 1;
        }
        return info;
    }
};

} // namespace

TEST_CASE_METHOD(HeaterFixture, "A lane on extruder1 heats and cools extruder1, not the active one",
                 "[filament][preheat][heater][multi_extruder]") {
    state.temperature_state().init_extruders({"extruder", "extruder1"});
    helix::PrinterDiscovery hardware;
    hardware.parse_objects(nlohmann::json{"extruder", "extruder1"});
    helix::ToolState::instance().init_tools(hardware);
    REQUIRE(helix::ToolState::instance().extruder_name_for_tool(1) == "extruder1");
    set_print_state("standby");
    state.update_from_status({{"extruder", {{"temperature", 200.0}, {"target", 200.0}}},
                              {"extruder1", {{"temperature", 25.0}, {"target", 0.0}}}});
    drain_all();

    auto owned = std::make_unique<MappedLaneBackend>();
    MappedLaneBackend* backend = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));
    client.clear_gcode_script_history();

    helix::ui::execute_filament_load(backend, 1, "[Test]");
    drain_all();
    REQUIRE(heater->get().pending());
    CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder1 TARGET="));
    CHECK_FALSE(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET="));

    SECTION("it loads once extruder1 is hot, and cools extruder1 after") {
        state.update_from_status({{"extruder1", {{"temperature", 220.0}, {"target", 220.0}}}});
        drain_all();
        REQUIRE(backend->loads == std::vector<int>{1});

        lv_subject_t* action = helix::AmsState::instance().get_ams_action_subject();
        lv_subject_set_int(action, static_cast<int>(helix::AmsAction::LOADING));
        drain_all();
        lv_subject_set_int(action, static_cast<int>(helix::AmsAction::IDLE));
        drain_all();
        auto& cd = PostOpCooldownManager::instance();
        REQUIRE(cd.has_pending_timer());
        CHECK(cd.pending_heaters() == std::vector<std::string>{"extruder1"});

        // Let it fire: extruder1 goes off, extruder keeps the user's target.
        // The cooldown reads the app's printer state, so it sees the targets there.
        helix::PrinterState& app = get_printer_state();
        app.temperature_state().init_extruders({"extruder", "extruder1"});
        app.update_from_status(
            {{"extruder", {{"target", 200.0}}}, {"extruder1", {{"target", 220.0}}}});
        client.clear_gcode_script_history();
        auto* cfg = helix::Config::get_instance();
        const std::string delay_key = cfg->df() + "filament/cooldown_delay_seconds";
        const int prev_delay = cfg->get<int>(delay_key, 120);
        cfg->set<int>(delay_key, 1);
        cd.schedule("extruder1");
        drain_all();
        process_lvgl(1200);
        cfg->set<int>(delay_key, prev_delay);
        app.temperature_state().init_extruders({"extruder"});
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=0"));
        CHECK_FALSE(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"));
    }
    SECTION("a request on the active extruder puts extruder1 back") {
        client.clear_gcode_script_history();
        FilamentSensorWidgetTestAccess::dispatch_purge(tile); // runs on extruder at 200/200
        drain_all();
        CHECK(sent("SET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=0"));
        CHECK_FALSE(sent("SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"));
    }
    SECTION("extruder1 going away mid-preheat abandons it") {
        state.temperature_state().init_extruders({"extruder"});
        fire_deadline_timer();
        CHECK_FALSE(heater->get().pending());
    }

    helix::PrinterDiscovery single;
    single.parse_objects(nlohmann::json{"extruder"});
    helix::ToolState::instance().init_tools(single);
}

namespace {

/// CFS, running, with the action script captured instead of sent.
class CfsCapture : public helix::printer::AmsBackendCfs {
  public:
    CfsCapture() : AmsBackendCfs(nullptr, nullptr) {
        running_ = true;
    }
    bool toolhead_homed() const override {
        return true;
    }
    std::vector<std::string> dispatched;

  private:
    helix::AmsError dispatch_action_script(std::string gcode) override {
        dispatched.push_back(std::move(gcode));
        return helix::AmsErrorHelper::success();
    }
};

} // namespace

TEST_CASE_METHOD(HeaterFixture, "A CFS bypass unload on a cold nozzle preheats first",
                 "[filament][preheat][heater][cfs]") {
    // The bypass unload ends in a raw extruder retract, which Klipper refuses on
    // a cold nozzle: nothing may skip the preheat in front of it.
    feed_nozzle(25, 0);
    auto owned = std::make_unique<CfsCapture>();
    CfsCapture* cfs = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));

    helix::ui::execute_filament_unload(cfs, helix::ui::kExternalSpoolSlot,
                                       /*target_is_loaded=*/true, "[Test]");
    drain_all();

    CHECK(heater->get().pending());
    CHECK(sent(kHeatGcode));
    CHECK(cfs->dispatched.empty());
}

TEST_CASE_METHOD(HeaterFixture, "A request made while printing is not dropped by the pause rule",
                 "[filament][preheat][heater][print_guard]") {
    // Only a pause ending drops a request; one made while the job already runs
    // (or is starting) belongs to that job, which never "leaves" a pause.
    const char* state = GENERATE("printing", "standby");
    CAPTURE(state);
    set_print_state("printing");
    if (std::string(state) == "standby") {
        // Preparing: the host-side start block, with print_stats still standby.
        set_print_state("standby");
        this->state.print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
        drain_all();
    }
    feed_nozzle(25, 0);
    bool ran = false;
    helix::ui::PreheatRequest req;
    req.op = helix::ui::FilamentHeatOp::Extrude;
    req.owner = "printing-test";
    req.run = [&ran](helix::ui::FilamentOpTicket) { ran = true; };
    REQUIRE(heater->get().run_after_preheat(std::move(req)) == FilamentOpHeater::Outcome::Heating);

    feed_nozzle(220, 220);
    CHECK(ran);
    this->state.print_state().set_print_start_state(helix::PrintStartPhase::IDLE, "", 0);
}

TEST_CASE_METHOD(HeaterFixture,
                 "A load or unload asked for on screen counts once; a refused one does not",
                 "[filament][preheat][heater][feature_actions]") {
    using helix::usage::Action;
    using helix::usage::pending;
    feed_nozzle(25, 0);
    auto owned = std::make_unique<LoadRecordingBackend>();
    LoadRecordingBackend* backend = owned.get();
    helix::AmsState::instance().set_backend(std::move(owned));

    const uint32_t loads = pending(Action::FilamentLoadUi);
    const uint32_t unloads = pending(Action::FilamentUnloadUi);
    helix::ui::execute_filament_load(backend, 1, "[Test]");
    drain_all();
    CHECK(pending(Action::FilamentLoadUi) == loads + 1);

    // Nothing loaded: the unload is refused before anything runs.
    helix::ui::execute_filament_unload(backend, 1, /*target_is_loaded=*/false, "[Test]");
    drain_all();
    CHECK(pending(Action::FilamentUnloadUi) == unloads);
    helix::ui::execute_filament_unload(backend, 1, /*target_is_loaded=*/true, "[Test]");
    drain_all();
    CHECK(pending(Action::FilamentUnloadUi) == unloads + 1);
    helix::AmsState::instance().clear_backends();
}
