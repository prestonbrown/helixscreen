// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/preheat_widget_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/tool_topologies.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "preheat_widget.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "temperature_controller.h"
#include "tool_state.h"

#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace helix {
void register_preheat_widget();
} // namespace helix

// cycle_tool_target
//
// The function reads ToolState and writes tool_target_, so it runs without an
// attached widget tree.

namespace {

/// A discovered printer with `extruders` real hotends, for init_tools() to
/// enumerate.
helix::PrinterDiscovery extruder_discovery(int extruders) {
    nlohmann::json arr = nlohmann::json::array();
    for (int i = 0; i < extruders; ++i) {
        arr.push_back(i == 0 ? "extruder" : "extruder" + std::to_string(i));
    }
    arr.push_back("heater_bed");
    arr.push_back("fan");
    helix::PrinterDiscovery disc;
    disc.parse_objects(arr);
    return disc;
}

/// Rebuild ToolState around `extruders` real hotends and drain, so
/// extruder_count() reports that number before the cycle runs.
/// `register_xml` publishes its subjects for a tile to bind.
void seed_extruders(int extruders, bool register_xml = false) {
    auto& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(register_xml);
    ts.init_tools(extruder_discovery(extruders));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ts.extruder_count() == extruders);
}

/// A TemperatureController registered for widgets to find, for as long as it lives.
struct SharedController {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    TemperatureController controller{get_printer_state(), &api};

    SharedController() {
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        helix::PanelWidgetManager::instance()
            .register_shared_resource<helix::TemperatureController>(&controller);
    }
    ~SharedController() {
        helix::PanelWidgetManager::instance()
            .register_shared_resource<helix::TemperatureController>(
                std::shared_ptr<TemperatureController>{});
    }
};

/// Four tools on a tool changer whose last two name no extruder, so they are
/// heads (ToolState::physical_heads()) with nothing to heat.
void seed_tools_without_heaters() {
    auto& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    helix::PrinterDiscovery disc;
    disc.parse_objects(nlohmann::json::array(
        {"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3", "extruder", "extruder1"}));
    ts.init_tools(disc);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ts.physical_heads().size() == 4);
    REQUIRE(ts.extruder_count() == 2);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "PreheatWidget: the tool target button cycles its own widget",
                 "[preheat][panel_widget][from_event][multi_instance]") {
    // XML resolves preheat_tool_target_cb at parse time, so it must be registered first.
    register_preheat_widget();
    seed_extruders(3);
    PanelWidgetHarness<PreheatWidget> a(test_screen(), "preheat", get_printer_state());
    PanelWidgetHarness<PreheatWidget> b(test_screen(), "preheat:2", get_printer_state());
    REQUIRE(std::string(lv_label_get_text(a.child("tool_target_label"))) == "All (3)");

    const std::string b_before = lv_label_get_text(b.child("tool_target_label"));
    lv_obj_send_event(a.child("preheat_tool_target"), LV_EVENT_CLICKED, nullptr);
    CHECK(std::string(lv_label_get_text(a.child("tool_target_label"))) != b_before);
    CHECK(std::string(lv_label_get_text(b.child("tool_target_label"))) == b_before);
}

