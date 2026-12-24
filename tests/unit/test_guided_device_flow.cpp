// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_device_section_detail_overlay.h"
#include "ui_guided_device_flow.h"
#include "ui_guided_load_modal.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/device_action_controls.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_mock.h"
#include "ams_cfs_calibration.h"
#include "ams_device_action_value.h"
#include "ams_error.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "filament_macro_profiles.h"
#include "guided_load_flow.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "snapmaker_nozzle_offset.h"
#include "theme_manager.h"

#include <lvgl/lvgl.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Device actions that name a guided flow start it; every other action executes.

using namespace helix;

using helix::printer::DeviceAction;
using helix::printer::DeviceSection;
using helix::ui::get_ams_device_section_detail_overlay;

namespace helix::ui {
class AmsDeviceSectionDetailOverlayTestAccess {
  public:
    static void open_keypad_for(AmsDeviceSectionDetailOverlay& o, const std::string& id) {
        o.keypad_action_id_ = id;
    }
    static void keypad_value(float value) {
        AmsDeviceSectionDetailOverlay::on_keypad_value(value, nullptr);
    }
};
} // namespace helix::ui

namespace {

class CountingMock : public AmsBackendMock, public ICfsCalibration {
  public:
    using AmsBackendMock::AmsBackendMock;
    int cutter_calibrations = 0;
    int belt_tensionings = 0;
    void* capability(helix::TypeTag tag) override {
        return tag == helix::type_tag<ICfsCalibration>() ? static_cast<ICfsCalibration*>(this)
                                                         : AmsBackendMock::capability(tag);
    }
    std::function<void(bool, const std::string&)> cutter_done;
    std::function<void(bool, const std::string&)> belts_done;
    AmsError calibrate_cutter(std::function<void(bool, const std::string&)> done) override {
        cutter_done = std::move(done);
        ++cutter_calibrations;
        return AmsErrorHelper::success();
    }
    AmsError tension_belts(std::function<void(bool, const std::string&)> done) override {
        belts_done = std::move(done);
        ++belt_tensionings;
        return AmsErrorHelper::success();
    }
    AmsError start_chute_calibration(std::function<void()>, ChuteStepFailed,
                                     std::shared_ptr<std::atomic<bool>>) override {
        return AmsErrorHelper::success();
    }
    AmsError jog_chute_x(float) override {
        return AmsErrorHelper::success();
    }
    AmsError jog_chute_y(float) override {
        return AmsErrorHelper::success();
    }
    AmsError save_chute_position(std::function<void()>, ChuteSaveFailed) override {
        return AmsErrorHelper::success();
    }
    AmsError exit_chute_calibration() override {
        return AmsErrorHelper::success();
    }
    bool last_chute_saved_position(double&, double&) const override {
        return false;
    }
    /// "answered" reports its end when the test calls held_done, as a printer
    /// answering later does.
    DeviceActionDone held_done;
    AmsError run_device_action(const std::string& id, const std::any& value,
                               DeviceActionDone done) override {
        if (id == "answered") {
            held_done = std::move(done);
            return AmsErrorHelper::success();
        }
        return AmsBackendMock::run_device_action(id, value, std::move(done));
    }
};

class GuidedFlowFixture : public LVGLUITestFixture {
  public:
    CountingMock* backend = nullptr;

    GuidedFlowFixture() {
        // Startup's built-in registrations are process-wide, so a case run after one
        // that registered them would inherit flows it asserts are absent.
        unregister_test_flows();
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        auto& ams = AmsState::instance();
        ams.deinit_subjects();

        auto owned = std::make_unique<CountingMock>(4);
        backend = owned.get();
        backend->set_operation_delay(0);
        REQUIRE(backend->start().success());
        ams.set_backend(std::move(owned));
        ams.init_subjects(true);
        ams.sync_from_backend();
    }

    ~GuidedFlowFixture() override {
        unregister_test_flows();
        NavigationManager::instance().go_back();
        settle();
        helix::ui::destroy_static_panels();
        settle();
        AmsState::instance().set_backend(nullptr);
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(10);
    }

    /// Build the overlay for a "calibration" section holding @p actions and return the
    /// button named @p id.
    lv_obj_t* open_section_and_find(std::vector<DeviceAction> actions, const char* id) {
        backend->set_device_sections({DeviceSection{"calibration", "Calibration", 0, ""}});
        backend->set_device_actions(std::move(actions));
        auto& overlay = get_ams_device_section_detail_overlay();
        overlay.init_subjects();
        overlay.show(test_screen(), "calibration", "Calibration");
        settle();
        lv_obj_t* btn = lv_obj_find_by_name(overlay.get_root(), id);
        REQUIRE(btn != nullptr);
        return btn;
    }

