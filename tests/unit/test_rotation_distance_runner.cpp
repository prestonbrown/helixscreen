// SPDX-License-Identifier: GPL-3.0-or-later

// The rotation distance run against the mock printer: what it sends, and when it stops.

#include "ui_component_keypad.h"
#include "ui_nav_manager.h"
#include "ui_rotation_distance_overlay.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "post_op_cooldown_manager.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "rotation_distance_runner.h"
#include "setting_rules.h"
#include "temperature_controller.h"
#include "test_helpers/mock_client_subclass.h"
#include "test_helpers/scoped_shared_resource.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;
using rotation_distance::EndReason;
using rotation_distance::Stage;
using json = nlohmann::json;

namespace {

/// A loaded backend of the given type.
class TypedMock : public AmsBackendMock {
  public:
    explicit TypedMock(AmsType type) : AmsBackendMock(4), type_(type) {}
    AmsType get_type() const override {
        return type_;
    }

  private:
    AmsType type_;
};

/// Holds each command's replies so a test decides when the printer answers.
class HeldApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;
    void execute_gcode(const std::string& gcode, SuccessCallback on_success, ErrorCallback on_error,
                       uint32_t timeout_ms, bool silent, SuccessCallback on_queued,
                       bool caller_surfaces_errors, bool bypass_busy_gate) override {
        (void)timeout_ms;
        (void)silent;
        (void)on_queued;
        (void)caller_surfaces_errors;
        (void)bypass_busy_gate;
        sent.push_back(gcode);
        if (gcode.find("G1 E") != std::string::npos) {
            reply = on_success;
            fail = on_error;
        } else if (gcode.find(" DISTANCE=") != std::string::npos && on_success) {
            on_success();
        }
    }
    std::vector<std::string> sent;
    SuccessCallback reply;
    ErrorCallback fail;
};

template <class Base> class RunnerFixtureOn : public Base {
  public:
    RunnerFixtureOn() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.temperature_state().init_extruders({"extruder", "extruder1"});
        state.set_klippy_state_sync(KlippyState::READY);
        state.set_printer_connection_state(2, "Connected");
        client.connect("ws://mock/websocket", []() {}, []() {});
        PrinterDiscovery hw;
        hw.parse_extruder_drives({{"extruder",
                                   {{"rotation_distance", 22.68},
                                    {"gear_ratio", json::array({json::array({50.0, 10.0})})},
                                    {"max_extrude_only_distance", 101.0}}}});
        state.set_hardware(hw);
        api = std::make_unique<HeldApi>(client, state);
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());
        controller = std::make_unique<helix_test::ScopedSharedResource<TemperatureController>>(
            std::make_shared<TemperatureController>(state, api.get()));
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();
        PostOpCooldownManager::instance().init();
        drain();
        runner = std::make_unique<RotationDistanceRunner>(state);
    }
    ~RunnerFixtureOn() override {
        runner.reset();
        controller.reset();
        AmsState::instance().clear_backends();
        set_moonraker_api(previous_api_);
        drain();
        client.disconnect();
        api.reset();
    }

    static void drain() {
        UpdateQueue::instance().drain_until_empty();
    }
    void feed(double actual_c, double target_c) {
        state.update_from_status({{"extruder", {{"temperature", actual_c}, {"target", target_c}}}});
        drain();
    }
    [[nodiscard]] RotationDistanceRunner& run() const {
        return run_ ? *run_ : *runner;
    }
    [[nodiscard]] Stage stage() const {
        return run().flow()->stage();
    }
    /// @p another measures one more pass from the result of the last.
    void to_result(double left, bool another = false) {
        to_extruding(another);
        while (stage() == Stage::Extruding) {
            const auto reply = api->reply;
            reply();
            drain();
        }
        REQUIRE(stage() == Stage::Measure);
        run().measured(left);
        REQUIRE(stage() == Stage::Result);
    }
    void to_extruding(bool another = false) {
        if (another) {
            run().again();
        } else {
            REQUIRE(run().start() == RotationDistanceRefusal::Ok);
        }
        const int target = run().flow()->params().target_c;
        feed(25, target);
        feed(target, target);
        REQUIRE(stage() == Stage::Mark);
        run().set_mark(120.0);
        api->sent.clear();
        run().extrude();
        REQUIRE(api->sent.size() == 1);
    }

    helix::testing::ShutdownFirst<helix::testing::MockClientSubclass> client;
    PrinterState state;
    std::unique_ptr<HeldApi> api;
    std::unique_ptr<helix_test::ScopedSharedResource<TemperatureController>> controller;
    std::unique_ptr<RotationDistanceRunner> runner;
    /// The runner under test when the app shares it; else @c runner.
    RotationDistanceRunner* run_ = nullptr;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

