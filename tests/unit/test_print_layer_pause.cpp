// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_print_layer_pause.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "../test_helpers/print_control_buttons_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "gcode_error_router.h"
#include "gcode_pause_scan.h"
#include "layer_pause.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_control_buttons.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "system_settings_manager.h"

#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::layer_pause_status_text;
using nlohmann::json;

// PrinterPrintState's per-print layer-pause state (#1703).
//
// The rules live in helix::layer_pause (test_layer_tracking.cpp). These pin the
// wiring: which status fields feed it, what a new print clears, and what the
// two subjects the UI binds to say.

using A = helix::layer_pause::Availability;

namespace {

constexpr const char* kStateObject = "gcode_macro SET_PRINT_STATS_INFO";

struct LayerPauseFixture : public LVGLTestFixture {
    LayerPauseFixture() {
        state_.init_subjects(false);
    }
    ~LayerPauseFixture() override {
        state_.deinit_subjects();
    }

    void printing(int current, int total) {
        state_.update_from_status(
            {{"print_stats",
              {{"filename", "a.gcode"},
               {"state", "printing"},
               {"info", {{"current_layer", current}, {"total_layer", total}}}}}});
    }

    A availability() {
        return static_cast<A>(
            lv_subject_get_int(state_.print_state().get_layer_pause_availability_subject()));
    }
    int pending() {
        return lv_subject_get_int(state_.print_state().get_layer_pause_layer_subject());
    }

    PrinterState state_;
};

} // namespace

TEST_CASE_METHOD(LayerPauseFixture, "Layer pause: availability follows print and slicer layers",
                 "[layer_pause][print_state]") {
    CHECK(availability() == A::Hidden);

    SECTION("a print with no slicer layers gives a reason; virtual_sdcard's do not count") {
        state_.update_from_status(
            {{"print_stats", {{"filename", "a.gcode"}, {"state", "printing"}}}});
        CHECK(availability() == A::NoLayerData);
        state_.update_from_status(
            {{"virtual_sdcard", {{"layer", 4}, {"layer_count", 50}, {"is_active", true}}}});
        CHECK(availability() == A::NoLayerData);
    }
    SECTION("slicer layers make it ready, until the last layer") {
        printing(3, 10);
        CHECK(availability() == A::Ready);
        printing(10, 10);
        CHECK(availability() == A::LastLayer);
    }
    SECTION("only print_stats.info layers count against the macros") {
        printing(3, 10);
        // The gcode echo numbers its own way: it moves the displayed layer only.
        state_.print_state().set_print_layer_current(50);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(lv_subject_get_int(state_.print_state().get_print_layer_current_subject()) == 50);
        CHECK(state_.print_state().slicer_current_layer() == 3);
        CHECK(state_.print_state().slicer_total_layers() == 10);
        CHECK(availability() == A::Ready);
        state_.print_state().note_layer_pause_next_layer(true);
        CHECK(pending() == 4);
    }
    SECTION("paused still counts as a running print") {
        printing(3, 10);
        state_.update_from_status({{"print_stats", {{"state", "paused"}}}});
        CHECK(availability() == A::Ready);
    }
    SECTION("the print ending hides it and drops what was pending") {
        printing(3, 10);
        state_.print_state().note_layer_pause_at_layer(7);
        CHECK(pending() == 7);
        state_.update_from_status({{"print_stats", {{"state", "complete"}}}});
        CHECK(availability() == A::Hidden);
        CHECK(pending() == 0);
    }
}

TEST_CASE_METHOD(LayerPauseFixture, "Layer pause: without read-back, what was sent stands in",
                 "[layer_pause][print_state]") {
    printing(3, 10);

    SECTION("next layer is the layer after the current one, until it is reached") {
        state_.print_state().note_layer_pause_next_layer(true);
        CHECK(pending() == 4);
        printing(4, 10);
        CHECK(pending() == 0);
    }
    SECTION("a chosen layer stays pending until reached") {
        state_.print_state().note_layer_pause_at_layer(6);
        printing(5, 10);
        CHECK(pending() == 6);
        printing(6, 10);
        CHECK(pending() == 0);
    }
    SECTION("pausing at the sent layer clears it") {
        state_.print_state().note_layer_pause_at_layer(4);
        REQUIRE(pending() == 4);
        // The macro pauses before the layer-4 report goes through.
        state_.update_from_status({{"print_stats", {{"state", "paused"}}}});
        CHECK(pending() == 0);
        // A schedule made while already paused survives the rest of the pause.
        state_.print_state().note_layer_pause_at_layer(5);
        state_.update_from_status({{"print_stats", {{"state", "paused"}}}});
        CHECK(pending() == 5);
    }
    SECTION("cancel clears") {
        state_.print_state().note_layer_pause_at_layer(6);
        state_.print_state().note_layer_pause_at_layer(0);
        CHECK(pending() == 0);
    }
    SECTION("a new print forgets the schedule and the slicer flag") {
        state_.print_state().note_layer_pause_at_layer(6);
        state_.print_state().reset_for_new_print();
        CHECK(pending() == 0);
        CHECK_FALSE(state_.print_state().slicer_reports_layers());
    }
}

