// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Native ZMOD publishes the IFS state as Klipper objects from ghzserg/z_ad5x#12
// onward, so `zmod_ifs` / `zmod_color` frames arrive by subscription instead of
// being scraped out of IFS_STATUS and GET_ZCOLOR output. These tests pin that
// the pushed frames land through the SAME apply path the macro responses use,
// including Moonraker's diff frames, which carry only what changed.

#include "ui_update_queue.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "preflight_validator.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/toolchanger_test_helper.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsAction;
using helix::AmsBackendAd5xIfs;
using helix::LogCapture;

using json = nlohmann::json;

namespace {

json ifs_frame(int chan, std::vector<bool> ports) {
    json obj = json::object();
    obj["Chan"] = chan;
    obj["State"] = 5;
    obj["Ports"] = ports;
    return json{{"zmod_ifs", obj}};
}

json color_frame() {
    return json{
        {"zmod_color",
         {{"ifs", true},
          {"channel", 1},
          {"color_limit", 4},
          {"slots", json::array({json{{"ID", "1"}, {"Material", "PLA"}, {"HEX", "FF0000"}},
                                 json{{"ID", "2"}, {"Material", "PETG"}, {"HEX", "00FF00"}},
                                 json{{"ID", "3"}, {"Material", "ABS"}, {"HEX", "0000FF"}},
                                 json{{"ID", "4"}, {"Material", "TPU"}, {"HEX", "FFFFFF"}}})}}}};
}

/// A verbatim frame off an AD5X running 1.7.2-37 with the get_status patch:
/// lanes 1 and 4 loaded, 2 and 3 empty. The empty lanes are the point - the
/// firmware fills them with the "?" sentinel and an empty HEX, not with nulls
/// or omitted keys.
json live_color_frame() {
    return json{{"zmod_color",
                 {{"ifs", true},
                  {"display", false},
                  {"channel", 1},
                  {"color_limit", 4},
                  {"extruder_sensor", false},
                  {"slots", json::array({json{{"ID", "1"},
                                              {"Material", "PLA"},
                                              {"Color", "bright purple"},
                                              {"HEX", "A03CF7"},
                                              {"hasFilament", true}},
                                         json{{"ID", "2"},
                                              {"Material", "?"},
                                              {"Color", ""},
                                              {"HEX", ""},
                                              {"hasFilament", false}},
                                         json{{"ID", "3"},
                                              {"Material", "?"},
                                              {"Color", ""},
                                              {"HEX", ""},
                                              {"hasFilament", false}},
                                         json{{"ID", "4"},
                                              {"Material", "PLA"},
                                              {"Color", "white"},
                                              {"HEX", "FFFFFF"},
                                              {"hasFilament", true}}})}}}};
}

} // namespace

TEST_CASE("AD5X IFS subscribes to the zmod objects only where they exist",
          "[ams][ad5x_ifs][zmod_status]") {
    helix::PrinterDiscovery hw;

    // Stock 1.7.2 and older: neither object implements get_status(), so neither
    // appears in objects/list and nothing beyond save_variables is asked for.
    hw.set_printer_objects({"toolhead", "extruder", "save_variables"});
    auto stock = AmsBackendAd5xIfs::required_status_objects(hw);
    CHECK(stock == std::vector<std::string>{"save_variables"});

    hw.set_printer_objects({"toolhead", "save_variables", "zmod_ifs", "zmod_color"});
    auto patched = AmsBackendAd5xIfs::required_status_objects(hw);
    REQUIRE(patched.size() == 3);
    CHECK(std::find(patched.begin(), patched.end(), "zmod_ifs") != patched.end());
    CHECK(std::find(patched.begin(), patched.end(), "zmod_color") != patched.end());

    // Z-Mod's change macro, only where its config defines it.
    hw.set_printer_objects({"toolhead", "save_variables", "gcode_macro END_CHANGE_FILAMENT"});
    auto with_macro = AmsBackendAd5xIfs::required_status_objects(hw);
    CHECK(std::find(with_macro.begin(), with_macro.end(), "gcode_macro END_CHANGE_FILAMENT") !=
          with_macro.end());
}