    static void unregister_test_flows() {
        for (const char* id : {"t", "cfs_cutter", "cfs_purge_chute", "cfs_belt_tension"})
            helix::ui::unregister_guided_device_flow(id);
    }

    /// Build the overlay for a "prefs" section holding @p actions; returns its root.
    lv_obj_t* open_prefs(std::vector<DeviceAction> actions) {
        backend->set_device_sections({DeviceSection{"prefs", "Preferences", 0, ""}});
        backend->set_device_actions(std::move(actions));
        auto& overlay = get_ams_device_section_detail_overlay();
        overlay.init_subjects();
        overlay.show(test_screen(), "prefs", "Preferences");
        settle();
        return overlay.get_root();
    }

    static std::string text_of(lv_obj_t* row, const char* name) {
        lv_obj_t* label = lv_obj_find_by_name(row, name);
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    static DeviceAction button(const char* id, const char* flow) {
        DeviceAction a = DeviceAction::button(id, id, "calibration");
        a.guided_flow = flow;
        return a;
    }

    void click(lv_obj_t* btn) {
        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        settle();
    }

    std::string last_executed() const {
        return backend->get_last_executed_action().first;
    }
};

} // namespace

TEST_CASE_METHOD(GuidedFlowFixture, "a button the printer answers later shows the answer",
                 "[ams][guided-flow][comm_test]") {
    helix::test::ScopedNoticeCapture notices;
    lv_obj_t* btn = open_section_and_find({button("answered", "")}, "answered");
    click(btn);
    REQUIRE(backend->held_done);
    // Nothing is claimed before the printer answers.
    CHECK(notices.all().empty());

    SECTION("a result with a headline shows it, detail included") {
        backend->held_done(AmsError(AmsResult::SUCCESS, "", "Test passed", "Every unit answered."));
        settle();
        REQUIRE(notices.count("Test passed") == 1);
        CHECK(notices.all().back().detail == "Every unit answered.");
    }
    SECTION("a failure shows as an error") {
        backend->held_done(AmsError(AmsResult::NOT_CONNECTED, "", "Test failed", "Unit 2 silent."));
        settle();
        CHECK(notices.count_errors_ending_with("Test failed") == 1);
    }
    SECTION("a plain success says it started") {
        backend->held_done(AmsErrorHelper::success());
        settle();
        CHECK(notices.count("answered started") == 1);
    }
}

TEST_CASE_METHOD(GuidedFlowFixture, "an unregistered guided flow never executes its action",
                 "[ams][guided-flow]") {
    lv_obj_t* btn =
        open_section_and_find({button("calibrate_cutter", "cfs_cutter")}, "calibrate_cutter");

    SECTION("before any registration") {
        click(btn);
        CHECK(last_executed().empty());
        CHECK(backend->cutter_calibrations == 0);
        CHECK(ModalStack::instance().empty());
    }

#if HELIX_HAS_CFS
    SECTION("after registration the confirmation gates the action") {
        helix::ui::register_cfs_device_flows();
        click(btn);
        // A registered CFS flow asks before it moves the printer.
        CHECK(helix::ui::find_guided_device_flow("cfs_cutter") != nullptr);
        CHECK_FALSE(ModalStack::instance().empty());
        CHECK(backend->cutter_calibrations == 0);
        CHECK(last_executed().empty());

        lv_obj_t* confirm = lv_obj_find_by_name(lv_screen_active(), "btn_primary");
        REQUIRE(confirm != nullptr);
        click(confirm);
        CHECK(backend->cutter_calibrations == 1);
    }
#endif
}

#if HELIX_HAS_CFS
TEST_CASE_METHOD(GuidedFlowFixture,
                 "a CFS menu calibration confirms first and is recorded in the history when it "
                 "finishes",
                 "[ams][guided-flow][k2cal][2262]") {
    helix::ui::register_cfs_device_flows();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPI api(client, state);
    // Restores the previous API and history even when a check below throws.
    struct ApiScope {
        helix::IMoonrakerAPI* previous = get_moonraker_api();
        ~ApiScope() {
            helix::calibration::CalibrationHistory::instance().clear();
            set_moonraker_api(previous);
        }
    } api_scope;
    set_moonraker_api(&api);
    auto& history = helix::calibration::CalibrationHistory::instance();
    history.clear();

    lv_obj_t* belts = open_section_and_find(
        {button("tension_belts", "cfs_belt_tension"), button("calibrate_cutter", "cfs_cutter")},
        "tension_belts");
    // Both flows attach the status line; the section shows it once.
    lv_obj_t* actions = lv_obj_find_by_name(get_ams_device_section_detail_overlay().get_root(),
                                            "section_actions_container");
    REQUIRE(actions != nullptr);
    uint32_t lines = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(actions); ++i) {
        lines += lv_obj_find_by_name(lv_obj_get_child(actions, static_cast<int32_t>(i)),
                                     "cfs_cutter_status_line") != nullptr;
    }
    CHECK(lines == 1);