// The tool target follows the nozzle count under a live tile. A shared-heater
// flip keeps the tool list, so no new version arrives, but the count drops to
// one: a target on head 1 must fall back to all.
TEST_CASE_METHOD(LVGLUITestFixture, "PreheatWidget: the tool target follows the nozzle count",
                 "[preheat][panel_widget][shared_heater]") {
    register_preheat_widget();
    seed_extruders(2, true);
    ToolTopology topo = helix::test::make_head_topology(2);
    ToolState::instance().set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const SharedController shared;

    PanelWidgetHarness<PreheatWidget> h(test_screen(), "preheat", get_printer_state());
    helix::ui::UpdateQueue::instance().drain_until_empty(); // the observers' first delivery
    lv_obj_t* btn = h.child("preheat_tool_target");
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr); // head 0
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr); // head 1
    REQUIRE(PreheatWidgetTestAccess::tool_target(h.widget()) == 1);
    helix::LogCapture log(64);
    PreheatWidgetTestAccess::set_temperatures_multi(h.widget(), 200, 60);
    // Named the way its button names it, never the 0-based G-code form.
    CHECK(log.count_containing("Preheat: Tool 2 + bed set") >= 1);
    CHECK(log.count_containing("Preheat: T1 + bed set") == 0);

    topo.heads_share_heater = true;
    ToolState::instance().set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ToolState::instance().extruder_count() == 1);

    CHECK(lv_obj_is_hidden(btn));
    CHECK(PreheatWidgetTestAccess::tool_target(h.widget()) == -1);
    CHECK(std::string(lv_label_get_text(h.child("tool_target_label"))) == "All (1)");
    PreheatWidgetTestAccess::set_temperatures_multi(h.widget(), 200, 60);
    CHECK(log.count_containing("Preheat: all") >= 1);

    topo.heads_share_heater = false;
    ToolState::instance().set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(lv_obj_is_hidden(btn));
    CHECK(std::string(lv_label_get_text(h.child("tool_target_label"))) == "All (2)");

    ToolState::instance().clear_ams_topology();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PreheatWidget: a target on a head with no heater announces no tool",
                 "[preheat][panel_widget]") {
    seed_tools_without_heaters();

    const SharedController shared;

    PreheatWidget widget("preheat", get_printer_state());
    // A target carried over from a list where index 2 was a head.
    PreheatWidgetTestAccess::set_tool_target(widget, 2);

    helix::LogCapture log(64);
    PreheatWidgetTestAccess::set_temperatures_multi(widget, 200, 60);
    CHECK(log.count_containing("Preheat: Tool 3 + bed set") == 0);

    // A heated head still announces itself.
    PreheatWidgetTestAccess::set_tool_target(widget, 1);
    PreheatWidgetTestAccess::set_temperatures_multi(widget, 200, 60);
    CHECK(log.count_containing("Preheat: Tool 2 + bed set") >= 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PreheatWidget: a target on a hub-fed head names the head, not its lane",
                 "[preheat][panel_widget][physical-heads][seated-lane][head-identity]") {
    auto& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    ts.init_tools(helix::test::make_head_discovery(7));
    // Head 5 (extruder5, lanes 8 to 11) holds lane 10; head 6 (extruder6,
    // lanes 12 to 17) holds nothing.
    ts.set_ams_topology(helix::test::make_hub_topology(0, {0, 10}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ts.tool_count() == 18);
    REQUIRE(ts.heated_heads().size() == 7);

    PreheatWidget widget("preheat", get_printer_state());

    // The target counts heads, and head 5 is the changer's T5, whichever lane
    // it holds: lane 10's "Tool 11" would name a lane as a head.
    PreheatWidgetTestAccess::set_tool_target(widget, 5);
    CHECK(PreheatWidgetTestAccess::tool_target_caption(widget) == "Tool 6");
    PreheatWidgetTestAccess::set_tool_target(widget, 6);
    CHECK(PreheatWidgetTestAccess::tool_target_caption(widget) == "Tool 7");

    // Mounting another of its lanes leaves the head's name where it was.
    ts.set_ams_topology(helix::test::make_hub_topology(9, {10}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    PreheatWidgetTestAccess::set_tool_target(widget, 5);
    CHECK(PreheatWidgetTestAccess::tool_target_caption(widget) == "Tool 6");

    ts.clear_ams_topology();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE_METHOD(LVGLTestFixture, "PreheatWidget: a refused nozzle target announces no preheat",
                 "[preheat][panel_widget][indx][heat]") {
    seed_extruders(1);

    const SharedController shared;

    // A shared-heater backend with no tool on the head refuses nozzle heat.
    helix::test::RegisteredBackend<helix::test::GcodeCaptureBackend<helix::AmsBackendIndx>> harness;
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"indx", "save_variables", "extruder", "gcode_macro TOOL_POSITIONS",
         "gcode_macro _TOOLCHANGE_VARS", "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"}));
    harness->set_discovery(hw);
    harness->feed(nlohmann::json{{"save_variables", {{"variables", {{"active_tool", -1}}}}}});

    PreheatWidget widget("preheat", get_printer_state());
    helix::LogCapture log(64);
    PreheatWidgetTestAccess::set_temperatures_multi(widget, 200, 60);
    CHECK(log.count_containing("Preheat: all") == 0);
}

// PreheatWidget's Cool Down addresses the chamber heater PrinterState
//        resolved for THIS printer, not the one a platform preset's macro assumes.

using TA = helix::PreheatWidgetTestAccess;

namespace {

/// Wires a real Config with the shipped presets/k2.json applied, and a mock
/// MoonrakerAPI registered globally, so PreheatWidget::handle_cooldown() (which
/// reads Config::get_instance() and get_moonraker_api(), not injected
/// pointers) sees exactly what an installed K2 printer would.
struct K2PreheatCooldownHarness {
    helix::Config config;
    std::string temp_dir;
    std::string saved_config_dir_;
    std::string saved_data_dir_;
    bool had_config_dir_ = false;
    bool had_data_dir_ = false;
    helix::Config* saved_instance_ = nullptr;
    helix::IMoonrakerAPI* saved_api_ = nullptr;

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};

    K2PreheatCooldownHarness() {
        namespace fs = std::filesystem;
        temp_dir =
            (fs::temp_directory_path() / ("test_k2_preheat_cooldown_" + std::to_string(getpid())))
                .string();
        fs::create_directories(temp_dir + "/presets");

        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        if (const char* prev = std::getenv("HELIX_DATA_DIR")) {
            saved_data_dir_ = prev;
            had_data_dir_ = true;
        }
        setenv("HELIX_CONFIG_DIR", temp_dir.c_str(), 1);
        setenv("HELIX_DATA_DIR", temp_dir.c_str(), 1);

        fs::path shipped = fs::current_path() / "assets" / "config" / "presets" / "k2.json";
        INFO("reading " << shipped.string() << " (tests must run from the repo root)");
        REQUIRE(fs::exists(shipped));
        std::error_code ec;
        fs::copy_file(shipped, fs::path(temp_dir) / "presets" / "k2.json",
                      fs::copy_options::overwrite_existing, ec);
        REQUIRE_FALSE(ec);

        helix::ConfigTestAccess::path(config) = temp_dir + "/settings.json";
        helix::ConfigTestAccess::active_printer_id(config) = "default";
        helix::ConfigTestAccess::data(config) = {
            {"active_printer_id", "default"},
            {"printers",
             {{"default", {{"moonraker_host", "127.0.0.1"}, {"wizard_completed", false}}}}}};

        REQUIRE(config.apply_preset_file("k2"));

        saved_instance_ = helix::ConfigTestAccess::instance_ref();
        helix::ConfigTestAccess::instance_ref() = &config;

        saved_api_ = get_moonraker_api();
        set_moonraker_api(&api);
    }

    ~K2PreheatCooldownHarness() {
        set_moonraker_api(saved_api_);
        helix::ConfigTestAccess::instance_ref() = saved_instance_;
        helix::SettingsManager::instance().set_chamber_heater_assignment("auto");

        namespace fs = std::filesystem;
        fs::remove_all(temp_dir);
        if (had_config_dir_) {
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_CONFIG_DIR");
        }
        if (had_data_dir_) {
            setenv("HELIX_DATA_DIR", saved_data_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_DATA_DIR");
        }
    }

    void discover(const char* heater_assignment, std::initializer_list<const char*> objects) {
        helix::SettingsManager::instance().set_chamber_heater_assignment(heater_assignment);
        helix::PrinterDiscovery hw;
        nlohmann::json list = nlohmann::json::array();
        for (const char* object : objects) {
            list.push_back(object);
        }
        hw.parse_objects(list);
        get_printer_state().set_hardware(std::move(hw));
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        client.clear_gcode_script_history();
    }

    bool sent(const std::string& fragment) const {
        for (const auto& gcode : client.gcode_script_history()) {
            if (gcode.find(fragment) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

} // namespace

TEST_CASE_METHOD(
    LVGLTestFixture,
    "PreheatWidget Cool Down runs a user-customized macro verbatim, even with a resolved "
    "chamber heater",
    "[preheat][chamber][presets]") {
    K2PreheatCooldownHarness h;
    helix::PreheatWidget widget("preheat", get_printer_state());

    // A user edited their Cool Down macro after the k2 preset installed it.
    helix::ConfigTestAccess::data(h.config)["printers"]["default"]["default_macros"]["cooldown"] =
        "MY_CUSTOM_COOLDOWN_MACRO";

    h.discover("auto", {"heater_generic chamber_heater", "extruder", "heater_bed"});
    TA::handle_cooldown(widget);

    CHECK(h.sent("MY_CUSTOM_COOLDOWN_MACRO"));
    CHECK_FALSE(h.sent("HEATER="));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PreheatWidget Cool Down on a toolchanger turns off every extruder heater",
                 "[preheat][cooldown][presets]") {
    K2PreheatCooldownHarness h;
    helix::PreheatWidget widget("preheat", get_printer_state());

    h.discover("auto", {"extruder", "extruder1", "extruder2", "heater_bed"});
    auto& temps = get_printer_state().temperature_state();
    temps.init_extruders({"extruder", "extruder1", "extruder2", "heater_bed"});
    TA::handle_cooldown(widget);

    CHECK(h.sent("HEATER=extruder TARGET=0"));
    CHECK(h.sent("HEATER=extruder1 TARGET=0"));
    CHECK(h.sent("HEATER=extruder2 TARGET=0"));
    CHECK(h.sent("HEATER=heater_bed TARGET=0"));

    temps.init_extruders({"extruder"});
}