TEST_CASE("AD5X IFS applies a pushed zmod_ifs frame", "[ams][ad5x_ifs][zmod_status]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);

    Ad5xIfsTestAccess::handle_status(backend, ifs_frame(2, {true, true, false, false}));

    CHECK(Ad5xIfsTestAccess::port_presence(backend, 0));
    CHECK(Ad5xIfsTestAccess::port_presence(backend, 1));
    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 2));
    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 3));

    // Chan is 1-based and is the seated-channel authority on native ZMOD, where
    // no tool map exists to launder it through (#1065).
    CHECK(backend.get_current_slot() == 1);
}

TEST_CASE("AD5X IFS honors a Ports-only diff frame", "[ams][ad5x_ifs][zmod_status]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    Ad5xIfsTestAccess::handle_status(backend, ifs_frame(1, {true, false, false, false}));
    REQUIRE(Ad5xIfsTestAccess::port_presence(backend, 0));
    REQUIRE_FALSE(Ad5xIfsTestAccess::port_presence(backend, 3));

    // THE GATE. Moonraker sends only what changed, so a spool going into lane 4
    // arrives as Ports alone with no Chan. The gcode path only ever saw this
    // object on a line that already matched "Chan"; requiring it here would
    // silently drop every presence-only update.
    Ad5xIfsTestAccess::handle_status(
        backend, json{{"zmod_ifs", {{"Ports", json::array({true, false, false, true})}}}});

    CHECK(Ad5xIfsTestAccess::port_presence(backend, 0));
    CHECK(Ad5xIfsTestAccess::port_presence(backend, 3));
}

TEST_CASE("AD5X IFS applies pushed zmod_color slots", "[ams][ad5x_ifs][zmod_status]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);

    // Presence first: colors are only trusted for lanes the silk sensors see.
    Ad5xIfsTestAccess::handle_status(backend, ifs_frame(1, {true, true, true, true}));
    Ad5xIfsTestAccess::handle_status(backend, color_frame());

    CHECK(backend.get_slot_info(0).material == "PLA");
    CHECK(backend.get_slot_info(0).color_rgb == 0xFF0000);
    CHECK(backend.get_slot_info(1).material == "PETG");
    CHECK(backend.get_slot_info(1).color_rgb == 0x00FF00);
    CHECK(backend.get_slot_info(3).material == "TPU");
    CHECK(backend.get_slot_info(3).color_rgb == 0xFFFFFF);
}

TEST_CASE("AD5X IFS does not surface the firmware's unset-material sentinel",
          "[ams][ad5x_ifs][zmod_status]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);

    Ad5xIfsTestAccess::handle_status(backend, ifs_frame(1, {true, false, false, true}));
    Ad5xIfsTestAccess::handle_status(backend, live_color_frame());

    CHECK(backend.get_slot_info(0).material == "PLA");
    CHECK(backend.get_slot_info(0).color_rgb == 0xA03CF7);
    CHECK(backend.get_slot_info(3).material == "PLA");

    // THE GATE. "?" is the firmware's own "nothing assigned" marker, and the
    // Adventurer5M.json path already maps it to empty so the UI renders "--".
    // Passed through, it prints a literal "?" on every empty lane.
    CHECK(backend.get_slot_info(1).material.empty());
    CHECK(backend.get_slot_info(2).material.empty());
}

TEST_CASE("AD5X IFS survives malformed zmod frames", "[ams][ad5x_ifs][zmod_status]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    Ad5xIfsTestAccess::handle_status(backend, ifs_frame(3, {false, false, true, false}));
    REQUIRE(Ad5xIfsTestAccess::port_presence(backend, 2));

    // get_status() is exception-free by construction upstream, but a truncated
    // or type-shifted frame must not take the presence view with it.
    Ad5xIfsTestAccess::handle_status(backend, json{{"zmod_ifs", "not an object"}});
    Ad5xIfsTestAccess::handle_status(backend, json{{"zmod_ifs", {{"Ports", "nope"}}}});
    Ad5xIfsTestAccess::handle_status(
        backend, json{{"zmod_ifs", {{"Ports", json::array({true, false, 7, false})}}}});
    Ad5xIfsTestAccess::handle_status(backend, json{{"zmod_color", {{"slots", 42}}}});
    Ad5xIfsTestAccess::handle_status(
        backend, json{{"zmod_color", {{"slots", json::array({json{{"ID", "9"}}})}}}});

    CHECK(Ad5xIfsTestAccess::port_presence(backend, 2));
    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 0));
}