using RunnerFixture = RunnerFixtureOn<LVGLTestFixture>;
/// With the XML components, for the keypad.
using RunnerUiFixture = RunnerFixtureOn<LVGLUITestFixture>;

} // namespace

TEST_CASE_METHOD(RunnerFixture, "rotation distance run: refuses what it cannot measure",
                 "[rotation_distance]") {
    REQUIRE(runner->can_start() == RotationDistanceRefusal::Ok);
    SECTION("filament a lane system holds") {
        AmsState::instance().set_backend(std::make_unique<AmsBackendMock>(4));
        REQUIRE(AmsState::instance().get_backend()->is_filament_loaded());
        CHECK(runner->start() == RotationDistanceRefusal::LaneLoaded);
    }
    SECTION("an extruder with no rotation_distance") {
        state.update_from_status({{"toolhead", {{"extruder", "extruder1"}}}});
        drain();
        CHECK(runner->start() == RotationDistanceRefusal::NoDrive);
    }
    SECTION("filament a head-swapping printer feeds from a lane") {
        AmsState::instance().set_backend(std::make_unique<TypedMock>(AmsType::SNAPMAKER));
        CHECK(runner->can_start() == RotationDistanceRefusal::LaneLoaded);
    }
    SECTION("but not a tool changer's mounted tool") {
        AmsState::instance().set_backend(std::make_unique<TypedMock>(AmsType::TOOL_CHANGER));
        REQUIRE(AmsState::instance().lane_seated());
        CHECK(runner->can_start() == RotationDistanceRefusal::Ok);
    }
    SECTION("a print") {
        state.update_from_status({{"print_stats", {{"state", "printing"}}}});
        drain();
        CHECK(runner->start() == RotationDistanceRefusal::JobHoldsMachine);
    }
}

TEST_CASE_METHOD(RunnerFixture, "rotation distance run: another tool stops the extrusion",
                 "[rotation_distance]") {
    to_extruding();
    state.update_from_status({{"toolhead", {{"extruder", "extruder1"}}}});
    drain();
    api->sent.clear();
    REQUIRE(api->reply);
    api->reply();
    drain();
    CHECK(runner->flow()->end_reason() == EndReason::ToolChanged);
    for (const auto& g : api->sent) {
        CHECK(g.find("G1 E") == std::string::npos);
    }
}

TEST_CASE_METHOD(RunnerFixture, "rotation distance run: SIGTERM waits only for a hot nozzle",
                 "[rotation_distance][sigterm]") {
    REQUIRE_FALSE(CleanupHold::any_held_signal_safe());
    to_extruding();
    CHECK(CleanupHold::any_held_signal_safe());
    runner->before_disconnect();
    drain();
    CHECK_FALSE(CleanupHold::any_held_signal_safe());
    CHECK_FALSE(runner->running());
}

