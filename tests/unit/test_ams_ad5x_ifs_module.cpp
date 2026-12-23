// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The standalone IFS module (the drop-in extracted from zmod; ships in
// Forge-X) publishes first-class `ifs` / `ifs_materials` get_status() objects
// and maintains the `ifs_loaded` save_variable its own macros write. These
// tests pin that the module's frames land through the SAME apply path the
// zmod objects and macro responses use, that its own macro family
// (IFS_LOAD / IFS_UNLOAD / IFS_EJECT / IFS_SET_MATERIAL / T<n>) is what the
// ops dispatch once those objects are live, and that the ZMOD-era polls stand
// down. Frame shapes are taken from the module's get_status() implementations
// (ifs.py / ifs_materials.py on feat/ad5x-142).

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_state.h"
#include "ams_types.h"
#include "json_utils.h"
#include "printer_discovery.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/mock_printer.h"
#include "test_helpers/scoped_language.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsBackendAd5xIfs;
using helix::AmsState;

using json = nlohmann::json;

namespace {

json make_save_variables(const json& variables) {
    return json{{"save_variables", {{"variables", variables}}}};
}

/// One `ifs` frame. `loaded` is 1-based channel numbers (the module decodes
/// the silk bitmask to a list); `active` is the F13 chan (1-based, 0 = none).
json module_ifs_frame(int active, std::vector<int> loaded, const char* activity = "ready") {
    return json{{"ifs",
                 {{"connected", true},
                  {"error", nullptr},
                  {"channel_count", 4},
                  {"state", 5},
                  {"activity", activity},
                  {"activity_channel", 0},
                  {"active_channel", active},
                  {"loaded_channels", loaded},
                  {"moving_channels", json::array()},
                  {"pending_insert_channels", json::array()},
                  {"params", json::object()}}}};
}

/// One `ifs_materials` frame: STRING slot keys (Moonraker serialises dict
/// keys that way), '#'-prefixed colors including a 3-digit form, null for an
/// unlabelled slot, and the purge table the color-distance scaling emits.
json module_materials_frame() {
    return json{{"ifs_materials",
                 {{"available", true},
                  {"channel_count", 4},
                  {"enabled", true},
                  {"slots",
                   {{"1", {{"type", "PLA"}, {"color", "#A03CF7"}, {"temp", 220.0}}},
                    {"2", {{"type", "PETG"}, {"color", "#F80"}, {"temp", 250.0}}},
                    {"3", {{"type", nullptr}, {"color", nullptr}, {"temp", nullptr}}},
                    {"4", {{"type", "ABS"}, {"color", "#FFFFFF"}, {"temp", 250.0}}}}},
                  {"loaded", {{"type", "PLA"}, {"color", "#A03CF7"}, {"temp", 220.0}}},
                  {"purge_first_mm", {{"1>2", 61.5}, {"2>1", 61.5}}},
                  {"temperatures", {{"PLA", 220.0}, {"PETG", 250.0}, {"ABS", 250.0}}}}}};
}

/// A materials frame with every lane labelled — the rig shape the preview's
/// loaded-slot colors come from (#959). Distinct on purpose: the color
/// engine's degeneracy guard returns {} when a routing resolves every tool to
/// one indistinguishable color, and this frame must not trip it by accident.
json module_labeled_materials_frame() {
    return json{
        {"ifs_materials",
         {{"available", true},
          {"channel_count", 4},
          {"enabled", true},
          {"slots",
           {{"1", {{"type", "PLA"}, {"color", "#A03CF7"}, {"temp", 220.0}}},
            {"2", {{"type", "PETG"}, {"color", "#FF8800"}, {"temp", 250.0}}},
            {"3", {{"type", "TPU"}, {"color", "#00C8FF"}, {"temp", 230.0}}},
            {"4", {{"type", "ABS"}, {"color", "#FFFFFF"}, {"temp", 260.0}}}}},
          {"temperatures", {{"PLA", 220.0}, {"PETG", 250.0}, {"TPU", 230.0}, {"ABS", 260.0}}}}}};
}

/// Captures issued G-code without a live Moonraker connection, mirroring the
/// TestableAd5xIfsBackend pattern in test_ams_backend_ad5x_ifs.cpp: the ops
/// route through the virtual execute_gcode() (or ensure_homed_then() with
/// toolhead_homed() true, which lands in execute_gcode() all the same).
class TestableModuleBackend : public AmsBackendAd5xIfs {
  public:
    using AmsBackendAd5xIfs::AmsBackendAd5xIfs;
    TestableModuleBackend() : AmsBackendAd5xIfs(nullptr, nullptr) {}

    std::vector<std::string> captured_gcodes;

    helix::AmsError execute_gcode(const std::string& gcode) override {
        captured_gcodes.push_back(gcode);
        if (fail_gcode) {
            return helix::AmsErrorHelper::command_failed(gcode, "refused");
        }
        return helix::AmsErrorHelper::success();
    }
    /// The next commands fail, as a printer refusing them would.
    bool fail_gcode = false;
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()>) override {
        captured_gcodes.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>,
                                  helix::SharedCallback<void(const MoonrakerError&)>,
                                  bool) override {
        captured_gcodes.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    bool toolhead_homed() const override {
        return homed;
    }

    bool homed = true;

    bool has_gcode(const std::string& expected) const {
        return std::find(captured_gcodes.begin(), captured_gcodes.end(), expected) !=
               captured_gcodes.end();
    }
    bool has_gcode_containing(const std::string& needle) const {
        for (const auto& g : captured_gcodes) {
            if (g.find(needle) != std::string::npos)
                return true;
        }
        return false;
    }
};

} // namespace

TEST_CASE("PrinterDiscovery detects the standalone IFS module objects",
          "[ams][ad5x_ifs][ifs_module]") {
    SECTION("both objects") {
        helix::PrinterDiscovery hw;
        hw.parse_objects(
            json::array({"toolhead", "extruder", "save_variables", "ifs", "ifs_materials",
                         "filament_switch_sensor toolhead", "filament_switch_sensor lane1",
                         "filament_switch_sensor lane2"}));
        CHECK(hw.mmu_type() == helix::AmsType::AD5X_IFS);
        // The objects are state, not sensors — they must not land in the
        // sensor list FilamentSensorManager reads.
        const auto& sensors = hw.filament_sensor_names();
        CHECK(std::find(sensors.begin(), sensors.end(), "ifs") == sensors.end());
        CHECK(std::find(sensors.begin(), sensors.end(), "ifs_materials") == sensors.end());
    }
    SECTION("ifs_materials alone — IFS board unplugged but registry readable") {
        helix::PrinterDiscovery hw;
        hw.parse_objects(json::array({"toolhead", "save_variables", "ifs_materials"}));
        CHECK(hw.mmu_type() == helix::AmsType::AD5X_IFS);
    }
    SECTION("a real MMU outranks the module objects") {
        helix::PrinterDiscovery hw;
        hw.parse_objects(
            json::array({"toolhead", "save_variables", "mmu", "ifs", "ifs_materials"}));
        CHECK(hw.mmu_type() == helix::AmsType::HAPPY_HARE);
    }
    SECTION("no module objects, no detection") {
        helix::PrinterDiscovery hw;
        // A stock-named sensor alone must NOT read as an IFS printer.
        hw.parse_objects(json::array({"toolhead", "extruder", "filament_switch_sensor toolhead"}));
        CHECK(hw.mmu_type() == helix::AmsType::NONE);
    }
    SECTION("the objects are subscribed only where they exist") {
        helix::PrinterDiscovery hw;
        hw.set_printer_objects(
            {"toolhead", "extruder", "save_variables", "zmod_ifs", "zmod_color"});
        const auto zmod = AmsBackendAd5xIfs::required_status_objects(hw);
        REQUIRE(zmod.size() == 3);
        CHECK(std::find(zmod.begin(), zmod.end(), "ifs") == zmod.end());

        hw.set_printer_objects({"toolhead", "extruder", "save_variables", "ifs", "ifs_materials"});
        const auto module = AmsBackendAd5xIfs::required_status_objects(hw);
        REQUIRE(module.size() == 3);
        CHECK(std::find(module.begin(), module.end(), "ifs") != module.end());
        CHECK(std::find(module.begin(), module.end(), "ifs_materials") != module.end());
    }
    SECTION("only the toolhead sensor name is claimed") {
        helix::PrinterDiscovery hw;
        CHECK(AmsBackendAd5xIfs::owns_filament_sensor("toolhead", hw));
        // Lane presence is read from the `ifs` object, never from sensor names.
        for (const char* name : {"runout_sensor", "toolhead2", "lane1", "lane4"}) {
            CAPTURE(name);
            CHECK_FALSE(AmsBackendAd5xIfs::owns_filament_sensor(name, hw));
        }
    }
}