    click(belts);
    CHECK(backend->belt_tensionings == 0);
    click(lv_obj_find_by_name(lv_screen_active(), "btn_primary"));
    CHECK(backend->belt_tensionings == 1);
    CHECK(backend->cutter_calibrations == 0);
    REQUIRE(backend->belts_done);
    // A failed run is not a calibration.
    backend->belts_done(false, "no response");
    CHECK(history.entry("belt_tension") == nullptr);
    backend->belts_done(true, "");
    REQUIRE(history.entry("belt_tension") != nullptr);
    CHECK(history.entry("cutter") == nullptr);

    click(lv_obj_find_by_name(get_ams_device_section_detail_overlay().get_root(),
                              "calibrate_cutter"));
    click(lv_obj_find_by_name(lv_screen_active(), "btn_primary"));
    REQUIRE(backend->cutter_done);
    backend->cutter_done(true, "Found cut position X: 12.5");
    REQUIRE(history.entry("cutter") != nullptr);
    CHECK(history.entry("cutter")->summary.find("12.5") != std::string::npos);
}
#endif

// Controls come from the setting_*_row components and carry every field

TEST_CASE_METHOD(GuidedFlowFixture, "a disabled control is locked, and a toggle says why",
                 "[ams][device-section]") {
    DeviceAction soft = DeviceAction::toggle("unload_t0", "Unload at end", "prefs", false, "",
                                             "Unload this head when a print ends");
    soft.enabled = false;
    soft.disable_reason = "Soft filament is never unloaded";
    DeviceAction slider = DeviceAction::slider("len", "Length", "prefs", 50.0f, 0.0f, 100.0f, "mm");
    slider.enabled = false;
    DeviceAction dropdown =
        DeviceAction::dropdown("mode", "Mode", "prefs", {"Off", "Auto"}, std::string("Auto"));
    dropdown.enabled = false;
    lv_obj_t* root = open_prefs({soft, slider, dropdown});

    lv_obj_t* row = lv_obj_find_by_name(root, "unload_t0");
    REQUIRE(row != nullptr);
    lv_obj_t* sw = helix::test::find_device_action_control(root, "unload_t0", &lv_switch_class);
    REQUIRE(sw != nullptr);
    CHECK(lv_obj_has_state(sw, LV_STATE_DISABLED));
    CHECK(text_of(row, "description") == "Soft filament is never unloaded");
    lv_obj_t* s = helix::test::find_device_action_slider(root, "len");
    REQUIRE(s != nullptr);
    CHECK(lv_obj_has_state(s, LV_STATE_DISABLED));
    lv_obj_t* d = helix::test::find_device_action_control(root, "mode", &lv_dropdown_class);
    REQUIRE(d != nullptr);
    CHECK(lv_obj_has_state(d, LV_STATE_DISABLED));
    CHECK(lv_dropdown_get_selected(d) == 1);
}

