// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What the Filament Sensor tile's tap modal wires, per print state. A row the XML shows must be
// wired: an unwired button hides the dialog and does nothing else.

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_sensor_widget_test_access.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/filament_sensor_widget.h"
#include "standard_macros.h"
#include "system/telemetry_manager.h"

#include <lvgl.h>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::FilamentSensorWidget;
using helix::FilamentSensorWidgetTestAccess;

namespace {

class TapModalFixture : public LVGLUITestFixture {
  public:
    TapModalFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        // READY, or MoonrakerAPI refuses every gcode with "Klipper is halted"
        // and each dispatch assertion below fails for a reason unrelated to it.
        state().set_klippy_state_sync(helix::KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        mock_api = std::make_unique<MoonrakerAPI>(mock_client, state());

        previous_api_ = get_moonraker_api();
        set_moonraker_api(mock_api.get());

        // No AMS backend: the tile is only ever shown on printers without one,
        // and it keeps the dispatches on the macro/raw-gcode tiers where the
        // mock's gcode history can see them.
        helix::AmsState::instance().clear_backends();

        // The sensor roles the tile mirrors, published as in the app.
        helix::FilamentSensorManager::instance().init_subjects();
        widget.attach(test_screen(), test_screen());
    }

    ~TapModalFixture() override {
        widget.detach();
        set_moonraker_api(previous_api_);
        StandardMacros::instance().reset();
        helix::AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        mock_api.reset();
    }

    void set_print_state(helix::PrintJobState s) {
        lv_subject_set_int(state().print_state().get_print_state_enum_subject(),
                           static_cast<int>(s));
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Give StandardMacros a real CANCEL_PRINT to resolve, so the Cancel path
    /// reaches a dispatch rather than refusing on an empty slot.
    void configure_cancel_macro() {
        helix::PrinterDiscovery hardware;
        nlohmann::json objects = {"extruder", "gcode_macro CANCEL_PRINT"};
        hardware.parse_objects(objects);
        StandardMacros::instance().reset();
        StandardMacros::instance().init(hardware);
        REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::Cancel).is_empty());
    }