TEST_CASE_METHOD(
    RunnerFixture,
    "rotation distance run: a link lost under a command keeps the nozzle to turn off later",
    "[rotation_distance]") {
    to_extruding();
    // The socket's close fails the pending command before the state says disconnected.
    api->fail(MoonrakerError::connection_lost("printer.gcode.script"));
    drain();
    CHECK(runner->flow()->end_reason() == EndReason::Interrupted);
    CHECK(runner->flow()->holds_heater());
    state.set_printer_connection_state(3, "Reconnecting");
    drain();
    CHECK(runner->flow()->holds_heater());
}

TEST_CASE_METHOD(RunnerFixture,
                 "rotation distance run: a script Klipper stopped has its state restored",
                 "[rotation_distance]") {
    to_extruding();
    api->sent.clear();
    api->fail(MoonrakerError::json_rpc_error("printer.gcode.script", "Extrude below minimum temp"));
    drain();
    CHECK(runner->flow()->end_reason() == EndReason::Refused);
    CHECK(std::count(api->sent.begin(), api->sent.end(),
                     "RESTORE_GCODE_STATE NAME=helix_rotation_distance") == 1);
}

TEST_CASE_METHOD(RunnerFixture,
                 "rotation distance setup: the live value stays when the filament is picked",
                 "[rotation_distance]") {
    runner->init_subjects();
    runner->prepare_setup();
    lv_subject_t* now_value = lv_xml_get_subject(nullptr, "rot_dist_now");
    REQUIRE(now_value);
    client.dispatch_method_callback(
        "notify_gcode_response",
        {{"params", {"// Extruder 'extruder' rotation distance set to 22.056000"}}});
    drain();
    const std::string live = lv_subject_get_string(now_value);
    CHECK(live.find("22.056") != std::string::npos);
    runner->select_preset(1);
    CHECK(lv_subject_get_string(now_value) == live);
}

TEST_CASE_METHOD(RunnerFixture,
                 "rotation distance run: another pass that is refused shows the setup page",
                 "[rotation_distance]") {
    runner->init_subjects();
    to_result(23.0);
    state.update_from_status({{"toolhead", {{"extruder", "extruder1"}}}});
    drain();
    runner->again();
    CHECK(runner->flow() == nullptr);
}