namespace {
json change_macro_frame(int channel) {
    return json{{"gcode_macro END_CHANGE_FILAMENT",
                 {{"last_data",
                   {{"restore_position", 0},
                    {"restore_temp", 1},
                    {"temp", 220},
                    {"fan_speed", 0.0},
                    {"channel", channel}}}}}};
}
} // namespace

TEST_CASE("AD5X IFS reports a Z-Mod filament change it did not start",
          "[ams][ad5x_ifs][zmod_status][1714]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));
    REQUIRE(Ad5xIfsTestAccess::action(backend) == AmsAction::IDLE);
    REQUIRE(backend.can_cancel_operation());

    // The runout auto-swap starts: last_data carries the target tool.
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(2));
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);
    // Its macro holds the G-code queue; Abort would only land after it.
    CHECK_FALSE(backend.can_cancel_operation());

    // A diff frame that carries the macro without last_data changes nothing.
    Ad5xIfsTestAccess::handle_status(backend,
                                     json{{"gcode_macro END_CHANGE_FILAMENT", json::object()}});
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);

    // END_CHANGE_FILAMENT resets it to 99: the change is over.
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::IDLE);
    CHECK(backend.can_cancel_operation());
}

namespace {
/// LVGL plus the GLOBAL PrinterState, which the backend reads for Klipper's
/// idle_timeout state.
struct ZmodChangeIdleFixture : public LVGLTestFixture {
    ZmodChangeIdleFixture() {
        get_printer_state().init_subjects(false);
        set_idle_state("Ready");
    }
    ~ZmodChangeIdleFixture() override {
        set_idle_state("Ready");
    }
    static void set_idle_state(const char* state) {
        get_printer_state().update_from_status({{"idle_timeout", {{"state", state}}}});
    }
};
} // namespace

// Z-Mod's PRINT_ZCOLOR changes filament before print_stats leaves standby, so
// no job holds the machine. When that change fails, Klipper goes idle and the
// busy state must go with it (prestonbrown/helixscreen#2086).
TEST_CASE_METHOD(ZmodChangeIdleFixture,
                 "AD5X IFS releases a Z-Mod change once Klipper goes idle without finishing it",
                 "[ams][ad5x_ifs][zmod_status][2086]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));

    set_idle_state("Printing");
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(1));
    REQUIRE(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);

    // While the change chain runs, Klipper stays busy and the action holds.
    Ad5xIfsTestAccess::run_action_timeout(backend);
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);
    CHECK_FALSE(backend.can_cancel_operation());

    // The unload failed: Klipper is idle again, END_CHANGE_FILAMENT never ran.
    set_idle_state("Ready");
    Ad5xIfsTestAccess::run_action_timeout(backend);
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::IDLE);
    CHECK(backend.can_cancel_operation());

    // last_data.channel still names the abandoned change; it does not re-grab.
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(1));
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::IDLE);
}

TEST_CASE_METHOD(ZmodChangeIdleFixture,
                 "AD5X IFS holds a Z-Mod change Klipper was never seen running",
                 "[ams][ad5x_ifs][zmod_status][2086]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));

    // idle_timeout's Printing can land after the macro frame: an idle reading
    // before Klipper was seen busy proves nothing about the change.
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(1));
    Ad5xIfsTestAccess::run_action_timeout(backend);
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);

    set_idle_state("Printing");
    Ad5xIfsTestAccess::run_action_timeout(backend);
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);
    set_idle_state("Ready");
    Ad5xIfsTestAccess::run_action_timeout(backend);
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::IDLE);

    // The next change starts with no busy sighting of its own: the last
    // change's Printing says nothing about this one.
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(2));
    Ad5xIfsTestAccess::run_action_timeout(backend);
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);
}

// A successful change's last frame often carries END_CHANGE_FILAMENT's idle
// channel and Klipper's idle together. That is the change finishing, not one
// abandoned mid-chain, and the log must not say otherwise.
TEST_CASE_METHOD(ZmodChangeIdleFixture,
                 "AD5X IFS does not call a change that finished in the idle frame abandoned",
                 "[ams][ad5x_ifs][zmod_status][2086]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));
    set_idle_state("Printing");
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(2));
    REQUIRE(Ad5xIfsTestAccess::action(backend) == AmsAction::SELECTING);

    LogCapture log;
    set_idle_state("Ready");
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::IDLE);
    CHECK(log.count_containing("went idle mid-change") == 0);
    CHECK(log.count_containing("filament change released") == 0);
}