    [[nodiscard]] bool gcode_sent_containing(const std::string& needle) const {
        for (const auto& script : mock_client.gcode_script_history()) {
            if (script.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    RunoutGuidanceModal& modal() {
        return FilamentSensorWidgetTestAccess::tap_modal(widget);
    }
    void show_tap_modal(bool status_only) {
        FilamentSensorWidgetTestAccess::show_tap_modal(widget, status_only);
    }

    MoonrakerClientMock mock_client;
    std::unique_ptr<MoonrakerAPI> mock_api;
    FilamentSensorWidget widget{"filament"};

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(TapModalFixture, "Paused tap modal wires its paused row, and detach closes it",
                 "[filament][widget_tap][wiring]") {
    set_print_state(helix::PrintJobState::PAUSED);
    show_tap_modal(/*status_only=*/false);

    REQUIRE(modal().is_visible());
    lv_obj_t* dialog = modal().dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* resume = lv_obj_find_by_name(dialog, "btn_resume");
    REQUIRE(resume != nullptr);
    REQUIRE(lv_obj_find_by_name(dialog, "btn_cancel_print") != nullptr);
    // The XML really shows this row while paused, and its buttons are wired.
    for (lv_obj_t* o = resume; o != dialog; o = lv_obj_get_parent(o)) {
        CHECK_FALSE(lv_obj_is_hidden(o));
    }
    CHECK(modal().has_resume_handler());
    CHECK(modal().has_cancel_print_handler());

    // A grid rebuild invalidates every token the dialog holds; left open, its buttons no-op.
    widget.detach();
    CHECK_FALSE(modal().is_visible());
}

TEST_CASE_METHOD(TapModalFixture,
                 "Cancel Print dispatches nothing until the confirmation is accepted",
                 "[filament][widget_tap][wiring]") {
    configure_cancel_macro();
    set_print_state(helix::PrintJobState::PAUSED);
    show_tap_modal(/*status_only=*/false);
    const uint32_t cancels_before = TelemetryManager::instance().print_cancels_requested();
    lv_obj_t* guidance = modal().dialog();
    REQUIRE(guidance != nullptr);
    const auto press = [](lv_obj_t* from, const char* name) {
        lv_obj_t* button = lv_obj_find_by_name(from, name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    };
    const auto let_exit_finish = [this] {
        process_lvgl(600);
        helix::ui::UpdateQueue::instance().drain();
    };

    press(guidance, "btn_cancel_print");
    // The press alone reaches the printer with nothing, and the dialog stays under a second one.
    CHECK_FALSE(gcode_sent_containing("CANCEL_PRINT"));
    CHECK(modal().is_visible());
    CHECK(modal().dialog() == guidance);
    lv_obj_t* confirm = Modal::get_top();
    REQUIRE(confirm != nullptr);
    REQUIRE(confirm != guidance);

    SECTION("declining returns to a working guidance dialog") {
        press(confirm, "btn_secondary");
        let_exit_finish();
        CHECK_FALSE(gcode_sent_containing("CANCEL_PRINT"));
        CHECK(modal().is_visible());
        REQUIRE(Modal::get_top() == guidance);
        CHECK(modal().has_load_filament_handler());
        CHECK(modal().has_resume_handler());
        CHECK(modal().has_cancel_print_handler());
        press(guidance, "btn_purge");
        CHECK(gcode_sent_containing("G1 E50")); // the purge fallback: no PURGE macro configured
    }
    SECTION("accepting sends it, counts it and closes both") {
        press(confirm, "btn_primary");
        CHECK(gcode_sent_containing("CANCEL_PRINT"));
        CHECK(TelemetryManager::instance().print_cancels_requested() == cancels_before + 1);
        let_exit_finish();
        CHECK_FALSE(modal().is_visible());
        CHECK_FALSE(Modal::any_visible());
    }
}

TEST_CASE_METHOD(TapModalFixture, "Status-only reshow leaves no stale action callbacks",
                 "[filament][widget_tap][wiring]") {
    // The modal is a member and retains callbacks until they are overwritten, so
    // "the status-only branch sets nothing" only holds on the very first show.
    set_print_state(helix::PrintJobState::PAUSED);
    show_tap_modal(/*status_only=*/false);
    REQUIRE(modal().has_load_filament_handler());
    REQUIRE(modal().has_resume_handler());
    modal().hide();

    set_print_state(helix::PrintJobState::PRINTING);
    show_tap_modal(/*status_only=*/true);

    CHECK_FALSE(modal().has_load_filament_handler());
    CHECK_FALSE(modal().has_unload_filament_handler());
    CHECK_FALSE(modal().has_purge_handler());
    CHECK_FALSE(modal().has_resume_handler());
    CHECK_FALSE(modal().has_cancel_print_handler());
}

TEST_CASE_METHOD(TapModalFixture, "Tile taps do not latch the advisory icon on",
                 "[filament][widget_tap][wiring]") {
    // runout_is_advisory is static and global, so a 1 left by a tile tap would put
    // the neutral icon on every later runout dialog, the pause-time one included.
    //
    // Read through the class accessor rather than an XML scope lookup: this
    // fixture re-registers every component per test case, minting a fresh scope,
    // while the modal's subject registration is a once-per-process static. The
    // scope lookup would therefore answer null from the second test case on and
    // say nothing about the behaviour under test.
    lv_subject_t* advisory = RunoutGuidanceModal::advisory_subject();
    REQUIRE(advisory != nullptr);

    set_print_state(helix::PrintJobState::STANDBY);
    show_tap_modal(/*status_only=*/false);
    CHECK(lv_subject_get_int(advisory) == 1);
    modal().hide();

    // Any surface showing a REAL runout states the warning form for itself.
    RunoutGuidanceModal real_runout;
    real_runout.set_advisory(false);
    CHECK(lv_subject_get_int(advisory) == 0);
}

TEST_CASE_METHOD(TapModalFixture, "Paused runout dialog gates and rings Resume from its subjects",
                 "[filament][widget_tap][wiring][runout]") {
    set_print_state(helix::PrintJobState::PAUSED);
    show_tap_modal(/*status_only=*/false);
    REQUIRE(modal().is_visible());
    lv_obj_t* resume = lv_obj_find_by_name(modal().dialog(), "btn_resume");
    REQUIRE(resume != nullptr);

    // An auto-feed runout with an empty port must not offer a Resume that fails.
    modal().set_resume_blocked(true);
    CHECK(lv_obj_has_state(resume, LV_STATE_DISABLED));
    modal().set_resume_blocked(false);
    CHECK_FALSE(lv_obj_has_state(resume, LV_STATE_DISABLED));

    // Autofeed makes Resume the recovery action, so it carries the accent ring.
    modal().set_autofeed_capable(true);
    CHECK(lv_obj_get_style_outline_width(resume, LV_PART_MAIN) > 0);
    modal().set_autofeed_capable(false);
    CHECK(lv_obj_get_style_outline_width(resume, LV_PART_MAIN) == 0);
}