// A toggle whose value the printer changes on its own (a driver turning feed
// assist on after a load) follows the backend while the section is open.
TEST_CASE_METHOD(GuidedFlowFixture, "an open section follows the backend's action values",
                 "[ams][device-section][1853]") {
    lv_obj_t* root = open_prefs({DeviceAction::toggle("assist", "Feed Assist", "prefs", false)});
    lv_obj_t* sw = helix::test::find_device_action_control(root, "assist", &lv_switch_class);
    REQUIRE(sw != nullptr);
    REQUIRE_FALSE(lv_obj_has_state(sw, LV_STATE_CHECKED));

    SECTION("a tick with nothing changed keeps the controls") {
        AmsState::instance().bump_data_revision();
        settle();
        CHECK(helix::test::find_device_action_control(root, "assist", &lv_switch_class) == sw);
    }
    SECTION("a new value is shown") {
        backend->set_device_actions({DeviceAction::toggle("assist", "Feed Assist", "prefs", true)});
        AmsState::instance().bump_data_revision();
        settle();
        lv_obj_t* now = helix::test::find_device_action_control(root, "assist", &lv_switch_class);
        REQUIRE(now != nullptr);
        CHECK(lv_obj_has_state(now, LV_STATE_CHECKED));
    }
    SECTION("a switch the backend never confirms goes back") {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
        settle();
        REQUIRE(backend->get_last_executed_action().first == "assist");
        AmsState::instance().bump_data_revision();
        settle();
        lv_obj_t* now = helix::test::find_device_action_control(root, "assist", &lv_switch_class);
        REQUIRE(now != nullptr);
        CHECK_FALSE(lv_obj_has_state(now, LV_STATE_CHECKED));
    }
    SECTION("an action becoming unavailable is locked") {
        DeviceAction off = DeviceAction::toggle("assist", "Feed Assist", "prefs", false);
        off.enabled = false;
        off.disable_reason = "Load filament first";
        backend->set_device_actions({off});
        AmsState::instance().bump_data_revision();
        settle();
        lv_obj_t* now = helix::test::find_device_action_control(root, "assist", &lv_switch_class);
        REQUIRE(now != nullptr);
        CHECK(lv_obj_has_state(now, LV_STATE_DISABLED));
    }
}

TEST_CASE_METHOD(GuidedFlowFixture,
                 "a fractional slider moves in its step and sends the real value",
                 "[ams][device-section]") {
    lv_obj_t* root = open_prefs(
        {DeviceAction::slider("speed_fwd", "Forward Multiplier", "prefs", 1.0f, 0.5f, 2.0f, "x")
             .with_step(0.05f)});
    lv_obj_t* slider = helix::test::find_device_action_slider(root, "speed_fwd");
    REQUIRE(slider != nullptr);
    CHECK(lv_slider_get_min_value(slider) == 10);
    CHECK(lv_slider_get_max_value(slider) == 40);
    CHECK(lv_slider_get_value(slider) == 20);
    lv_obj_t* row = lv_obj_find_by_name(root, "speed_fwd");
    CHECK(text_of(row, "value") == "1.00 x");

    lv_slider_set_value(slider, 30, LV_ANIM_OFF);
    lv_obj_send_event(slider, LV_EVENT_RELEASED, nullptr);
    settle();
    const auto [id, value] = backend->get_last_executed_action();
    CHECK(id == "speed_fwd");
    const auto sent = helix::printer::device_action_number(value);
    REQUIRE(sent.has_value());
    CHECK(*sent == Catch::Approx(1.5));
    CHECK(text_of(row, "value") == "1.50 x");
}

TEST_CASE_METHOD(GuidedFlowFixture, "machine-motion controls grey while a print holds the printer",
                 "[ams][device-section]") {
    helix::test::set_wire_state(state(), PrintJobState::STANDBY);
    lv_obj_t* root = open_prefs(
        {DeviceAction::button("calibrate", "Calibrate", "prefs").with_machine_motion(),
         DeviceAction::toggle("purge", "Enable Purge", "prefs", false).with_machine_motion(),
         DeviceAction::button("load_extruder", "Load Extruder", "prefs").with_machine_motion(true),
         DeviceAction::button("refresh", "Refresh", "prefs")});
    const struct {
        const char* name;
        lv_obj_t* control;
        bool printing, paused; // greyed in that state; never at standby
    } rows[] = {
        {"motion button", lv_obj_find_by_name(root, "calibrate"), true, true},
        {"motion toggle", helix::test::find_device_action_control(root, "purge", &lv_switch_class),
         true, true},
        {"allowed while paused", lv_obj_find_by_name(root, "load_extruder"), true, false},
        {"no motion", lv_obj_find_by_name(root, "refresh"), false, false},
    };
    for (const auto job : {PrintJobState::STANDBY, PrintJobState::PRINTING, PrintJobState::PAUSED,
                           PrintJobState::STANDBY}) {
        helix::test::set_wire_state(state(), job);
        settle();
        for (const auto& row : rows) {
            INFO(row.name << " in state " << static_cast<int>(job));
            REQUIRE(row.control != nullptr);
            const bool greyed = (job == PrintJobState::PRINTING && row.printing) ||
                                (job == PrintJobState::PAUSED && row.paused);
            CHECK(lv_obj_has_state(row.control, LV_STATE_DISABLED) == greyed);
        }
    }
}