TEST_CASE("AD5X IFS leaves an action it did not set to its owner",
          "[ams][ad5x_ifs][zmod_status][1714]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);

    // Something else already holds the action: the macro does not overwrite
    // it, and its return to 99 does not clear it.
    Ad5xIfsTestAccess::set_action(backend, AmsAction::LOADING);
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(1));
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::LOADING);
    Ad5xIfsTestAccess::handle_status(backend, change_macro_frame(99));
    CHECK(Ad5xIfsTestAccess::action(backend) == AmsAction::LOADING);
}

// Z-Mod takes the print's tool map as printer.print.start's `tools`, each
// slot as its 1-based IFS port (prestonbrown/helixscreen#2033).
TEST_CASE("AD5X IFS on Z-Mod starts the print with the tool map",
          "[ams][ad5x_ifs][print_start_params][2033]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array(
        {"zmod", "zmod_color", "zmod_ifs", "AFC", "AFC_IFS IFS", "AFC_lane lane1", "extruder"}));
    backend.set_discovery(hw);

    CHECK(backend.print_start_params({{0, 2}}) == helix::PrintStartParams{{"tools", "3"}});
    CHECK(backend.print_start_params({{0, 1}, {1, 0}}) ==
          helix::PrintStartParams{{"tools", "2,1"}});
    // A slot past the four ports is left to the firmware.
    CHECK(backend.print_start_params({{0, 4}}).empty());
    // Where the start carries the map, a pick lands without a plugin table.
    CHECK(backend.remap_ready());
}

TEST_CASE("AD5X IFS on Z-Mod without the built-in AFC keeps today's routing",
          "[ams][ad5x_ifs][print_start_params][2033]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"zmod", "zmod_color", "zmod_ifs", "extruder"}));
    backend.set_discovery(hw);

    // No map at the start, and no picker whose pick nothing would carry.
    CHECK(backend.print_start_params({{0, 2}}).empty());
    CHECK_FALSE(backend.remap_ready());
}

TEST_CASE("AD5X IFS off Z-Mod starts the print with its filename alone",
          "[ams][ad5x_ifs][print_start_params][2033]") {
    AmsBackendAd5xIfs backend(nullptr, nullptr);
    helix::PrinterDiscovery hw;
    // The Forge-X standalone IFS module: no zmod_color.
    hw.parse_objects(json::array({"ifs", "ifs_materials", "extruder"}));
    backend.set_discovery(hw);

    CHECK(backend.print_start_params({{0, 2}}).empty());
    CHECK_FALSE(backend.remap_ready());
}

TEST_CASE("AD5X IFS keeps Z-Mod's AFC lane map in step with a pick",
          "[ams][ad5x_ifs][tool_mapping][2033]") {
    helix::test::GcodeCaptureBackend<AmsBackendAd5xIfs> backend;
    helix::PrinterDiscovery hw;
    auto objects = json::array({"zmod", "zmod_color", "zmod_ifs", "extruder"});

    SECTION("built-in AFC: SET_MAP names the port's lane") {
        for (const char* o : {"AFC", "AFC_IFS IFS", "AFC_lane lane3"}) {
            objects.push_back(o);
        }
        hw.parse_objects(objects);
        backend.set_discovery(hw);
        REQUIRE(backend.set_tool_mapping(0, 2).success());
        CHECK(backend.sent() == std::vector<std::string>{"SET_MAP LANE=lane3 MAP=T0"});
    }

    SECTION("AFC=0: there is no lane map to write") {
        hw.parse_objects(objects);
        backend.set_discovery(hw);
        backend.set_tool_mapping(0, 2);
        CHECK(backend.sent().empty());
    }
}

namespace {

/// zmod_ifs as Z-Mod publishes it once the IFS stops answering on its serial
/// link: available=false beside the Ports and Chan read before the drop.
json ifs_link_frame(bool available, std::vector<bool> ports) {
    return json{{"zmod_ifs", {{"available", available}, {"Chan", 1}, {"Ports", ports}}}};
}

} // namespace

