// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "plugin_host.h"
#include "plugin_menu.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;

namespace {

json cb_block(const json& settings) {
    json block = enabled("calibration-bridge", {"http", "moonraker_write"});
    // auto_open off by default in tests: most cases assert the state machine,
    // not the overlay push.
    json s{{"auto_open", false}};
    s.merge_patch(settings);
    block["settings"]["calibration-bridge"] = s;
    return block;
}

/// One available event, shaped as the companion posts it.
json available_event(const char* wizard = "temp_tower") {
    return json{{"wizard", wizard},
                {"filament", "Generic PLA - Voron Rapido"},
                {"printer", "Voron 2.4 300"},
                {"nozzle_mm", 0.4},
                {"current", 220},
                {"choices", json::array({190, 195, 200, 205, 210, 215, 220, 225, 230})},
                {"file", "cal_temp_tower.gcode"}};
}

/// Delivers one agent event through every captured notify_agent_event
/// subscription; the binding filters by event name.
void fire_agent_event(HostRig& rig, const char* event, const json& data) {
    for (auto& [name, handler] : rig.fake.notify)
        if (name == "notify_agent_event")
            handler(
                json{{"params",
                      json::array({json{{"event", event}, {"agent", "orca"}, {"data", data}}})}});
    drain();
}

void set_print_state(const char* v) {
    lv_subject_set_string(lv_xml_get_subject(nullptr, "print_state"), v);
    drain();
}

std::string cb_str(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}

int cb_int(const char* name) {
    return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
}

size_t http_count(HostRig& rig) {
    size_t n = 0;
    for (const auto& r : rig.fake.requests)
        if (r.kind == "http")
            ++n;
    return n;
}

/// Panels seeded the way the app does, so a pushed plugin overlay resolves
/// its base panel (an unregistered push aborts under HELIX_STRICT_OVERLAY_CHECK).
class CalibrationFx : public XMLTestFixture {
  public:
    std::array<lv_obj_t*, kUiPanelCount> panels{};

    CalibrationFx() {
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());
        // The result dialog is built from the app's dialog chrome.
        REQUIRE(register_component("divider_vertical"));
        REQUIRE(register_component("modal_button_row"));
    }
    ~CalibrationFx() override {
        NavigationManager::instance().go_back();
        drain();
        for (auto& p : panels)
            lv_obj_delete(p);
        drain();
    }
};

/// Available, started, and printed to completion: the asking state.
void run_to_asking(HostRig& rig) {
    fire_agent_event(rig, "helixcal.available", available_event());
    rig.host->dispatch_event("calibration-bridge__start");
    rig.fake.requests[0].reply(RpcResult{true, json{{"ok", true}}, {}});
    drain();
    set_print_state("printing");
    set_print_state("complete");
    REQUIRE(cb_int("calibration-bridge__state") == 3);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "an available event fills the context and arms Start",
                 "[plugin][example]") {
    HostRig rig(cb_block(json::object()));
    rig.host->load_from("examples/plugins");
    fire_agent_event(rig, "helixcal.available", available_event());
    CHECK(cb_int("calibration-bridge__state") == 1);
    CHECK(cb_str("calibration-bridge__state_title") == "Temperature tower");
    CHECK(cb_str("calibration-bridge__ctx_printer") == "Voron 2.4 300 · nozzle 0.4");
    CHECK(cb_str("calibration-bridge__ctx_filament") == "Generic PLA - Voron Rapido");
    CHECK(cb_str("calibration-bridge__ctx_current") == "Profile: 220°C");
    CHECK(cb_int("calibration-bridge__start_on") == 1);
    CHECK(http_count(rig) == 0);

    // Start reaches Moonraker with the event's file; a 2xx reply arms the
    // printing state.
    rig.host->dispatch_event("calibration-bridge__start");
    REQUIRE(rig.fake.requests.size() == 1);
    CHECK(rig.fake.requests[0].a == "printer.print.start");
    CHECK(rig.fake.requests[0].params == json{{"filename", "cal_temp_tower.gcode"}});
    CHECK(cb_int("calibration-bridge__state") == 1); // still available until the reply lands
    rig.fake.requests[0].reply(RpcResult{true, json{{"ok", true}}, {}});
    drain();
    CHECK(cb_int("calibration-bridge__state") == 2);
}