TEST_CASE("AD5X IFS applies pushed module frames", "[ams][ad5x_ifs][ifs_module]") {
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    // Klipper echoes a requested-but-missing object as an empty dict. On ZMOD
    // firmware that must not stand the module path up.
    backend.fire_status(json{{"ifs", json::object()}, {"ifs_materials", json::object()}});
    CHECK_FALSE(Ad5xIfsTestAccess::module_live(backend));
    CHECK(backend.get_slot_info(2).mapped_tool < 0); // plugin-less: unmapped

    backend.fire_status(module_ifs_frame(2, {1, 2}));
    REQUIRE(Ad5xIfsTestAccess::module_live(backend));
    const bool present[] = {true, true, false, false};
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(Ad5xIfsTestAccess::port_presence(backend, i) == present[i]);
    }
    // active_channel is the F13 chan, the same seated authority as zmod's Chan.
    CHECK(backend.get_current_slot() == 1);
    // T0..T3 map to slots 1..4 in the module's own macros.
    CHECK(backend.get_slot_info(0).mapped_tool == 0);
    CHECK(backend.get_slot_info(2).mapped_tool == 2);
    CHECK(backend.get_slot_info(3).mapped_tool == 3);

    // Moonraker sends only what changed: a spool going into lane 4 arrives as
    // loaded_channels alone, with no active_channel.
    backend.fire_status(json{{"ifs", {{"loaded_channels", json::array({1, 2, 3, 4})}}}});
    CHECK(Ad5xIfsTestAccess::port_presence(backend, 3));

    backend.fire_status(module_materials_frame());
    CHECK(backend.get_slot_info(0).material == "PLA");
    CHECK(backend.get_slot_info(0).color_rgb == 0xA03CF7);
    // "#F80" is the 3-digit form the stock UI writes.
    CHECK(backend.get_slot_info(1).material == "PETG");
    CHECK(backend.get_slot_info(1).color_rgb == 0xFF8800);
    CHECK(backend.get_slot_info(2).material.empty()); // null on the wire
    CHECK(backend.get_slot_info(3).material == "ABS");
    CHECK(backend.get_slot_info(3).color_rgb == 0xFFFFFF);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AD5X IFS module routing carries the loaded lane colors to the renderer",
                 "[ams][ad5x_ifs][ifs_module][959]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);

    auto owned = std::make_unique<helix::test::WiredBackend<AmsBackendAd5xIfs>>();
    auto* backend = owned.get();
    ams.set_backend(std::move(owned));
    REQUIRE(backend->start().success());

    // The standalone-module contract: this firmware family carries no
    // bambufy_*/less_waste_* save_variables, so the module's own frames are the
    // only thing that can populate the routing.
    backend->fire_status(module_ifs_frame(1, {1, 2, 3, 4}));
    backend->fire_status(module_labeled_materials_frame());

    // Backend-level: the attachment map the composition falls back to is
    // identity, not the all -1 "no opinion" a plugin-less backend published
    // before the module latch seeded the table.
    const auto info = backend->get_system_info();
    REQUIRE(info.tool_to_slot_map.size() >= 4);
    CHECK(info.tool_to_slot_map[0] == 0);
    CHECK(info.tool_to_slot_map[1] == 1);
    CHECK(info.tool_to_slot_map[2] == 2);
    CHECK(info.tool_to_slot_map[3] == 3);

    // The accessor the print-status preview actually calls — the real
    // composition, not a hand-rolled mirror of it. The routing resolves to the
    // LANES' colors (T0 purple, T1 orange, T2 cyan, T3 white), never to the
    // slicer's stand-ins the preview fell back to on this firmware family.
    const auto colors = ams.routed_tool_colors();
    REQUIRE(colors.size() >= 4);
    CHECK(colors[0] == 0xA03CF7);
    CHECK(colors[1] == 0xFF8800);
    CHECK(colors[2] == 0x00C8FF);
    CHECK(colors[3] == 0xFFFFFF);

    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE("AD5X IFS module identity map yields to a map that somebody owns",
          "[ams][ad5x_ifs][ifs_module][959][1420]") {
    enum class Demote { None, UnknownCommand, MacroAbsent };
    struct Row {
        const char* name;
        json plugin;       // the plugin's save_variables rows
        bool plugin_first; // observed before the module goes live
        bool module;
        json wire; // the module's own tool_map, null when none
        Demote demote;
        std::array<int, 4> ports; // T0..T3, 1-based
    };
    // T0 -> lane 2, T1 -> lane 1, T2 -> lane 4, T3 -> lane 3.
    const json crossover{{"bambufy_tools", json::array({2, 1, 4, 3})}};
    // `_tools` is a 16-entry array; a high tool aimed at a lane must be released too.
    const json high{{"bambufy_tools", json::array({2, 1, 4, 3, 5, 5, 2, 5})}};
    // `_colors` alone latches the plugin without giving it a table.
    const json colors_only{
        {"bambufy_colors", json::array({"#A03CF7", "#7EC8E3", "#101010", "#FFFFFF"})}};
    const json wire{{"ifs", json{{"tool_map", json{{"0", 3}, {"1", 4}, {"2", 1}, {"3", 2}}}}}};
    const json none;
    const std::array<int, 4> identity{1, 2, 3, 4};
    const std::array<int, 4> plugin{2, 1, 4, 3};
    const Row rows[] = {
        {"plugin with no tool map", colors_only, true, true, none, Demote::None, identity},
        {"plugin map seen first", crossover, true, true, none, Demote::None, plugin},
        {"plugin map seen after the module", crossover, false, true, none, Demote::None, plugin},
        {"_IFS_VARS unknown", crossover, true, true, none, Demote::UnknownCommand, identity},
        {"plugin unloaded", crossover, true, true, none, Demote::MacroAbsent, identity},
        {"high tools released", high, true, true, none, Demote::UnknownCommand, identity},
        {"wire map survives", crossover, true, true, wire, Demote::UnknownCommand, {3, 4, 1, 2}},
        {"no module to fall back to", crossover, true, false, none, Demote::UnknownCommand, plugin},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
        if (!row.plugin_first) {
            backend.fire_status(module_ifs_frame(0, {}));
            REQUIRE(backend.get_slot_info(0).mapped_tool == 0); // identity installed
        }
        Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
        backend.fire_status(make_save_variables(row.plugin));
        REQUIRE(Ad5xIfsTestAccess::has_ifs_vars(backend));
        if (row.plugin_first && row.module) {
            backend.fire_status(module_ifs_frame(0, {}));
        }
        if (!row.wire.is_null()) {
            backend.fire_status(row.wire);
        }
        if (row.plugin == high) {
            REQUIRE(Ad5xIfsTestAccess::tool_map(backend)[6] == 2);
        }
        if (row.demote == Demote::UnknownCommand) {
            Ad5xIfsTestAccess::on_gcode_response_line(backend, "// Unknown command:\"_IFS_VARS\"");
        } else if (row.demote == Demote::MacroAbsent) {
            Ad5xIfsTestAccess::apply_ifs_vars_macro_absent(backend);
        }
        CHECK(Ad5xIfsTestAccess::has_ifs_vars(backend) == (row.demote == Demote::None));
        if (row.plugin == high) {
            CHECK(Ad5xIfsTestAccess::tool_map(backend)[6] == AmsBackendAd5xIfs::kUnmappedPort);
        }
        const auto info = backend.get_system_info();
        REQUIRE(info.tool_to_slot_map.size() >= 4);
        for (int tool = 0; tool < 4; ++tool) {
            CAPTURE(tool);
            CHECK(Ad5xIfsTestAccess::tool_map(backend)[tool] == row.ports[tool]);
            if (row.module) {
                CHECK(info.tool_to_slot_map[tool] == row.ports[tool] - 1);
                CHECK(backend.get_slot_info(row.ports[tool] - 1).mapped_tool == tool);
            }
        }
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AD5X IFS macro recheck re-derives the tool map when the plugin is gone",
                 "[ams][ad5x_ifs][ifs_module][1420]") {
    // The whole path a plugin uninstall takes: notify_klippy_ready fires the
    // macro re-query, Klipper answers that `_ifs_vars` is not there, and the
    // reply lands on the main thread through the update queue.
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    auto& client = backend.wire().fake_client();

    Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
    backend.fire_status(make_save_variables(json{{"bambufy_tools", json::array({2, 1, 4, 3})}}));
    backend.fire_status(module_ifs_frame(0, {}));
    REQUIRE(backend.get_system_info().tool_to_slot_map[0] == 1);

    const auto recheck_answering = [&](const json& macro) {
        Ad5xIfsTestAccess::recheck_ifs_vars_macro(backend);
        REQUIRE_FALSE(client.rpc_calls.empty());
        const auto call = client.rpc_calls.back();
        REQUIRE(call.method == "printer.objects.query");
        REQUIRE(call.success_cb);
        call.success_cb(json{{"result", {{"status", {{"gcode_macro _ifs_vars", macro}}}}}});
        helix::ui::UpdateQueue::instance().drain();
    };

    // Klipper's webhooks query returns the key with an empty dict for an object
    // the printer does not have — presence alone never means the macro loaded.
    recheck_answering(json::object());

    REQUIRE_FALSE(Ad5xIfsTestAccess::has_ifs_vars(backend));
    const auto info = backend.get_system_info();
    REQUIRE(info.tool_to_slot_map.size() >= 4);
    CHECK(info.tool_to_slot_map[0] == 0);
    CHECK(info.tool_to_slot_map[1] == 1);
    CHECK(info.tool_to_slot_map[2] == 2);
    CHECK(info.tool_to_slot_map[3] == 3);
    CHECK(backend.get_slot_info(2).mapped_tool == 2);

    // The plugin comes back after a FIRMWARE_RESTART: its standing options are read again.
    recheck_answering(json{{"variable_backup", 1}});
    CHECK(backend.plugin_backup_enabled() == std::optional<bool>(true));
}

TEST_CASE("AD5X IFS module seats the lane its own records name",
          "[ams][ad5x_ifs][ifs_module][1897]") {
    struct Row {
        const char* name;
        std::optional<int> remembered; // 0-based
        std::vector<json> frames;
        int chan;                  // seated, 1-based, 0 = none
        const char* unload;        // what unload_filament(-1) sends, "" = not checked
        std::optional<int> stored; // remembered lane afterwards
        bool check_stored;
    };
    const auto vars = [](const json& v) { return make_save_variables(v); };
    const json lane2 = vars({{"ifs_loaded", 2}, {"ifs_at_hub", 2}});
    const json all = module_ifs_frame(0, {1, 2, 3, 4});
    const json plugin = vars({{"bambufy_tools", json::array({1, 2, 3, 4})}, {"ifs_loaded", 2}});
    const Row rows[] = {
        {"the record alone",
         std::nullopt,
         {module_ifs_frame(0, {3}), vars({{"ifs_loaded", 3}})},
         3,
         "",
         {},
         false},
        {"the record cleared by an unload",
         std::nullopt,
         {module_ifs_frame(0, {3}), vars({{"ifs_loaded", 3}}), vars({{"ifs_loaded", 0}})},
         0,
         "",
         {},
         false},
        {"record before the module latches", 3, {lane2, all}, 2, "IFS_UNLOAD SLOT=2", 1, true},
        {"record after the module latches", 3, {all, lane2, all}, 2, "IFS_UNLOAD SLOT=2", 1, true},
        {"nothing recorded drops the remembered lane",
         3,
         {vars({{"ifs_loaded", 0}, {"ifs_at_hub", 2}}), all},
         0,
         "IFS_UNLOAD SLOT=2",
         std::nullopt,
         true},
        {"no record keeps the remembered lane", 3, {all}, 4, "IFS_UNLOAD SLOT=4", {}, false},
        // No ifs frame follows the record to re-derive the seated lane.
        {"a lane the IFS does not have",
         std::nullopt,
         {module_ifs_frame(0, {1, 2}), vars({{"ifs_loaded", 5}})},
         0,
         "",
         {},
         false},
        {"another lane's eject engaging",
         std::nullopt,
         {module_ifs_frame(2, {2, 3}), vars({{"ifs_loaded", 2}}), module_ifs_frame(3, {2, 3})},
         2,
         "IFS_UNLOAD SLOT=2",
         {},
         false},
        // A plugin swap need not run IFS_LOAD, so ifs_loaded can lag.
        {"beside a plugin", std::nullopt, {plugin, module_ifs_frame(3, {2, 3})}, 3, "", 2, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<TestableModuleBackend> backend;
        const bool beside_plugin = row.frames.front() == plugin;
        Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, !beside_plugin);
        Ad5xIfsTestAccess::set_head_switch(backend, true, true);
        Ad5xIfsTestAccess::set_head_filament(backend, true);
        if (row.remembered) {
            Ad5xIfsTestAccess::set_persisted_seated_slot(backend, row.remembered);
        }
        for (const auto& frame : row.frames) {
            backend.fire_status(frame);
        }
        REQUIRE(Ad5xIfsTestAccess::module_live(backend));
        CHECK(Ad5xIfsTestAccess::seated_chan(backend) == row.chan);
        // A plugin owns the tool map, which the current slot is read through.
        if (!beside_plugin) {
            CHECK((backend.get_current_slot() >= 0) == (row.chan > 0));
            if (row.chan > 0) {
                CHECK(backend.get_current_slot() == row.chan - 1);
            }
        }
        if (row.check_stored) {
            CHECK(Ad5xIfsTestAccess::persisted_seated_slot(backend) == row.stored);
        }
        backend.captured_gcodes.clear();
        (void)backend.unload_filament(-1);
        CHECK_FALSE(backend.has_gcode_containing("SLOT=5"));
        if (*row.unload) {
            CHECK(backend.captured_gcodes == std::vector<std::string>{row.unload});
        }
    }
}

TEST_CASE("AD5X IFS module writes the remembered lane only when ifs_loaded changes",
          "[ams][ad5x_ifs][ifs_module][1897]") {
    MockPrinter mock_printer;
    helix::test::StartedBackend<TestableModuleBackend> backend;
    Ad5xIfsTestAccess::inject_override_store(
        backend, std::make_unique<helix::ams::FilamentSlotOverrideStore>(&mock_printer.api, "ifs"));
    Ad5xIfsTestAccess::set_head_switch(backend, true, true);
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    const json lane2_vars{{"save_variables", {{"variables", {{"ifs_loaded", 2}}}}}};

    backend.fire_status(module_ifs_frame(0, {1, 2}));
    backend.fire_status(lane2_vars);
    const int posts = mock_printer.client.call_count("server.database.post_item");
    REQUIRE(posts == 1);
    CHECK(mock_printer.client.mock_db_get("helix-screen", "ifs_seated") == json(1));

    for (int i = 0; i < 5; ++i) {
        backend.fire_status(module_ifs_frame(0, {1, 2}));
        backend.fire_status(lane2_vars);
    }
    CHECK(mock_printer.client.call_count("server.database.post_item") == posts);
}

TEST_CASE("AD5X IFS module eject of its loaded lane names a temperature when the module "
          "has none",
          "[ams][ad5x_ifs][ifs_module][1897]") {
    // The head reads empty but ifs_loaded still names a lane (a runout tail
    // cleared, then a restart). IFS_EJECT of the module's loaded lane clears the
    // extruder and takes its temperature from TEMP=, else the slot's material,
    // else the nozzle target; with none of them it raises an error.
    helix::test::StartedBackend<TestableModuleBackend> backend;
    backend.fire_status(module_ifs_frame(0, {1, 2, 3}));
    backend.fire_status(module_materials_frame());
    Ad5xIfsTestAccess::set_head_switch(backend, true, false);
    Ad5xIfsTestAccess::set_head_filament(backend, false);

    const auto record = [&](int ifs_loaded) {
        backend.fire_status(
            json{{"save_variables", {{"variables", {{"ifs_loaded", ifs_loaded}}}}}});
        backend.fire_status(module_ifs_frame(0, {1, 2, 3}));
        backend.captured_gcodes.clear();
    };

    SECTION("an unlabelled loaded lane on a cold nozzle gets the fallback temperature") {
        record(3);
        REQUIRE(Ad5xIfsTestAccess::seated_chan(backend) == 3);
        REQUIRE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_EJECT SLOT=3 TEMP=220"});
    }
    SECTION("a nozzle the user already heated keeps its target") {
        record(3);
        backend.fire_status(json{{"extruder", {{"target", 255.0}, {"temperature", 30.0}}}});
        REQUIRE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_EJECT SLOT=3 TEMP=255"});
    }
    SECTION("a labelled loaded lane leaves the temperature to the module's material") {
        record(2);
        REQUIRE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_EJECT SLOT=2"});
    }
    SECTION("an unlabelled lane that is not the loaded one needs no temperature") {
        record(1);
        REQUIRE(backend.eject_lane(2).success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_EJECT SLOT=3"});
    }
}

TEST_CASE("AD5X IFS module driver_error surfaces as ERROR", "[ams][ad5x_ifs][ifs_module]") {
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    backend.fire_status(module_ifs_frame(0, {}, "ready"));
    REQUIRE(backend.get_current_action() == helix::AmsAction::IDLE);

    backend.fire_status(json{{"ifs",
                              {{"activity", "driver_error"},
                               {"error", "stepper driver fault: overcurrent"},
                               {"active_channel", 0},
                               {"loaded_channels", json::array()}}}});
    CHECK(backend.get_current_action() == helix::AmsAction::ERROR);
    CHECK(backend.get_system_info().operation_detail.find("overcurrent") != std::string::npos);

    // Without the board's own words the line is a catalog key, worded when shown.
    helix::test::StartedBackend<AmsBackendAd5xIfs> bare;
    bare.fire_status(module_ifs_frame(0, {}, "ready"));
    bare.fire_status(json{{"ifs",
                           {{"activity", "driver_error"},
                            {"active_channel", 0},
                            {"loaded_channels", json::array()}}}});
    helix::ScopedLanguage fr("fr");
    REQUIRE(bare.current_error().has_value());
    CHECK(bare.current_error()->detail == "Erreur du pilote IFS");
}

TEST_CASE("AD5X IFS module clear_fault retires only its own fault",
          "[ams][ad5x_ifs][ifs_module][clear_fault]") {
    helix::test::StartedBackend<TestableModuleBackend> backend;
    backend.fire_status(module_ifs_frame(0, {}, "ready"));

    SECTION("its own timeout is cleared") {
        Ad5xIfsTestAccess::set_action(backend, helix::AmsAction::LOADING);
        Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(120));
        REQUIRE(backend.get_current_action() == helix::AmsAction::ERROR);
        REQUIRE(backend.clear_fault(0).success());
        CHECK(backend.get_current_action() == helix::AmsAction::IDLE);
    }
    SECTION("a driver fault stands: the board reports it only once") {
        backend.fire_status(json{{"ifs",
                                  {{"activity", "driver_error"},
                                   {"error", "stepper driver fault: overcurrent"},
                                   {"active_channel", 0},
                                   {"loaded_channels", json::array()}}}});
        REQUIRE(backend.get_current_action() == helix::AmsAction::ERROR);
        CHECK(backend.clear_fault(0).result == helix::AmsResult::NOT_SUPPORTED);
        CHECK(backend.get_current_action() == helix::AmsAction::ERROR);
    }
    CHECK(backend.captured_gcodes.empty());
}

TEST_CASE("AD5X IFS module activity tracks an externally-started op",
          "[ams][ad5x_ifs][ifs_module]") {
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;

    // A slicer's T1 or a console IFS_LOAD sets no tracker and installs no ack
    // callback here — the board's activity is the only signal it produces.
    backend.fire_status(module_ifs_frame(0, {}, "loading"));
    CHECK(backend.get_current_action() == helix::AmsAction::LOADING);

    backend.fire_status(module_ifs_frame(0, {}, "ready"));
    CHECK(backend.get_current_action() == helix::AmsAction::IDLE);

    backend.fire_status(module_ifs_frame(0, {}, "unloading"));
    CHECK(backend.get_current_action() == helix::AmsAction::UNLOADING);
}

TEST_CASE("AD5X IFS module names a lane for a toolhead unload, or asks",
          "[ams][ad5x_ifs][ifs_module][1324]") {
    struct Row {
        const char* name;
        int active; // the module's active_channel
        std::vector<int> lanes;
        int at_hub;                    // with ifs_loaded=0; -1 = no record at all
        std::optional<int> remembered; // 0-based
        std::vector<int> question;     // lanes offered
        bool confirm_clear;
        int ask;                       // unload_filament argument
        std::vector<std::string> sent; // empty = refused, nothing sent
    };
    const std::string clear220 = "_IFS_SENSOR_RESUME\n_IFS_CLEAR_EXTRUDER TEMP=220";
    const std::vector<std::string> lane1{"IFS_UNLOAD SLOT=1"};
    const std::vector<std::string> lane2{"IFS_UNLOAD SLOT=2"};
    const std::vector<std::string> lane3{"IFS_UNLOAD SLOT=3"};
    const std::vector<std::string> refused;
    const int clear = helix::kClearToolheadSlot;
    const Row rows[] = {
        {"remembered lane", 0, {1, 2}, -1, 1, {}, false, -1, lane2},
        {"nothing remembered", 0, {1, 2}, -1, {}, {0, 1}, false, -1, refused},
        {"remembered lane emptied", 0, {1, 2}, -1, 3, {0, 1}, false, -1, refused},
        {"explicit lane", 0, {1, 2}, -1, {}, {0, 1}, false, 0, lane1},
        {"a seated lane is no question", 2, {1, 2}, -1, {}, {}, false, -1, lane2},
        {"at-hub lane", 0, {1, 2, 3}, 2, {}, {}, false, -1, lane2},
        {"at-hub lane emptied", 0, {1, 3}, 2, {}, {0, 2}, false, -1, refused},
        {"one lane is confirmed", 0, {3}, 0, {}, {2}, false, -1, refused},
        {"the confirmed lane", 0, {3}, 0, {}, {2}, false, 2, lane3},
        {"clear the extruder alone", 0, {1, 2}, 0, {}, {0, 1}, false, clear, {clear220}},
        {"a clear is never unasked", 0, {}, 0, {}, {}, true, -1, refused},
        {"a confirmed clear", 0, {}, 0, {}, {}, true, clear, {clear220}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<TestableModuleBackend> backend;
        backend.fire_status(module_ifs_frame(row.active, row.lanes));
        if (row.at_hub >= 0) {
            backend.fire_status(
                make_save_variables(json{{"ifs_loaded", 0}, {"ifs_at_hub", row.at_hub}}));
        }
        Ad5xIfsTestAccess::set_head_switch(backend, true, true);
        Ad5xIfsTestAccess::set_head_filament(backend, true);
        Ad5xIfsTestAccess::set_persisted_seated_slot(backend, row.remembered);
        REQUIRE(Ad5xIfsTestAccess::module_live(backend));
        REQUIRE((backend.get_current_slot() >= 0) == (row.active > 0));
        backend.captured_gcodes.clear();

        const helix::UnloadLaneQuestion question = backend.unload_lane_question();
        CHECK(question.lanes == row.question);
        CHECK(question.confirm_clear_toolhead == row.confirm_clear);
        const helix::AmsError err = backend.unload_filament(row.ask);
        CHECK(err.success() == !row.sent.empty());
        if (row.confirm_clear && row.sent.empty()) {
            CHECK(err.result == helix::AmsResult::WRONG_STATE);
        }
        CHECK(backend.captured_gcodes == row.sent);
        if (row.sent.empty()) {
            CHECK(backend.get_current_action() == helix::AmsAction::IDLE);
        } else if (row.ask == clear) {
            CHECK(backend.get_current_action() != helix::AmsAction::IDLE);
        }
    }
}

namespace {

using Verdict = AmsBackendAd5xIfs::UnloadLaneVerdict;

AmsBackendAd5xIfs::UnloadLaneDecision table_verdict(bool module, int recorded, int at_hub,
                                                    std::array<bool, 4> present, bool head) {
    AmsBackendAd5xIfs::UnloadLaneInputs in;
    in.module = module;
    in.recorded_lane = recorded;
    in.at_hub_lane = at_hub;
    std::copy(present.begin(), present.end(), in.present.begin());
    in.head_loaded = head;
    return AmsBackendAd5xIfs::decide_unload_lane(in);
}

} // namespace

TEST_CASE("AD5X IFS decides how a toolhead unload finds its lane", "[ams][ad5x_ifs][1324]") {
    enum Fw { Both, Module, Zmod };
    struct Row {
        const char* name;
        Fw firmware;
        int recorded;
        int at_hub;
        std::array<bool, 4> present;
        bool head;
        Verdict verdict;
        int lane; // checked for a lane verdict
    };
    const Row rows[] = {
        {"empty head", Both, 1, 1, {1, 1, 0, 0}, false, Verdict::NotToolhead, -1},
        {"a record names the lane, even one reading empty",
         Both,
         2,
         0,
         {1, 0, 0, 0},
         true,
         Verdict::UnloadLane,
         2},
        {"one lane is confirmed", Both, -1, -1, {0, 0, 1, 0}, true, Verdict::ConfirmLane, 2},
        {"several lanes are picked from", Both, -1, -1, {1, 0, 1, 1}, true, Verdict::PickLane, -1},
        {"no lane", Both, -1, -1, {0, 0, 0, 0}, true, Verdict::ConfirmClear, -1},
        {"at-hub lane", Module, -1, 3, {1, 0, 0, 1}, true, Verdict::UnloadLane, 3},
        {"a record outranks the at-hub lane",
         Module,
         0,
         3,
         {1, 0, 0, 1},
         true,
         Verdict::UnloadLane,
         0},
        {"empty at-hub lane, two others", Module, -1, 3, {1, 1, 0, 0}, true, Verdict::PickLane, -1},
        {"empty at-hub lane, none", Module, -1, 3, {0, 0, 0, 0}, true, Verdict::ConfirmClear, -1},
        {"native ZMOD has no at-hub record",
         Zmod,
         -1,
         3,
         {0, 0, 0, 1},
         true,
         Verdict::ConfirmLane,
         3},
        {"out-of-range at-hub lane", Module, -1, 7, {1, 0, 0, 0}, true, Verdict::ConfirmLane, 0},
    };
    for (const auto& row : rows) {
        for (const bool module : {true, false}) {
            if (row.firmware != Both && (row.firmware == Module) != module) {
                continue;
            }
            CAPTURE(row.name, module);
            const auto d = table_verdict(module, row.recorded, row.at_hub, row.present, row.head);
            CHECK(d.verdict == row.verdict);
            if (row.verdict != Verdict::NotToolhead && row.verdict != Verdict::ConfirmClear) {
                CHECK(d.lane == row.lane);
            }
        }
    }
}

namespace {

/// The module with filament at the head and nothing recorded in ifs_loaded.
void seat_unrecorded_module(helix::test::StartedBackend<TestableModuleBackend>& backend,
                            std::vector<int> lanes, int at_hub) {
    backend.fire_status(module_ifs_frame(0, std::move(lanes)));
    backend.fire_status(
        json{{"save_variables", {{"variables", {{"ifs_loaded", 0}, {"ifs_at_hub", at_hub}}}}}});
    Ad5xIfsTestAccess::set_head_switch(backend, true, true);
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::set_persisted_seated_slot(backend, std::nullopt);
    REQUIRE(Ad5xIfsTestAccess::module_live(backend));
    REQUIRE(backend.get_current_slot() < 0);
    backend.captured_gcodes.clear();
}

} // namespace

TEST_CASE("AD5X IFS module clear of the extruder keeps a heat target and needs filament",
          "[ams][ad5x_ifs][ifs_module][1324]") {
    helix::test::StartedBackend<TestableModuleBackend> backend;
    SECTION("a nozzle the user already heated keeps its target") {
        seat_unrecorded_module(backend, {}, /*at_hub=*/0);
        backend.fire_status(json{{"extruder", {{"target", 255.0}, {"temperature", 30.0}}}});
        REQUIRE(backend.unload_filament(helix::kClearToolheadSlot).success());
        CHECK(backend.captured_gcodes ==
              std::vector<std::string>{"_IFS_SENSOR_RESUME\n_IFS_CLEAR_EXTRUDER TEMP=255"});
    }
    SECTION("an empty head has nothing to clear") {
        seat_unrecorded_module(backend, {1, 2}, /*at_hub=*/0);
        Ad5xIfsTestAccess::set_head_switch(backend, true, false);
        Ad5xIfsTestAccess::set_head_filament(backend, false);
        CHECK(backend.unload_lane_question().lanes.empty());
        CHECK_FALSE(backend.unload_filament(helix::kClearToolheadSlot).success());
        CHECK(backend.captured_gcodes.empty());
    }
    SECTION("an empty head never turns the clear into a cold eject of the recorded lane") {
        seat_unrecorded_module(backend, {1, 2}, /*at_hub=*/0);
        backend.fire_status(make_save_variables(json{{"ifs_loaded", 2}}));
        Ad5xIfsTestAccess::set_head_switch(backend, true, false);
        Ad5xIfsTestAccess::set_head_filament(backend, false);
        REQUIRE(Ad5xIfsTestAccess::seated_chan(backend) == 2);
        const helix::AmsError err = backend.unload_filament(helix::kClearToolheadSlot);
        CHECK_FALSE(err.success());
        CHECK(err.result == helix::AmsResult::WRONG_STATE);
        CHECK(backend.captured_gcodes.empty());
    }
}

TEST_CASE("AD5X IFS module ops dispatch the module's macros", "[ams][ad5x_ifs][ifs_module]") {
    helix::test::StartedBackend<TestableModuleBackend> backend;
    // Seat lane 2 so the unload routes to the toolhead, not a cold eject.
    backend.fire_status(module_ifs_frame(2, {1, 2}));
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    REQUIRE(backend.get_current_slot() == 1);
    backend.captured_gcodes.clear();

    SECTION("load") {
        REQUIRE(backend.load_filament(2).success());
        CHECK(backend.has_gcode("IFS_LOAD SLOT=3"));
        CHECK_FALSE(backend.has_gcode_containing("INSERT_PRUTOK_IFS"));
    }
    SECTION("toolhead unload") {
        REQUIRE(backend.unload_filament(1).success());
        CHECK(backend.has_gcode("IFS_UNLOAD SLOT=2"));
        CHECK_FALSE(backend.has_gcode_containing("_IFS_REMOVE_CURRENT_PRUTOK"));
    }
    SECTION("unload whatever is active names the active lane") {
        REQUIRE(backend.unload_filament(-1).success());
        CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_UNLOAD SLOT=2"});
    }
    SECTION("cold lane eject") {
        REQUIRE(backend.eject_lane(0).success());
        CHECK(backend.has_gcode("IFS_EJECT SLOT=1"));
        CHECK_FALSE(backend.has_gcode_containing("IFS_F11"));
    }
    SECTION("tool change uses the slicer spelling") {
        REQUIRE(backend.change_tool(1).success());
        CHECK(backend.has_gcode("T1"));
        CHECK_FALSE(backend.has_gcode_containing("A_CHANGE_FILAMENT"));
    }
    SECTION("fault recovery and abort use the module's commands") {
        REQUIRE(backend.recover().success());
        CHECK(backend.has_gcode("IFS_RESET_DRIVER"));
        // A timed-out operation leaves the ERROR an abort answers.
        Ad5xIfsTestAccess::set_action(backend, helix::AmsAction::LOADING);
        Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(120));
        REQUIRE(backend.get_current_action() == helix::AmsAction::ERROR);
        REQUIRE(backend.cancel().success());
        CHECK(backend.has_gcode("IFS_STOP"));
        CHECK_FALSE(backend.has_gcode_containing("IFS_UNLOCK"));
    }
    SECTION("load-free slot selection is declined, not fed") {
        const auto err = backend.select_slot(0);
        REQUIRE_FALSE(err.success());
        CHECK(err.result == helix::AmsResult::NOT_SUPPORTED);
        CHECK(backend.captured_gcodes.empty());
    }
    SECTION("an edit goes out as IFS_SET_MATERIAL and writes its record once") {
        // What the firmware cannot carry (the brand) is what the record is for.
        helix::SlotInfo info = backend.get_slot_info(1);
        info.color_rgb = 0x7EC8E3;
        info.material = "PLA";
        info.brand = "Polymaker";
        const size_t posts = backend.wire().fake_client().rpc_count("server.database.post_item");
        REQUIRE(helix::test::apply_edit(backend, 1, info).success());
        // Bare hex: Klipper reads '#' as a comment. SLOT is 1-based.
        CHECK(backend.has_gcode("IFS_SET_MATERIAL SLOT=2 TYPE=PLA COLOR=7EC8E3"));
        CHECK(backend.wire().fake_client().rpc_count("server.database.post_item") == posts + 1);
    }
    SECTION("the ZMOD polls stand down") {
        // A toolhead unload asks for a GET_ZCOLOR re-read unconditionally.
        const auto before = Ad5xIfsTestAccess::zcolor_schedule_count(backend);
        REQUIRE(backend.unload_filament(1).success());
        CHECK(Ad5xIfsTestAccess::zcolor_schedule_count(backend) == before);
        // A manual resync re-reads no IFS state, only the lane records.
        const size_t reads = backend.wire().fake_client().rpc_count("server.database.get_item");
        backend.request_resync();
        CHECK(Ad5xIfsTestAccess::zcolor_schedule_count(backend) == before);
        CHECK(backend.wire().fake_client().rpc_count("server.database.get_item") > reads);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AD5X IFS: a table collapsing every tool onto one lane says nothing",
                 "[ams][ad5x_ifs][ifs_module][provenance][1422]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);

    auto owned = std::make_unique<helix::test::WiredBackend<AmsBackendAd5xIfs>>();
    auto* backend = owned.get();
    ams.set_backend(std::move(owned));
    REQUIRE(backend->start().success());

    // A plugin table that names port 1 for every tool. This backend does not
    // echo its table back from the printer and no tool has been aimed at a lane
    // from our UI, so nothing stands behind the shape — and a routing carrying
    // no per-tool information must leave the file's own palette alone rather
    // than paint a four-color model in one lane's purple.
    Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(*backend, false);
    backend->fire_status(make_save_variables(json{{"bambufy_tools", json::array({1, 1, 1, 1})}}));
    backend->fire_status(module_ifs_frame(1, {1, 2, 3, 4}));
    backend->fire_status(module_labeled_materials_frame());

    const std::vector<int> collapsed{0, 0, 0, 0};
    REQUIRE(backend->get_tool_mapping() == collapsed);
    REQUIRE(backend->tool_mapping_origin() == helix::printer::ToolMappingOrigin::Unvouched);
    CHECK(ams.routed_tool_colors().empty());

    ams.clear_backends();
    ams.deinit_subjects();
}

// A firmware that writes lane_data itself (helix::lane_writer)

namespace {

json plugins_frame(const char* api_version) {
    return json{{"ad5x_plugins", {{"api_version", api_version}, {"enabled", json::array()}}}};
}

helix::PrinterDiscovery module_discovery(bool with_plugins) {
    helix::PrinterDiscovery hw;
    std::vector<std::string> objects{"toolhead", "extruder", "save_variables", "ifs",
                                     "ifs_materials"};
    if (with_plugins) {
        objects.emplace_back("ad5x_plugins");
    }
    hw.set_printer_objects(objects);
    return hw;
}

/// A module backend wired, registered (so its lanes file), told what the
/// objects list holds, and started.
struct LaneWriterRig {
    explicit LaneWriterRig(bool with_plugins) : backend(*registered) {
        backend.set_discovery(module_discovery(with_plugins));
        REQUIRE(backend.start().success());
        helix::ui::UpdateQueue::instance().drain();
    }
    /// The namespaces every database write so far went to.
    std::vector<std::string> written_namespaces() {
        std::vector<std::string> out;
        for (const auto& call : backend.wire().fake_client().rpc_calls) {
            if (call.method == "server.database.post_item") {
                out.push_back(helix::json_util::safe_string(call.params, "namespace"));
            }
        }
        return out;
    }
    bool wrote_to(const std::string& ns) {
        const auto all = written_namespaces();
        return std::find(all.begin(), all.end(), ns) != all.end();
    }
    helix::test::RegisteredBackend<helix::test::WiredBackend<TestableModuleBackend>> registered;
    helix::test::WiredBackend<TestableModuleBackend>& backend;
};

/// The writes so far to @p ns, as {key, value}.
std::vector<std::pair<std::string, json>> writes_to(LaneWriterRig& rig, const std::string& ns) {
    std::vector<std::pair<std::string, json>> out;
    for (const auto& call : rig.backend.wire().fake_client().rpc_calls) {
        if (call.method == "server.database.post_item" &&
            helix::json_util::safe_string(call.params, "namespace") == ns) {
            out.emplace_back(helix::json_util::safe_string(call.params, "key"),
                             call.params.contains("value") ? call.params["value"] : json());
        }
    }
    return out;
}

/// The queries for who writes lane_data: the ones naming ad5x_plugins.
std::vector<const helix::test::FakeMoonrakerClient::RpcCall*>
lane_writer_queries(LaneWriterRig& rig) {
    std::vector<const helix::test::FakeMoonrakerClient::RpcCall*> out;
    for (const auto& call : rig.backend.wire().fake_client().rpc_calls) {
        if (call.method == "printer.objects.query" && call.params.contains("objects") &&
            call.params["objects"].contains("ad5x_plugins")) {
            out.push_back(&call);
        }
    }
    return out;
}

helix::SlotInfo linked_spool_edit() {
    helix::SlotInfo info;
    info.color_rgb = 0x7EC8E3;
    info.material = "PLA";
    info.brand = "Polymaker";
    info.spool_name = "Matte PLA";
    info.spoolman_id = 42;
    return info;
}

} // namespace

TEST_CASE("AD5X IFS on a firmware that writes lane_data sends the whole slot identity",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    rig.backend.fire_status(plugins_frame("1.12"));
    rig.backend.fire_status(module_ifs_frame(0, {1, 2, 3, 4}));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(rig.backend.firmware_writes_lane_records() == true);

    SECTION("a Generic preset goes out empty, temperatures the edit left alone not at all") {
        REQUIRE(helix::test::apply_edit(rig.backend, 1, linked_spool_edit()).success());
        CHECK(rig.backend.captured_gcodes ==
              std::vector<std::string>{"IFS_SET_MATERIAL SLOT=2 TYPE=PLA COLOR=7EC8E3 SPOOL_ID=42 "
                                       "VENDOR=\"Polymaker\" NAME=\"Matte PLA\" FILAMENT_ID="});
    }
    SECTION("a product's Orca id and set temperatures go out") {
        helix::SlotInfo info = linked_spool_edit();
        info.spoolman_orca_filament_id = "GFL99";
        info.bed_temp = 65;
        info.nozzle_temp_min = 210;
        info.nozzle_temp_max = 220;
        REQUIRE(helix::test::apply_edit(rig.backend, 1, info).success());
        CHECK(rig.backend.captured_gcodes ==
              std::vector<std::string>{"IFS_SET_MATERIAL SLOT=2 TYPE=PLA COLOR=7EC8E3 SPOOL_ID=42 "
                                       "VENDOR=\"Polymaker\" NAME=\"Matte PLA\" "
                                       "FILAMENT_ID=\"GFL99\" BED_TEMP=65 TEMP=215"});

        // The next edit keeps them: the printer keeps its own.
        info.color_rgb = 0x112233;
        REQUIRE(helix::test::apply_edit(rig.backend, 1, info).success());
        REQUIRE(rig.backend.captured_gcodes.size() == 2);
        CHECK(rig.backend.captured_gcodes[1].find("TEMP=") == std::string::npos);

        // An edit that clears them sends them empty.
        info.bed_temp = 0;
        info.nozzle_temp_min = 0;
        info.nozzle_temp_max = 0;
        REQUIRE(helix::test::apply_edit(rig.backend, 1, info).success());
        REQUIRE(rig.backend.captured_gcodes.size() == 3);
        const std::string& cleared = rig.backend.captured_gcodes[2];
        CHECK(cleared.substr(cleared.size() - 16) == " BED_TEMP= TEMP=");
    }

    // Our own notes go to the private namespace; lane_data is the firmware's.
    CHECK(rig.wrote_to(AmsBackendAd5xIfs::kOverrideNamespace));
    CHECK_FALSE(rig.wrote_to("lane_data"));
}

TEST_CASE("AD5X IFS refuses an edit until the firmware says who writes lane_data",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    rig.backend.fire_status(module_ifs_frame(0, {1, 2, 3, 4}));
    rig.backend.fire_status(module_materials_frame());
    const helix::AmsError refused = helix::test::apply_edit(rig.backend, 1, linked_spool_edit());
    helix::ui::UpdateQueue::instance().drain();

    CHECK(refused.result == helix::AmsResult::BUSY);
    CHECK_FALSE(rig.backend.firmware_writes_lane_records().has_value());
    CHECK(rig.written_namespaces().empty());
    CHECK(rig.backend.captured_gcodes.empty());

    // Once it has said, the same edit goes out as it now must.
    rig.backend.fire_status(plugins_frame("1.12"));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(helix::test::apply_edit(rig.backend, 1, linked_spool_edit()).success());
    REQUIRE(rig.backend.captured_gcodes.size() == 1);
    CHECK(rig.backend.captured_gcodes.front().rfind(
              "IFS_SET_MATERIAL SLOT=2 TYPE=PLA COLOR=7EC8E3 SPOOL_ID=42 ", 0) == 0);
    CHECK_FALSE(rig.wrote_to("lane_data"));
}

TEST_CASE_METHOD(LVGLTestFixture, "AD5X IFS asks again when the lane_data writer query fails",
                 "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    REQUIRE(lane_writer_queries(rig).size() == 1);
    // Each ask carries its own short timeout.
    CHECK(lane_writer_queries(rig).back()->timeout_ms ==
          AmsBackendAd5xIfs::kLaneWriterQueryTimeoutMs);
    const auto fail_last = [&rig](const MoonrakerError& err) {
        lane_writer_queries(rig).back()->error_cb(err);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    const auto wait_ms = [this](int ms) {
        process_lvgl(ms);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    const MoonrakerError timed_out = MoonrakerError::timeout("printer.objects.query", 5000);

    SECTION("a failed ask waits before it asks again, and an answer opens the store") {
        fail_last(timed_out);
        CHECK(lane_writer_queries(rig).size() == 1);
        wait_ms(AmsBackendAd5xIfs::kLaneWriterRetryDelaysMs[0] + 100);
        const auto queries = lane_writer_queries(rig);
        REQUIRE(queries.size() == 2);
        CHECK_FALSE(rig.backend.firmware_writes_lane_records().has_value());
        queries.back()->success_cb(json{{"result", {{"status", plugins_frame("1.12")}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(rig.backend.firmware_writes_lane_records() == true);
    }
    SECTION("asks that keep failing leave HelixScreen the writer once the waits run out") {
        for (const uint32_t delay : AmsBackendAd5xIfs::kLaneWriterRetryDelaysMs) {
            fail_last(timed_out);
            CHECK_FALSE(rig.backend.firmware_writes_lane_records().has_value());
            wait_ms(static_cast<int>(delay) + 100);
        }
        CHECK(lane_writer_queries(rig).size() ==
              AmsBackendAd5xIfs::kLaneWriterRetryDelaysMs.size() + 1);
        fail_last(timed_out);
        CHECK(rig.backend.firmware_writes_lane_records() == false);
    }
    SECTION("Klipper not ready is no answer: the ask waits for it") {
        for (int i = 0; i < 6; ++i) {
            fail_last(
                MoonrakerError::not_ready("printer.objects.query", "Klippy host not connected"));
            wait_ms(20000);
        }
        CHECK(lane_writer_queries(rig).size() == 1);
        CHECK_FALSE(rig.backend.firmware_writes_lane_records().has_value());
        REQUIRE(rig.backend.wire().fake_client().fire_notification("notify_klippy_ready",
                                                                   json::object()));
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(lane_writer_queries(rig).size() == 2);
    }
    SECTION("a reply without the version leaves HelixScreen the writer") {
        lane_writer_queries(rig).back()->success_cb(
            json{{"result", {{"status", {{"ad5x_plugins", json::object()}}}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(rig.backend.firmware_writes_lane_records() == false);
        rig.backend.fire_status(module_ifs_frame(0, {1, 2, 3, 4}));
        REQUIRE(helix::test::apply_edit(rig.backend, 1, linked_spool_edit()).success());
        CHECK(rig.wrote_to("lane_data"));
    }
}

TEST_CASE("AD5X IFS decides who writes lane_data from the plugin version",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    struct Row {
        const char* name;
        bool with_plugins;
        std::vector<const char*> versions;
        bool restart; // stop and start after the first version
        bool firmware_writes;
    };
    const Row rows[] = {
        {"below the version that writes it", true, {"1.11"}, false, false},
        {"no such firmware", false, {}, false, false},
        {"kept for the session", true, {"1.12", "1.11"}, false, true},
        {"asked again after stop and start", true, {"1.12", "1.11"}, true, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        LaneWriterRig rig(row.with_plugins);
        for (size_t i = 0; i < row.versions.size(); ++i) {
            if (row.restart && i == 1) {
                rig.backend.stop();
                CHECK_FALSE(rig.backend.firmware_writes_lane_records().has_value());
                REQUIRE(rig.backend.start().success());
                helix::ui::UpdateQueue::instance().drain_until_empty();
                CHECK_FALSE(rig.backend.firmware_writes_lane_records().has_value());
            }
            rig.backend.fire_status(plugins_frame(row.versions[i]));
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
        CHECK(rig.backend.firmware_writes_lane_records().value_or(!row.firmware_writes) ==
              row.firmware_writes);
        if (row.restart) {
            continue;
        }
        rig.backend.fire_status(module_ifs_frame(0, {1, 2, 3, 4}));
        helix::ui::UpdateQueue::instance().drain_until_empty();

        REQUIRE(helix::test::apply_edit(rig.backend, 1, linked_spool_edit()).success());
        CHECK(rig.wrote_to("lane_data") == !row.firmware_writes);
        CHECK(rig.wrote_to(AmsBackendAd5xIfs::kOverrideNamespace) == row.firmware_writes);
        if (!row.firmware_writes) {
            CHECK(rig.backend.captured_gcodes ==
                  std::vector<std::string>{"IFS_SET_MATERIAL SLOT=2 TYPE=PLA COLOR=7EC8E3"});
        }
    }
}

namespace {

/// An `ifs_materials` frame of a firmware that keeps each slot's identity:
/// slot 1 linked to spool @p spool_id, the others unset.
json identity_materials_frame(int spool_id, const char* vendor, const char* name) {
    const json unset{{"spool_id", nullptr},
                     {"vendor", nullptr},
                     {"name", nullptr},
                     {"filament_id", nullptr},
                     {"bed_temp", nullptr}};
    json slots = json::object();
    for (const char* n : {"1", "2", "3", "4"}) {
        slots[n] = json{{"type", "PLA"}, {"color", "#A03CF7"}, {"temp", 220.0}};
        slots[n].update(unset);
    }
    slots["1"].update(json{{"spool_id", spool_id},
                           {"vendor", vendor},
                           {"name", name},
                           {"filament_id", "OFDSrzZ8"},
                           {"bed_temp", 60.0}});
    return json{{"ifs_materials", {{"available", true}, {"channel_count", 4}, {"slots", slots}}}};
}

} // namespace

TEST_CASE("AD5X IFS reads the spool link from the firmware's status",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    const auto fire = [&rig](const json& frame) {
        rig.backend.fire_status(frame);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    // The first frame lands before the plugin version is known, and the status
    // sends a slot again only when it changes.
    fire(module_ifs_frame(0, {1, 2, 3, 4}));
    fire(identity_materials_frame(7, "Polymaker", "Galaxy"));
    CHECK(rig.backend.get_slot_info(0).spoolman_id != 7);

    fire(plugins_frame("1.12"));
    helix::SlotInfo slot = rig.backend.get_slot_info(0);
    CHECK(slot.spoolman_id == 7);
    CHECK(slot.brand == "Polymaker");
    CHECK(slot.spool_name == "Galaxy");
    CHECK(slot.material == "PLA");

    // A later frame naming another spool is the reading at once.
    fire(identity_materials_frame(9, "Elegoo", "Rapid"));
    slot = rig.backend.get_slot_info(0);
    CHECK(slot.spoolman_id == 9);
    CHECK(slot.brand == "Elegoo");

    // A refused edit leaves the firmware's link once the next frame repaints.
    rig.backend.fail_gcode = true;
    REQUIRE_FALSE(helix::test::apply_edit(rig.backend, 0, linked_spool_edit()).success());
    fire(module_materials_frame());
    CHECK(rig.backend.get_slot_info(0).spoolman_id == 9);
}

namespace {

/// An `ifs_materials` frame of a firmware that keeps each slot's identity:
/// every port in 1..@p ports PLA and unset, with @p stated laid over slot @p port.
json materials_with_identity(int ports, int port, const json& stated) {
    json slots = json::object();
    for (int n = 1; n <= ports; ++n) {
        slots[std::to_string(n)] =
            json{{"type", "PLA"},          {"color", "#A03CF7"}, {"temp", 220.0},
                 {"spool_id", nullptr},    {"vendor", nullptr},  {"name", nullptr},
                 {"filament_id", nullptr}, {"bed_temp", nullptr}};
    }
    slots[std::to_string(port)].update(stated);
    return json{{"ifs_materials", {{"available", true}, {"slots", slots}}}};
}

} // namespace

TEST_CASE("AD5X IFS takes the identity of a port past four from the frame that adds it",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    rig.backend.fire_status(plugins_frame("1.12"));
    helix::ui::UpdateQueue::instance().drain_until_empty();

    json slots = json::array();
    for (int i = 1; i <= 8; ++i) {
        slots.push_back({{"ID", std::to_string(i)},
                         {"Material", "PLA"},
                         {"HEX", "A03CF7"},
                         {"hasFilament", true}});
    }
    json frame = materials_with_identity(8, 6, {{"spool_id", 9}, {"vendor", "Elegoo"}});
    frame["zmod_color"] = {{"ifs", true}, {"channel", 0}, {"color_limit", 8}, {"slots", slots}};
    rig.backend.fire_status(frame);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(rig.backend.get_system_info().total_slots == 8);
    CHECK(rig.backend.get_slot_info(5).spoolman_id == 9);
    CHECK(rig.backend.get_slot_info(5).brand == "Elegoo");
}

TEST_CASE("AD5X IFS compares a bed temperature edit with the one the firmware holds",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    rig.backend.fire_status(plugins_frame("1.12"));
    rig.backend.fire_status(module_ifs_frame(0, {1, 2, 3, 4}));
    helix::SlotInfo info = linked_spool_edit();
    info.bed_temp = 65;
    REQUIRE(helix::test::apply_edit(rig.backend, 1, info).success());
    REQUIRE(rig.backend.captured_gcodes.back().find(" BED_TEMP=65") != std::string::npos);
    // The edit's echo.
    rig.backend.fire_status(materials_with_identity(
        4, 2,
        {{"spool_id", 42}, {"vendor", "Polymaker"}, {"name", "Matte PLA"}, {"bed_temp", 65}}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(rig.backend.get_slot_info(1).bed_temp == 65);

    // Changed to 70 on the printer's own screen: the slot shows it.
    rig.backend.fire_status(materials_with_identity(
        4, 2,
        {{"spool_id", 42}, {"vendor", "Polymaker"}, {"name", "Matte PLA"}, {"bed_temp", 70}}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(rig.backend.get_slot_info(1).bed_temp == 70);

    // Saving 65 again changes the printer's 70, so it goes out.
    REQUIRE(helix::test::apply_edit(rig.backend, 1, info).success());
    CHECK(rig.backend.captured_gcodes.back().find(" BED_TEMP=65") != std::string::npos);
}

TEST_CASE("AD5X IFS shows its own full text for a vendor the command had to strip",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    rig.backend.fire_status(plugins_frame("1.12"));
    rig.backend.fire_status(module_ifs_frame(0, {1, 2, 3, 4}));
    helix::SlotInfo info = linked_spool_edit();
    info.brand = "Bob's";
    info.spool_name = "PLA-CF 15%";
    REQUIRE(helix::test::apply_edit(rig.backend, 1, info).success());

    rig.backend.fire_status(materials_with_identity(
        4, 2, {{"spool_id", 42}, {"vendor", "Bobs"}, {"name", "PLA-CF 15"}}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(rig.backend.get_slot_info(1).brand == "Bob's");
    CHECK(rig.backend.get_slot_info(1).spool_name == "PLA-CF 15%");

    // A vendor the printer states differently is its reading.
    rig.backend.fire_status(materials_with_identity(
        4, 2, {{"spool_id", 42}, {"vendor", "Elegoo"}, {"name", "PLA-CF 15"}}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(rig.backend.get_slot_info(1).brand == "Elegoo");
}

TEST_CASE("AD5X IFS carries its own lane_data notes into an empty private store",
          "[ams][ad5x_ifs][ifs_module][lane_writer]") {
    LaneWriterRig rig(/*with_plugins=*/true);
    const json ours{{"lane", "0"},
                    {"writer", "helixscreen"},
                    {"material", "PLA"},
                    {"color", "#A03CF7"},
                    {"spool_id", 7},
                    {"total_weight_g", 1000.0},
                    {"helix_color_name", "Sunset Violet"}};
    // Kiln may have signed one of ours before it was read: our keys still say whose.
    const json resigned{
        {"lane", "2"}, {"writer", "kiln"}, {"material", "ABS"}, {"helix_catalog_id", "pick-3"}};
    const json kilns{{"lane", "1"}, {"writer", "kiln"}, {"material", "PETG"}};
    rig.backend.wire().respond_to_namespace(
        "lane_data", {{"lane1", ours}, {"lane2", kilns}, {"lane3", resigned}});

    SECTION("an empty private store takes them once") {
        rig.backend.wire().respond_to_namespace(AmsBackendAd5xIfs::kOverrideNamespace,
                                                json::object());
        rig.backend.fire_status(plugins_frame("1.12"));
        helix::ui::UpdateQueue::instance().drain_until_empty();

        auto carried = writes_to(rig, AmsBackendAd5xIfs::kOverrideNamespace);
        std::sort(carried.begin(), carried.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        REQUIRE(carried.size() == 2);
        CHECK(carried[0].first == "lane1");
        CHECK(carried[0].second["helix_color_name"] == "Sunset Violet");
        CHECK(carried[0].second["total_weight_g"] == 1000.0);
        // A private record keeps no spool id: the firmware's is the lane's.
        CHECK(carried[0].second["spool_id"].is_null());
        CHECK(carried[1].first == "lane3");
        CHECK(carried[1].second["helix_catalog_id"] == "pick-3");
        CHECK(writes_to(rig, "lane_data").empty());

        // A later read finds the private store holding them: nothing again.
        rig.backend.request_resync();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(writes_to(rig, AmsBackendAd5xIfs::kOverrideNamespace).size() == 2);
    }
    SECTION("an edit made before lane_data is read keeps its record") {
        rig.backend.wire().respond_to_namespace(AmsBackendAd5xIfs::kOverrideNamespace,
                                                json::object());
        rig.backend.wire().hold_namespace("lane_data");
        rig.backend.fire_status(plugins_frame("1.12"));
        rig.backend.fire_status(module_ifs_frame(0, {1, 2, 3, 4}));
        helix::ui::UpdateQueue::instance().drain_until_empty();

        helix::SlotInfo edit = linked_spool_edit();
        edit.color_name = "Ice Blue";
        REQUIRE(helix::test::apply_edit(rig.backend, 0, edit).success());

        // Now the lane_data read lands, ours for lane 1 among it.
        const helix::test::FakeMoonrakerClient::RpcCall* read = nullptr;
        for (const auto& call : rig.backend.wire().fake_client().rpc_calls) {
            if (call.method == "server.database.get_item" &&
                helix::json_util::safe_string(call.params, "namespace") == "lane_data") {
                read = &call;
            }
        }
        REQUIRE(read != nullptr);
        read->success_cb(json{{"result", {{"value", {{"lane1", ours}, {"lane3", resigned}}}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();

        // Lane 1 holds the edit's record only; lane 3 is carried.
        std::vector<std::string> lane1_names;
        for (const auto& [key, value] : writes_to(rig, AmsBackendAd5xIfs::kOverrideNamespace)) {
            if (key == "lane1") {
                lane1_names.push_back(helix::json_util::safe_string(value, "helix_color_name"));
            }
        }
        CHECK(lane1_names == std::vector<std::string>{"Ice Blue"});
        CHECK(writes_to(rig, AmsBackendAd5xIfs::kOverrideNamespace).size() == 2);
    }
    SECTION("a private store already holding records takes nothing") {
        rig.backend.wire().respond_to_namespace(
            AmsBackendAd5xIfs::kOverrideNamespace,
            {{"lane3", {{"lane", "2"}, {"helix_color_name", "Kept"}}}});
        rig.backend.fire_status(plugins_frame("1.12"));
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(writes_to(rig, AmsBackendAd5xIfs::kOverrideNamespace).empty());
    }
}