TEST_CASE("AD5X zmod_ifs object reads available only when the frame states it",
          "[ams][ad5x_ifs][zmod_status][2240]") {
    // Older Z-Mod, and every diff frame where it did not change, say nothing.
    const auto missing = Ad5xIfsTestAccess::parse_zcolor_silent(
        {R"(// {"Chan": 1, "Ports": [true, false, false, false]})"});
    CHECK_FALSE(missing.ifs_available.has_value());

    const auto up =
        Ad5xIfsTestAccess::parse_zcolor_silent({R"(// {"Chan": 1, "available": true})"});
    CHECK(up.ifs_available == std::optional<bool>(true));

    // The link-down shape: stale Ports and Chan beside available=false. The
    // reader still hands the reading on; the backend decides it is stale.
    const auto down = Ad5xIfsTestAccess::parse_zcolor_silent(
        {R"(// {"available": false, "Chan": 1, "Ports": [true, false, false, false]})"});
    CHECK(down.ifs_available == std::optional<bool>(false));
    CHECK(down.ifs_ports);
}

TEST_CASE("AD5X IFS reads offline while zmod_ifs reports it unavailable",
          "[ams][ad5x_ifs][zmod_status][2240]") {
    helix::test::GcodeCaptureBackend<AmsBackendAd5xIfs> backend;
    LogCapture log;
    backend.feed(ifs_link_frame(true, {true, true, false, false}));
    REQUIRE(backend.get_slot_info(1).status == helix::SlotStatus::AVAILABLE);
    REQUIRE(backend.get_system_info().units.at(0).connected);

    backend.feed(ifs_link_frame(false, {true, true, false, false}));
    // A second offline frame carrying a changed stale reading.
    backend.feed(json{{"zmod_ifs", {{"Ports", json::array({false, false, false, true})}}}});

    // The unit the screens bind to reads disconnected, and the last port
    // reading is not shown as presence.
    CHECK_FALSE(backend.get_system_info().units.at(0).connected);
    CHECK(backend.get_slot_info(1).status == helix::SlotStatus::UNKNOWN);
    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 3));
    CHECK(log.count_containing("IFS not responding") == 1);

    // Every lane action is refused before anything is sent.
    CHECK(backend.load_filament(1).result == helix::AmsResult::NOT_CONNECTED);
    CHECK(backend.unload_filament(0).result == helix::AmsResult::NOT_CONNECTED);
    CHECK(backend.change_tool(1).result == helix::AmsResult::NOT_CONNECTED);
    CHECK(backend.eject_lane(1).result == helix::AmsResult::NOT_CONNECTED);
    CHECK(backend.recover().result == helix::AmsResult::NOT_CONNECTED);
    CHECK(backend.reset().result == helix::AmsResult::NOT_CONNECTED);
    CHECK(backend.enable_bypass().result == helix::AmsResult::NOT_CONNECTED);
    Ad5xIfsTestAccess::set_action(backend, AmsAction::ERROR);
    CHECK(backend.clear_fault(0).result == helix::AmsResult::NOT_CONNECTED);
    Ad5xIfsTestAccess::set_action(backend, AmsAction::IDLE);
    CHECK(backend.sent().empty());

    // Back, but the frame saying so carries no port reading: what the lanes
    // held before the outage is not trusted.
    backend.feed(json{{"zmod_ifs", {{"available", true}}}});
    CHECK(log.count_containing("IFS answering again") == 1);
    CHECK(backend.get_slot_info(1).status == helix::SlotStatus::UNKNOWN);
    CHECK(backend.eject_lane(1).result == helix::AmsResult::NOT_CONNECTED);
    CHECK(backend.sent().empty());

    backend.feed(ifs_link_frame(true, {true, true, false, false}));
    CHECK(backend.get_system_info().units.at(0).connected);
    CHECK(backend.get_slot_info(1).status == helix::SlotStatus::AVAILABLE);
    CHECK(backend.eject_lane(1).success());
    CHECK_FALSE(backend.sent().empty());
}