TEST_CASE_METHOD(XMLTestFixture, "a double tap of Start issues one print start",
                 "[plugin][example]") {
    HostRig rig(cb_block(json::object()));
    rig.host->load_from("examples/plugins");
    fire_agent_event(rig, "helixcal.available", available_event());
    rig.host->dispatch_event("calibration-bridge__start");
    rig.host->dispatch_event("calibration-bridge__start"); // before the reply
    size_t starts = 0;
    for (const auto& r : rig.fake.requests)
        if (r.a == "printer.print.start")
            ++starts;
    CHECK(starts == 1);
    rig.fake.requests[0].reply(RpcResult{true, json{{"ok", true}}, {}});
    drain();
    CHECK(cb_int("calibration-bridge__state") == 2);
}

namespace {
/// The picker dropdown of the result dialog on screen, or nullptr.
lv_obj_t* live_picker() {
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    if (!dialog || ModalStack::instance().top_visible_tag() != "calibration-bridge")
        return nullptr;
    return lv_obj_find_by_name(dialog, "calibration-bridge__pick");
}
} // namespace

TEST_CASE_METHOD(CalibrationFx, "the result dialog carries the choices and the pick",
                 "[plugin][example]") {
    HostRig rig(
        cb_block(json{{"auto_open", true}, {"companion_url", "https://orca-pc:8732/helixcal"}}));
    REQUIRE(register_component("header_bar"));
    rig.host->load_from("examples/plugins");
    run_to_asking(rig);
    process_lvgl(600);
    drain();

    lv_obj_t* dd = live_picker();
    REQUIRE(dd);
    CHECK(std::string(lv_dropdown_get_options(dd)).rfind("190\u00B0C\n195\u00B0C", 0) == 0);
    CHECK(lv_dropdown_get_selected(dd) == 0); // first option pre-selected

    // The real widget path: selecting drives bind_value onto the subject, and
    // accept posts the value behind the label the user read.
    lv_dropdown_set_selected(dd, 3); // 0-based: the fourth option, 205
    // A tap on the list selects and then sends VALUE_CHANGED; the library
    // call alone does not, and it is the event bind_value listens on.
    lv_obj_send_event(dd, LV_EVENT_VALUE_CHANGED, nullptr);
    drain();
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "calibration-bridge__choice_idx")) == 3);
    rig.host->dispatch_event("calibration-bridge__accept");
    drain();
    REQUIRE(http_count(rig) == 1); // requests[0] is the print start
    for (const auto& q : rig.fake.requests)
        if (q.kind == "http")
            CHECK(json::parse(q.c).value("value", 0) == 205);
}

namespace {
/// The calibration is started and its print is running (state 2).
void run_to_printing(HostRig& rig) {
    fire_agent_event(rig, "helixcal.available", available_event());
    rig.host->dispatch_event("calibration-bridge__start");
    rig.fake.requests[0].reply(RpcResult{true, json{{"ok", true}}, {}});
    drain();
    REQUIRE(cb_int("calibration-bridge__state") == 2);
}

size_t call_count(HostRig& rig, const char* method) {
    size_t n = 0;
    for (const auto& r : rig.fake.requests)
        if (r.a == method)
            ++n;
    return n;
}
} // namespace

TEST_CASE_METHOD(XMLTestFixture, "the print file is validated and shown on the card",
                 "[plugin][example]") {
    HostRig rig(cb_block(json::object()));
    rig.host->load_from("examples/plugins");
    for (const char* bad :
         {"../etc/x.gcode", "/abs/x.gcode", "x.txt", "a\nb.gcode", "dir\\x.gcode", "x.gcode.sh"}) {
        CAPTURE(bad);
        json ev = available_event();
        ev["file"] = bad;
        fire_agent_event(rig, "helixcal.available", ev);
        CHECK(cb_int("calibration-bridge__state") == 0);
        CHECK(cb_str("calibration-bridge__status_line") == "bad event");
    }
    json ev = available_event();
    ev["file"] = "calibration/Tower v2.GCODE";
    fire_agent_event(rig, "helixcal.available", ev);
    CHECK(cb_int("calibration-bridge__state") == 1);
    CHECK(cb_str("calibration-bridge__ctx_file") == "calibration/Tower v2.GCODE");
}