TEST_CASE_METHOD(GuidedFlowFixture,
                 "an unavailable machine-motion button stays disabled, says why, and does nothing",
                 "[ams][device-section]") {
    helix::test::set_wire_state(state(), PrintJobState::STANDBY);
    DeviceAction cal = DeviceAction::button("calibrate_encoder", "Calibrate Encoder", "calibration")
                           .with_machine_motion();
    cal.enabled = false;
    cal.disable_reason = "No unit has an encoder";
    lv_obj_t* btn = open_section_and_find({cal}, "calibrate_encoder");
    settle();
    // machine_motion_blocked is 0 here; moves_machine's binding must not clear it.
    CHECK(lv_obj_has_state(btn, LV_STATE_DISABLED));

    lv_obj_t* note = lv_obj_find_by_name(get_ams_device_section_detail_overlay().get_root(),
                                         "calibrate_encoder_reason");
    REQUIRE(note != nullptr);
    CHECK(text_of(note, "note") == "Calibrate Encoder: No unit has an encoder");

    click(btn);
    CHECK(last_executed().empty());
}

TEST_CASE_METHOD(GuidedFlowFixture, "a keypad value is sent only while its action is available",
                 "[ams][device-section]") {
    using helix::ui::AmsDeviceSectionDetailOverlayTestAccess;
    DeviceAction len = DeviceAction::slider("len", "Length", "prefs", 50.0f, 0.0f, 100.0f, "mm");
    open_prefs({len});
    auto& overlay = get_ams_device_section_detail_overlay();
    AmsDeviceSectionDetailOverlayTestAccess::open_keypad_for(overlay, "len");
    std::string expected = "len";
    SECTION("disabled while the keypad is up: the section rebuilds and nothing is sent") {
        len.enabled = false;
        len.disable_reason = "Loading configuration...";
        backend->set_device_actions({len});
        overlay.refresh();
        settle();
        expected.clear();
    }
    AmsDeviceSectionDetailOverlayTestAccess::keypad_value(42.0f);
    settle();
    CHECK(last_executed() == expected);
}

TEST_CASE_METHOD(GuidedFlowFixture, "a dropdown with no value it lists shows a placeholder",
                 "[ams][device-section]") {
    DeviceAction unknown =
        DeviceAction::dropdown("speed", "Speed", "prefs", {"Stealth", "Normal"}, std::any{});
    DeviceAction unmatched = DeviceAction::dropdown(
        "other", "Other", "prefs", {"Stealth", "Normal"}, std::string("ludicrous"));
    DeviceAction known = DeviceAction::dropdown("known", "Known", "prefs", {"Stealth", "Normal"},
                                                std::string("Stealth"));
    lv_obj_t* root = open_prefs({unknown, unmatched, known});

    for (const char* id : {"speed", "other"}) {
        INFO(id);
        lv_obj_t* d = helix::test::find_device_action_control(root, id, &lv_dropdown_class);
        REQUIRE(d != nullptr);
        REQUIRE(lv_dropdown_get_text(d) != nullptr);
        CHECK(std::string(lv_dropdown_get_text(d)) == "-");
    }
    lv_obj_t* k = helix::test::find_device_action_control(root, "known", &lv_dropdown_class);
    REQUIRE(k != nullptr);
    CHECK(lv_dropdown_get_text(k) == nullptr);
    CHECK(lv_dropdown_get_selected(k) == 0);

    // Picking the first option, which the placeholder had hidden, sends it and shows it.
    lv_obj_t* d = helix::test::find_device_action_control(root, "speed", &lv_dropdown_class);
    lv_dropdown_set_selected(d, 0);
    lv_obj_send_event(d, LV_EVENT_VALUE_CHANGED, nullptr);
    settle();
    CHECK(lv_dropdown_get_text(d) == nullptr);
    CHECK(last_executed() == "speed");
}

// The stock load wizards and the flow that walks them.

using helix::GuidedLoadFlow;
using helix::GuidedLoadStage;
using helix::filament_macros::guided_load;

using helix::filament_macros::GuidedLoad;

namespace {

GuidedLoad steps() {
    auto g = guided_load("M604", {{"S", "230"}});
    REQUIRE(g.has_value());
    return *g;
}

} // namespace