TEST_CASE("AD5X IFS re-reads its state when the link comes back",
          "[ams][ad5x_ifs][zmod_status][2240]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAd5xIfs backend(nullptr, &client);
    Ad5xIfsTestAccess::handle_status(backend, ifs_link_frame(true, {true, false, false, false}));
    Ad5xIfsTestAccess::handle_status(backend, ifs_link_frame(false, {true, false, false, false}));

    // Lane 1 was emptied and lane 2 filled while the link was down. The frame
    // that brings it back is a diff and carries only `available`.
    Ad5xIfsTestAccess::handle_status(backend, json{{"zmod_ifs", {{"available", true}}}});
    REQUIRE(client.rpc_count("printer.objects.query") == 1);
    const auto* query = client.last_rpc();
    REQUIRE(query != nullptr);
    REQUIRE(query->method == "printer.objects.query");
    REQUIRE(query->success_cb);
    query->success_cb(
        json{{"result",
              {{"status",
                {{"zmod_ifs",
                  {{"available", true}, {"Chan", 2}, {"Ports", {false, true, false, false}}}}}}}}});
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(Ad5xIfsTestAccess::port_presence(backend, 0));
    CHECK(Ad5xIfsTestAccess::port_presence(backend, 1));
    CHECK(backend.get_slot_info(1).status == helix::SlotStatus::AVAILABLE);
}

namespace {

/// Status frames straight to the backend, over a client whose answers the
/// test gives itself.
class FedAd5xIfs : public AmsBackendAd5xIfs {
  public:
    using AmsBackendAd5xIfs::AmsBackendAd5xIfs;
    void feed(const json& status) {
        Ad5xIfsTestAccess::handle_status(*this, status);
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AD5X IFS keeps its lanes unknown when the re-read fails",
                 "[ams][ad5x_ifs][zmod_status][2240]") {
    helix::test::FakeMoonrakerClient client;
    FedAd5xIfs backend(nullptr, &client);
    backend.feed(ifs_link_frame(true, {true, true, false, false}));
    backend.feed(ifs_link_frame(false, {true, true, false, false}));
    backend.feed(json{{"zmod_ifs", {{"available", true}}}});

    // Every attempt fails; each failure asks once more, up to the bound.
    const size_t retries = AmsBackendAd5xIfs::kIfsRefreshRetryDelaysMs.size();
    for (size_t attempt = 0; attempt <= retries; ++attempt) {
        const auto* query = client.last_rpc();
        REQUIRE(query != nullptr);
        REQUIRE(query->method == "printer.objects.query");
        REQUIRE(query->error_cb);
        MoonrakerError err;
        err.message = "Klippy busy";
        query->error_cb(err);
        helix::ui::UpdateQueue::instance().drain();
        // Past the longest wait, so a scheduled retry has asked.
        process_lvgl(static_cast<int>(AmsBackendAd5xIfs::kIfsRefreshRetryDelaysMs.back()) + 500);
        helix::ui::UpdateQueue::instance().drain();
    }

    CHECK(client.rpc_count("printer.objects.query") == retries + 1);
    CHECK(backend.get_slot_info(0).status == helix::SlotStatus::UNKNOWN);
    CHECK(backend.get_slot_info(1).status == helix::SlotStatus::UNKNOWN);
    CHECK_FALSE(backend.get_system_info().units.at(0).connected);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AD5X IFS offline drives the filament screens' disconnected chip",
                 "[ams][ad5x_ifs][zmod_status][disconnected][2240]") {
    auto& ams = helix::AmsState::instance();
    ams.deinit_subjects();
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend(nullptr, nullptr);
    ams.init_subjects(true);
    const auto chip_flag = [&ams, &backend](const json& frame) {
        Ad5xIfsTestAccess::handle_status(*backend, frame);
        ams.sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "ams_all_units_disconnected");
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    };