TEST_CASE_METHOD(XMLTestFixture, "a second offer or a cancel never disturbs a started calibration",
                 "[plugin][example]") {
    HostRig rig(cb_block(json::object()));
    rig.host->load_from("examples/plugins");
    fire_agent_event(rig, "helixcal.available", available_event());
    rig.host->dispatch_event("calibration-bridge__start");
    REQUIRE(rig.fake.requests.size() == 1);

    json other = available_event("flow_rate");
    other["choices"] = json::array({90, 95, 100});
    const auto disturb = [&](int state) {
        fire_agent_event(rig, "helixcal.available", other);
        CHECK(cb_int("calibration-bridge__state") == state);
        CHECK(cb_str("calibration-bridge__state_title") == "Temperature tower");
    };

    // Both arrive while the start is in flight.
    fire_agent_event(rig, "helixcal.available", other);
    fire_agent_event(rig, "helixcal.cancel", json::object());
    rig.fake.requests[0].reply(RpcResult{true, json{{"ok", true}}, {}});
    drain();
    CHECK(cb_int("calibration-bridge__state") == 2);

    // During the print.
    disturb(2);
    fire_agent_event(rig, "helixcal.cancel", json::object());
    CHECK(cb_int("calibration-bridge__state") == 2);
    CHECK(call_count(rig, "printer.print.cancel") == 0);

    // While the result is being asked for.
    set_print_state("printing");
    set_print_state("complete");
    REQUIRE(cb_int("calibration-bridge__state") == 3);
    disturb(3);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Cancel during a print confirms, then resets only on success",
                 "[plugin][example]") {
    HostRig rig(cb_block(json::object()));
    rig.host->load_from("examples/plugins");
    run_to_printing(rig);

    auto answer = [&](const char* button) {
        process_lvgl(50);
        drain();
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog);
        lv_obj_t* b = lv_obj_find_by_name(dialog, button);
        REQUIRE(b);
        lv_obj_send_event(b, LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        drain();
    };

    // Declining the dialog leaves everything alone.
    rig.host->dispatch_event("calibration-bridge__cancel");
    CHECK(call_count(rig, "printer.print.cancel") == 0);
    answer("btn_secondary");
    CHECK(call_count(rig, "printer.print.cancel") == 0);
    CHECK(cb_int("calibration-bridge__state") == 2);

    // Confirming sends the cancel; a failure keeps the calibration and says so.
    rig.host->dispatch_event("calibration-bridge__cancel");
    answer("btn_primary");
    REQUIRE(call_count(rig, "printer.print.cancel") == 1);
    rig.fake.requests.back().reply(RpcResult{false, json(), "Klippy not ready"});
    drain();
    CHECK(cb_int("calibration-bridge__state") == 2);
    CHECK(cb_str("calibration-bridge__status_line") ==
          "could not cancel the print: Klippy not ready");

    // A cancel Moonraker accepts resets the calibration.
    rig.host->dispatch_event("calibration-bridge__cancel");
    answer("btn_primary");
    REQUIRE(call_count(rig, "printer.print.cancel") == 2);
    rig.fake.requests.back().reply(RpcResult{true, json{{"ok", true}}, {}});
    drain();
    CHECK(cb_int("calibration-bridge__state") == 0);
}

TEST_CASE_METHOD(XMLTestFixture, "Calibrate with this file feeds the waiting calibration",
                 "[plugin][example]") {
    namespace pm = helix::plugin_menu;
    HostRig rig(cb_block(json::object()));
    rig.host->load_from("examples/plugins");
    REQUIRE(rig.info("calibration-bridge")->status == PluginStatus::Loaded);
    const json printer_file{
        {"source", "printer"}, {"path", "cal/my_tower.gcode"}, {"name", "my_tower.gcode"}};
    const json usb_file{
        {"source", "usb"}, {"local_path", "/media/usb0/x.gcode"}, {"name", "x.gcode"}};

    // Nothing waiting: shown greyed with why.
    auto idle = pm::resolve(pm::MenuKind::PrintFile, printer_file);
    REQUIRE(idle.size() == 1);
    CHECK(idle[0].label == "Calibrate with this file");
    CHECK_FALSE(idle[0].enabled);
    CHECK(idle[0].reason == "Start a calibration in the slicer first");

    fire_agent_event(rig, "helixcal.available", available_event());
    auto usb = pm::resolve(pm::MenuKind::PrintFile, usb_file);
    REQUIRE(usb.size() == 1);
    CHECK_FALSE(usb[0].enabled);
    CHECK(usb[0].reason == "Copy the file to the printer first");

    auto ready = pm::resolve(pm::MenuKind::PrintFile, printer_file);
    REQUIRE(ready.size() == 1);
    CHECK(ready[0].enabled);
    pm::activate(ready[0], printer_file);
    CHECK(cb_str("calibration-bridge__ctx_file") == "cal/my_tower.gcode");
    CHECK_FALSE(rig.host->runtime("calibration-bridge")->faulted());

    // Start prints the chosen file.
    rig.host->dispatch_event("calibration-bridge__start");
    REQUIRE(rig.fake.requests.size() == 1);
    CHECK(rig.fake.requests[0].params == json{{"filename", "cal/my_tower.gcode"}});
}

#endif // HELIX_HAS_PLUGINS