TEST_CASE_METHOD(RunnerFixture,
                 "rotation distance run: a save finished after leaving is recorded as saved",
                 "[rotation_distance]") {
    auto& history = calibration::CalibrationHistory::instance();
    history.clear();
    // The save asks the app's own printer state whether Klipper is up.
    get_printer_state().init_subjects(false);
    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    api->set_config_files({{"printer.cfg", "[extruder]\nrotation_distance: 22.68\n"}});
    to_result(23.0);
    runner->save();
    REQUIRE(stage() == Stage::Saving);
    runner->cancel();
    for (int i = 0; i < 40 && !history.entry("rotation_distance"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        drain();
    }
    REQUIRE(history.entry("rotation_distance"));
    CHECK(history.entry("rotation_distance")->values["rotation_distance"] == "22.000");
    history.clear();
}

TEST_CASE_METHOD(RunnerFixture,
                 "rotation distance run: a save is live only on a printer that answered the query",
                 "[rotation_distance]") {
    runner->init_subjects();
    // The save asks the app's own printer state whether Klipper is up.
    get_printer_state().init_subjects(false);
    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    api->set_config_files({{"printer.cfg", "[extruder]\nrotation_distance: 22.68\n"}});
    // An unknown command succeeds with an info line, so its reply proves nothing.
    const bool answers = GENERATE(true, false);
    CAPTURE(answers);
    to_result(23.0);
    client.dispatch_method_callback(
        "notify_gcode_response",
        {{"params",
          {answers ? "// Extruder 'extruder' rotation distance set to 22.680000"
                   : "// Unknown command:\"SET_EXTRUDER_ROTATION_DISTANCE\""}}});
    drain();
    api->sent.clear();
    runner->save();
    for (int i = 0; i < 40 && stage() == Stage::Saving; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        drain();
    }
    REQUIRE(stage() == Stage::Saved);
    const bool sent = std::any_of(api->sent.begin(), api->sent.end(), [](const std::string& g) {
        return g.find(" DISTANCE=") != std::string::npos;
    });
    CHECK(sent == answers);
    CHECK(runner->flow()->save_outcome() == (answers
                                                 ? rotation_distance::SaveOutcome::Applied
                                                 : rotation_distance::SaveOutcome::NextRestart));
    CHECK(runner->flow()->params().drive.rotation_distance ==
          Catch::Approx(answers ? 22.0 : 22.68));
    // The skip button starts another pass here.
    lv_subject_t* skip_hidden = lv_xml_get_subject(nullptr, "rot_dist_skip_hidden");
    REQUIRE(skip_hidden);
    CHECK(lv_subject_get_int(skip_hidden) == (answers ? 0 : 1));
    calibration::CalibrationHistory::instance().clear();
}

TEST_CASE("rotation distance settings: live alone, a restart with the gears",
          "[rotation_distance][settings_apply]") {
    using namespace helix::settings_apply;
    const auto live = rules::rotation_distance("extruder1", 22.0564, /*command_known=*/true);
    CHECK(route_for(live) == Route::Live);
    CHECK(live.section == "extruder1");
    CHECK(live.live_gcode == "SET_EXTRUDER_ROTATION_DISTANCE EXTRUDER=extruder1 DISTANCE=22.056");

    const auto geared = rules::extruder_gearing("extruder", 22.68, "50:17");
    CHECK(route_for(geared) == Route::Restart);
    REQUIRE(geared.edits.size() == 2);
    CHECK(geared.edits[1].value == "50:17");
    // No gearing comments the line out rather than writing an empty value.
    CHECK(rules::extruder_gearing("extruder", 4.6, "").edits[1].type ==
          helix::system::ConfigEdit::Type::REMOVE_KEY);
}

TEST_CASE_METHOD(RunnerUiFixture,
                 "rotation distance screen: a distance typed on the keypad reaches the run",
                 "[rotation_distance]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());
    ui_keypad_init(lv_screen_active());

    std::shared_ptr<RotationDistanceRunner> shared(std::move(runner));
    helix_test::ScopedSharedResource<RotationDistanceRunner> scoped(shared);
    REQUIRE(shared->start() == RotationDistanceRefusal::Ok);
    const int target = shared->flow()->params().target_c;
    feed(25, target);
    feed(target, target);
    REQUIRE(shared->flow()->stage() == Stage::Mark);

    RotationDistanceOverlay overlay;
    overlay.on_activate();
    overlay.enter_distance();
    // The keypad opens on top, so the screen under it is deactivated.
    overlay.on_deactivate(DeactivateReason::NavigateAway);
    process_lvgl(100);
    lv_obj_t* keypad = lv_obj_find_by_name(lv_screen_active(), "keypad_panel");
    REQUIRE(keypad != nullptr);
    for (const char* key : {"btn_1", "btn_2", "btn_0", "btn_dot", "btn_5"}) {
        lv_obj_t* btn = lv_obj_find_by_name(keypad, key);
        REQUIRE(btn != nullptr);
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
    }
    lv_xml_get_event_cb(nullptr, "on_keypad_confirm")(nullptr);
    process_lvgl(600);
    drain();
    CHECK(shared->flow()->mark_mm() == Catch::Approx(120.5));
    NavigationManager::instance().shutdown();
}

TEST_CASE_METHOD(RunnerUiFixture,
                 "rotation distance screen: each result's buttons do what they are for",
                 "[rotation_distance]") {
    runner->init_subjects();
    get_printer_state().init_subjects(false);
    get_printer_state().set_klippy_state_sync(KlippyState::READY);
    api->set_config_files({{"printer.cfg", "[extruder]\nrotation_distance: 22.68\n"}});
    std::shared_ptr<RotationDistanceRunner> shared(std::move(runner));
    helix_test::ScopedSharedResource<RotationDistanceRunner> scoped(shared);
    get_rotation_distance_overlay().register_callbacks();

    struct Case {
        const char* result;
        std::vector<double> left; ///< what each pass measures, the last one shown
        bool no_match;
        Stage skip; ///< the stage a tap leads to; Result where the button is hidden
        Stage primary;
    };
    const auto c = GENERATE(values<Case>({
        {"accurate", {20.0}, false, Stage::Result, Stage::Result},
        {"a trim, too little fed", {23.0}, false, Stage::Heating, Stage::Saving},
        {"a trim, too much fed", {17.0}, false, Stage::Heating, Stage::Saving},
        {"far off once, no gearing fits", {60.0}, true, Stage::Result, Stage::Heating},
        {"far off twice, no gearing fits", {60.0, 61.0}, true, Stage::Saving, Stage::Heating},
    }));
    const bool skip = GENERATE(true, false);
    CAPTURE(c.result, skip);

    run_ = shared.get();
    for (size_t i = 0; i < c.left.size(); ++i) {
        to_result(c.left[i], /*another=*/i > 0);
    }
    if (c.no_match) {
        shared->no_match();
        REQUIRE(shared->flow()->stage() == Stage::Result);
        REQUIRE(shared->flow()->matches().empty());
    }
    const Stage expected = skip ? c.skip : c.primary;
    lv_subject_t* hidden =
        lv_xml_get_subject(nullptr, skip ? "rot_dist_skip_hidden" : "rot_dist_primary_hidden");
    REQUIRE(hidden);
    if (skip) {
        CHECK((lv_subject_get_int(hidden) == 1) == (expected == Stage::Result));
    }
    lv_xml_get_event_cb(nullptr, skip ? "on_rot_dist_skip" : "on_rot_dist_primary")(nullptr);
    CHECK(static_cast<int>(shared->flow()->stage()) == static_cast<int>(expected));
    shared->cancel();
    drain();
    calibration::CalibrationHistory::instance().clear();
}

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "rotation distance drawing: a slow strand is repainted when it moves, not each frame",
    "[rotation_distance]") {
    helix::Subject stage{};
    helix::Subject fed{};
    stage.init_int(static_cast<int>(Stage::Extruding));
    fed.init_int(0);
    lv_xml_register_subject(nullptr, "test_rot_stage", &stage);
    lv_xml_register_subject(nullptr, "test_rot_fed", &fed);
    const char* attrs[] = {"width",          "200",      "height",       "260",  "bind_stage",
                           "test_rot_stage", "bind_fed", "test_rot_fed", nullptr};
    auto* obj = static_cast<lv_obj_t*>(
        lv_xml_create(lv_screen_active(), "rotation_distance_sketch", attrs));
    REQUIRE(obj);
    DisplaySettingsManager::instance().set_animations_enabled(true);
    bool drawn = false;
    int repaints = 0;
    lv_obj_add_event_cb(
        obj, [](lv_event_t* e) { *static_cast<bool*>(lv_event_get_user_data(e)) = true; },
        LV_EVENT_DRAW_MAIN, &drawn);
    process_lvgl(100);
    lv_refr_now(nullptr);
    // 1 mm a second, as the measured extrusion feeds.
    for (int mm = 1; mm <= 5; ++mm) {
        lv_subject_set_int(&fed, mm * 10);
        for (int frame = 0; frame < 30; ++frame) {
            drawn = false;
            process_lvgl(33);
            lv_refr_now(nullptr);
            repaints += drawn ? 1 : 0;
        }
    }
    INFO("repaints in 5 s: " << repaints);
    CHECK(repaints >= 5);  // it still moves smoothly
    CHECK(repaints <= 25); // about two per pixel of travel
    lv_obj_delete(obj);
}