    CHECK(chip_flag(ifs_link_frame(true, {true, false, false, false})) == 0);
    CHECK(chip_flag(ifs_link_frame(false, {true, false, false, false})) == 1);
    CHECK(chip_flag(ifs_link_frame(true, {true, false, false, false})) == 0);
}

TEST_CASE("AD5X IFS offline still lets a running operation be cancelled",
          "[ams][ad5x_ifs][zmod_status][2240]") {
    helix::test::GcodeCaptureBackend<AmsBackendAd5xIfs> backend;
    backend.feed(ifs_link_frame(false, {true, false, false, false}));
    Ad5xIfsTestAccess::set_action(backend, AmsAction::LOADING);

    CHECK(backend.cancel().success());
    CHECK(backend.sent() == std::vector<std::string>{"IFS_UNLOCK"});
}

TEST_CASE("AD5X IFS offline leaves only the seated lane's tube filled",
          "[ams][ad5x_ifs][zmod_status][2240]") {
    helix::test::GcodeCaptureBackend<AmsBackendAd5xIfs> backend;
    const json head_loaded{
        {"zmod_ifs_switch_sensor head_switch_sensor", {{"filament_detected", true}}}};
    backend.feed(head_loaded);
    backend.feed(ifs_link_frame(true, {true, true, false, false}));
    REQUIRE(backend.get_slot_filament_segment(0) == helix::PathSegment::NOZZLE);
    REQUIRE(backend.get_slot_filament_segment(1) == helix::PathSegment::HUB);
    // An idle loaded lane: the motion sensor reads no movement, the head
    // switch still reads filament.
    backend.feed(
        json{{"zmod_ifs_motion_sensor ifs_motion_sensor", {{"filament_detected", false}}}});

    backend.feed(ifs_link_frame(false, {true, true, false, false}));
    CHECK(backend.get_filament_segment() == helix::PathSegment::NOZZLE);
    CHECK(backend.get_slot_info(0).status == helix::SlotStatus::LOADED);
    CHECK(backend.get_slot_filament_segment(0) == helix::PathSegment::NOZZLE);
    CHECK(backend.get_slot_filament_segment(1) == helix::PathSegment::NONE);
}

TEST_CASE_METHOD(LVGLTestFixture, "AD5X IFS offline preflight names the link, not an empty lane",
                 "[ams][ad5x_ifs][zmod_status][preflight_validator][2240]") {
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend(nullptr, nullptr);
    Ad5xIfsTestAccess::handle_status(*backend, live_color_frame());
    Ad5xIfsTestAccess::handle_status(*backend, ifs_link_frame(false, {true, false, false, true}));

    const std::vector<helix::GcodeToolInfo> tools = {{0, 0xA03CF7, "PLA"}};
    helix::ToolMapping m;
    m.tool_index = 0;
    m.mapped_slot = 0;
    m.mapped_backend = 0;
    auto& ams = helix::AmsState::instance();
    const auto result = helix::PreflightValidator::validate(
        tools, ams.collect_available_slots(), {m}, helix::FirmwareRouting::identity(),
        /*bypass_active=*/false, /*material_needed=*/false);
    REQUIRE(result.checks.size() == 1);
    CHECK(result.checks[0].severity == helix::ToolCheck::Severity::EmptySlot);
    CHECK(result.checks[0].reason == backend->link_refusal().user_msg);
}

TEST_CASE("AD5X IFS reads the link from a polled IFS_STATUS answer too",
          "[ams][ad5x_ifs][zmod_status][2240]") {
    helix::test::GcodeCaptureBackend<AmsBackendAd5xIfs> backend;
    Ad5xIfsTestAccess::set_zcolor_query_active(backend, true);
    REQUIRE(Ad5xIfsTestAccess::on_gcode_response_line(
        backend, R"(// {"Chan": 1, "available": false, "Ports": [true, false, false, false]})"));
    Ad5xIfsTestAccess::finalize_zcolor_response(backend);

    CHECK_FALSE(backend.link_refusal().success());
    CHECK_FALSE(backend.get_system_info().units.at(0).connected);
}

TEST_CASE_METHOD(ZmodChangeIdleFixture, "AD5X IFS refuses to cancel a Z-Mod filament change",
                 "[ams][ad5x_ifs][zmod_status][cancel][2240]") {
    helix::test::GcodeCaptureBackend<AmsBackendAd5xIfs> backend;
    backend.feed(change_macro_frame(99));
    set_idle_state("Printing");
    backend.feed(change_macro_frame(1));
    REQUIRE(backend.get_current_action() == AmsAction::SELECTING);
    REQUIRE_FALSE(backend.can_cancel_operation());

    CHECK_FALSE(backend.cancel().success());
    CHECK(backend.sent().empty());
}