TEST_CASE_METHOD(LayerPauseFixture, "Layer pause: discovery publishes the capability and read-back",
                 "[layer_pause][print_state]") {
    auto capability = [this] {
        return lv_subject_get_int(
            state_.capabilities_state().subject(helix::Capability::HasLayerPause));
    };
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"print_stats", "gcode_macro SET_PAUSE_NEXT_LAYER",
                                  "gcode_macro SET_PAUSE_AT_LAYER", kStateObject}));
    state_.set_hardware(hw);
    CHECK(capability() == 1);

    // The state object discovery named is the one read back.
    printing(3, 10);
    state_.update_from_status(
        {{kStateObject, {{"pause_at_layer", {{"enable", true}, {"layer", 8}}}}}});
    CHECK(pending() == 8);

    PrinterDiscovery plain;
    plain.parse_objects(json::array({"print_stats", "gcode_macro PAUSE"}));
    state_.set_hardware(plain);
    CHECK(capability() == 0);
}

TEST_CASE_METHOD(LayerPauseFixture, "Layer pause: a new state object forgets the schedule",
                 "[layer_pause][print_state]") {
    state_.print_state().set_layer_pause_state_object(kStateObject);
    printing(3, 10);
    state_.update_from_status(
        {{kStateObject, {{"pause_at_layer", {{"enable", true}, {"layer", 7}}}}}});
    REQUIRE(pending() == 7);

    SECTION("the same name (a reconnect or printer switch) or a different one") {
        const char* name = GENERATE(kStateObject, "gcode_macro Set_Print_Stats_Info");
        state_.print_state().set_layer_pause_state_object(name);
        CHECK(pending() == 0);
        CHECK_FALSE(state_.print_state().get_layer_pause_schedule().any());
    }
    SECTION("what was sent is forgotten too") {
        state_.print_state().set_layer_pause_state_object("");
        state_.print_state().note_layer_pause_at_layer(9);
        REQUIRE(pending() == 9);
        state_.print_state().set_layer_pause_state_object("");
        CHECK(pending() == 0);
    }
}

TEST_CASE_METHOD(LayerPauseFixture,
                 "Layer pause: file_may_report_layer judges by this print's scan",
                 "[layer_pause][print_state]") {
    printing(3, 10);
    CHECK(state_.print_state().file_may_report_layer(42)); // no scan: nothing to judge by
    auto scan = std::make_shared<const helix::gcode::PauseScanResult>(
        helix::gcode::PauseScanResult{{}, {{4, 0.4f, 0.4f}, {6, 0.6f, 0.6f}}, {}});
    state_.print_state().set_pause_scan(scan, "a.gcode");
    CHECK(state_.print_state().file_may_report_layer(6));
    CHECK_FALSE(state_.print_state().file_may_report_layer(5));
    state_.print_state().set_pause_scan(scan, "other.gcode");
    CHECK(state_.print_state().file_may_report_layer(5)); // not this print's scan
}

// The Pause at Layer modal's status line and commands (#1703).
//
// Every case runs with beta features off: pausing at a layer needs none
// (prestonbrown/helixscreen#1736).

namespace {

/// Records every gcode send and answers none of them.
struct RecordingAPI : public MoonrakerAPIMock {
    using MoonrakerAPIMock::MoonrakerAPIMock;

    void execute_gcode(const std::string& gcode, IMoonrakerAPI::SuccessCallback,
                       IMoonrakerAPI::ErrorCallback, uint32_t = 0, bool = false,
                       IMoonrakerAPI::SuccessCallback = nullptr, bool = true,
                       bool = false) override {
        sent.push_back(gcode);
    }

    std::vector<std::string> sent;
};

/// Sets /beta_features for one test and puts the previous value back.
class ScopedBeta {
  public:
    explicit ScopedBeta(bool on) : config_(helix::Config::get_instance()) {
        REQUIRE(config_ != nullptr);
        prev_ = config_->get<bool>("/beta_features", false);
        config_->set<bool>("/beta_features", on);
    }
    ~ScopedBeta() {
        config_->set<bool>("/beta_features", prev_);
    }

  private:
    helix::Config* config_;
    bool prev_{false};
};

class LayerPauseControlsFixture : public LVGLTestFixture {
  public:
    ScopedBeta beta_off{false};