TEST_CASE("guided_load: QIDI's M604 is a wizard, rendered for the temperature", "[guided_load]") {
    const GuidedLoad g = steps();
    CHECK(g.waiting_object == "print_stats_manager");
    CHECK(g.waiting_field == "sub_status");
    CHECK(g.waiting_value == "push_filamenting");
    CHECK(g.feed == "SET_PRINT_SUB_STATUS SUB_STATUS=bit_filamenting\nM604 T1 S230");
    CHECK(g.retry == "M604 T1 S230");
    CHECK(g.flush == "M604 T2 S230");
    CHECK(g.release == "SET_PRINT_MAIN_STATUS MAIN_STATUS=ready");
    CHECK(g.cleanup == "M104 S0\nENABLE_ALL_SENSOR");
}

TEST_CASE("guided_load: M604 takes its own temperature, in any case, or its default",
          "[guided_load]") {
    CHECK_FALSE(guided_load("LOAD_FILAMENT", {}).has_value());
    CHECK_FALSE(guided_load("M603", {}).has_value());
    CHECK_FALSE(guided_load("", {}).has_value());
    const struct {
        const char* name;
        std::map<std::string, std::string> sent;
        const char* retry;
    } rows[] = {
        {"nothing sent", {}, "M604 T1 S250"},
        {"its parameter, in any case", {{"s", "215"}}, "M604 T1 S215"},
        {"another macro's parameter",
         {{"EXTRUDER_TEMP", "215"}, {"NOZZLE_TEMP", "215"}},
         "M604 T1 S250"},
        {"unreadable", {{"S", "hot"}}, "M604 T1 S250"},
        {"zero", {{"S", "0"}}, "M604 T1 S250"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto g = guided_load("m604", {row.sent.begin(), row.sent.end()});
        REQUIRE(g.has_value());
        CHECK(g->retry == row.retry);
    }
}

TEST_CASE("GuidedLoadFlow: a waiting printer walks from the push to Finished", "[guided_load]") {
    GuidedLoadFlow flow(steps(), /*waits_for_push=*/true);
    REQUIRE(flow.stage() == GuidedLoadStage::AwaitPush);
    CHECK(flow.command_finished(true).empty()); // nothing in flight
    CHECK(flow.stage() == GuidedLoadStage::AwaitPush);

    CHECK(flow.filament_detected() == steps().feed);
    CHECK(flow.stage() == GuidedLoadStage::Feeding);
    // A second edge or a tap while the bite runs must not stack a second feed.
    CHECK(flow.filament_detected().empty());
    CHECK(flow.extrude().empty());
    CHECK(flow.done().empty());

    CHECK(flow.command_finished(true).empty());
    CHECK(flow.stage() == GuidedLoadStage::ConfirmOutput);
    CHECK(flow.filament_detected().empty());
    CHECK(flow.stage() == GuidedLoadStage::ConfirmOutput);
    CHECK(flow.extrude() == steps().retry);
    CHECK(flow.stage() == GuidedLoadStage::Feeding);
    CHECK(flow.command_finished(true).empty());

    CHECK(flow.done() == steps().flush + "\n" + steps().cleanup);
    CHECK(flow.stage() == GuidedLoadStage::Finishing);
    CHECK(flow.command_finished(true).empty());
    CHECK(flow.stage() == GuidedLoadStage::Finished);
    CHECK(flow.ended());
    CHECK(flow.cancel().empty());
    CHECK(flow.extrude().empty());
    CHECK(flow.command_finished(false).empty());

    // The same push step by tap, and a cancel while the flush is still running releases.
    GuidedLoadFlow tapped(steps(), true);
    CHECK(tapped.extrude() == steps().feed);
    (void)tapped.command_finished(true);
    (void)tapped.done();
    CHECK(tapped.cancel() == steps().release + "\n" + steps().cleanup);
}

using helix::ui::GuidedLoadModal;

TEST_CASE("GuidedLoadModal: never opens while a print job holds the machine", "[guided_load]") {
    CHECK(GuidedLoadModal::opens_during(PrintState::Idle));
    CHECK(GuidedLoadModal::opens_during(PrintState::Complete));
    CHECK(GuidedLoadModal::opens_during(PrintState::Cancelled));
    CHECK(GuidedLoadModal::opens_during(PrintState::Error));
    // Paused is the runout-recovery case: its buttons are motion-gated there,
    // and every ending would cool the nozzle under the paused job.
    CHECK_FALSE(GuidedLoadModal::opens_during(PrintState::Paused));
    CHECK_FALSE(GuidedLoadModal::opens_during(PrintState::Printing));
    CHECK_FALSE(GuidedLoadModal::opens_during(PrintState::Preparing));
}