    LayerPauseControlsFixture()
        : client(MoonrakerClientMock::PrinterType::VORON_24), api(client, state) {
        state.init_subjects(false);
        controls.init_subjects(state);
        controls.set_api(&api);
        // A running print with slicer layers and a pause already scheduled,
        // so every action has something to act on.
        state.update_from_status({{"print_stats",
                                   {{"filename", "a.gcode"},
                                    {"state", "printing"},
                                    {"info", {{"current_layer", 3}, {"total_layer", 10}}}}}});
        state.print_state().note_layer_pause_at_layer(7);
    }

    ~LayerPauseControlsFixture() override {
        ModalStack::instance().clear();
        controls.deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
        state.deinit_subjects();
    }

    MoonrakerClientMock client;
    helix::PrinterState state;
    RecordingAPI api;
    helix::ui::PrintLayerPauseControls controls;
};

} // namespace

TEST_CASE_METHOD(LayerPauseControlsFixture,
                 "Layer pause controls: with beta features off each command sends",
                 "[layer_pause][ui]") {
    REQUIRE_FALSE(helix::Config::get_instance()->is_beta_features_enabled());
    controls.schedule_next_layer();
    controls.schedule_at_layer(8);
    controls.cancel_pending();
    REQUIRE(api.sent.size() == 3);
    CHECK(api.sent[0] == "SET_PAUSE_NEXT_LAYER ENABLE=1");
    CHECK(api.sent[1] == "SET_PAUSE_AT_LAYER ENABLE=1 LAYER=8");
    CHECK(api.sent[2] == "SET_PAUSE_AT_LAYER ENABLE=0");
}

TEST_CASE_METHOD(LayerPauseControlsFixture,
                 "Layer pause controls: a layer the file never reports is refused",
                 "[layer_pause][ui]") {
    state.print_state().set_pause_scan(
        std::make_shared<const helix::gcode::PauseScanResult>(
            helix::gcode::PauseScanResult{{}, {{4, 0.4f, 0.4f}, {6, 0.6f, 0.6f}}, {}}),
        "a.gcode");
    controls.schedule_at_layer(5);
    CHECK(api.sent.empty());
    controls.schedule_at_layer(6);
    REQUIRE(api.sent.size() == 1);
    CHECK(api.sent[0] == "SET_PAUSE_AT_LAYER ENABLE=1 LAYER=6");
}

TEST_CASE_METHOD(LayerPauseControlsFixture,
                 "Layer pause controls: a pause never reached is disarmed at print end",
                 "[layer_pause][ui]") {
    const char* end_state = GENERATE("complete", "cancelled", "error");
    CAPTURE(end_state);
    state.update_from_status({{"print_stats", {{"state", end_state}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(api.sent.empty()); // a print nobody armed sends nothing at its end
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    helix::ui::UpdateQueue::instance().drain();
    controls.schedule_at_layer(9);
    REQUIRE(api.sent.size() == 1);
    state.update_from_status({{"print_stats", {{"state", end_state}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(api.sent.size() == 3);
    CHECK(api.sent[1] == "SET_PAUSE_NEXT_LAYER ENABLE=0");
    CHECK(api.sent[2] == "SET_PAUSE_AT_LAYER ENABLE=0");

    // Only once, and only for a print this screen armed.
    state.update_from_status({{"print_stats", {{"state", "standby"}}}});
    state.update_from_status({{"print_stats", {{"state", end_state}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(api.sent.size() == 3);
}

using ButtonsAccess = helix::ui::PrintControlButtonsTestAccess;

namespace {

struct ControlButtonsFixture : LVGLTestFixture {
    ControlButtonsFixture() {
        // Tear the controller down FIRST: its observer is registered on the
        // print_state_enum subject. PrinterStateTestAccess::reset() deinits that
        // subject (freeing its observers in LVGL); resetting the controller
        // observer afterwards would lv_observer_delete() a freed observer (UAF
        // across sequential test cases, the singleton persists).
        ButtonsAccess::reset();

        // Fresh PrinterState subjects so print_state_enum is valid to observe.
        helix::PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);

        helix::ui::PrintControlButtons::instance().init_subjects();
    }
};

std::string read_str(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}
void set_print_state(helix::PrintJobState s) {
    lv_subject_set_int(get_printer_state().print_state().get_print_state_enum_subject(),
                       static_cast<int>(s));
    // observe<int> defers via queue_update, drain so the controller reacts.
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE_METHOD(ControlButtonsFixture, "klipper error also releases a pending pause",
                 "[print_control][slow]") {
    using helix::ui::PendingAction;
    using helix::ui::PrintControlButtons;

    set_print_state(helix::PrintJobState::PRINTING);
    ButtonsAccess::set_pending(PendingAction::Pausing);
    REQUIRE(read_str("print_control_primary_label") == "Pausing...");

    PrintControlButtons::instance().notify_printer_error("Move out of range");

    REQUIRE(ButtonsAccess::pending() == PendingAction::None);
    REQUIRE(read_str("print_control_primary_label") == "Pause");
}
