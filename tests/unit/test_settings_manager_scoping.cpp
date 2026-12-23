// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which settings are stored per printer (/printers/<active>/<leaf>) and which
// globally (/<root path>). A key moving between the two leaks one printer's
// setting onto every other, or resets a global preference on every switch.
//
// Live readers follow set_active_printer() at once. Subject-backed values and the
// cached strings follow only the deinit/init pair a printer switch performs, which
// SettingsScopeFixture::switch_to() reproduces.

#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "config.h"
#include "display_numbering.h"
#include "settings_manager.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;

namespace {

constexpr const char* kPrinterA = "printer-a";
constexpr const char* kPrinterB = "printer-b";

// `show_printer_switcher` is a bool SIBLING of the printer objects inside the
// printers map, not a child of one.
json two_printer_config() {
    json c = {{"config_version", kCurrentConfigVersion},
              {"active_printer_id", kPrinterA},
              {"printers",
               {{"show_printer_switcher", false},
                {kPrinterA, {{"moonraker_host", "192.168.1.10"}}},
                {kPrinterB, {{"moonraker_host", "192.168.1.11"}}}}}};
    return c;
}

class SettingsScopeFixture : public HelixTestFixture {
  protected:
    Config* cfg = Config::get_instance();
    SettingsManager& sm = SettingsManager::instance();

    SettingsScopeFixture() {
        ConfigTestAccess::data(*cfg) = two_printer_config();
        ConfigTestAccess::active_printer_id(*cfg) = kPrinterA;
        reload();
    }

    ~SettingsScopeFixture() override {
        // init_subjects() is a one-shot no-op for every later test in the
        // binary, so leaving this test's values in the subjects would leak into
        // them. Rebuild against a cleared config: every read falls back to the
        // built-in default.
        helix::test::reset_config_singleton();
        reload();
    }

    // The subject/member reload half of a printer switch (see file header).
    void reload() {
        sm.deinit_subjects();
        sm.init_subjects();
    }

    // The config-routing half only. Enough for the live readers.
    void activate(const char* id) {
        REQUIRE(cfg->set_active_printer(id));
    }

    // A printer switch as the application performs it.
    void switch_to(const char* id) {
        activate(id);
        reload();
    }

    static std::string a(const std::string& leaf) {
        return std::string("/printers/") + kPrinterA + "/" + leaf;
    }
    static std::string b(const std::string& leaf) {
        return std::string("/printers/") + kPrinterB + "/" + leaf;
    }
};

// Live readers: no subject cache, so routing alone decides the answer

TEST_CASE_METHOD(SettingsScopeFixture,
                 "SettingsManager: console user filters union the global and per-printer layers",
                 "[settings][multi-printer]") {
    // Two layers, read together. The global one exists so a user can mute a
    // pattern everywhere; the per-printer one so a pattern that only makes
    // sense on one machine does not follow them to the next.
    sm.set_console_filter_user_add({"prefix:EVERYWHERE"}, ConsoleFilterScope::Global);
    sm.set_console_filter_user_add({"prefix:A_ONLY"}, ConsoleFilterScope::Printer);
    sm.set_console_filter_user_remove({"substring:GLOBAL_DROP"}, ConsoleFilterScope::Global);
    sm.set_console_filter_user_remove({"substring:A_DROP"}, ConsoleFilterScope::Printer);

    // On A: both layers, global entries first.
    const std::vector<std::string> a_add{"prefix:EVERYWHERE", "prefix:A_ONLY"};
    const std::vector<std::string> a_remove{"substring:GLOBAL_DROP", "substring:A_DROP"};
    CHECK(sm.get_console_filter_user_add() == a_add);
    CHECK(sm.get_console_filter_user_remove() == a_remove);

    activate(kPrinterB);

    // On B: the global entry is still in force, A's per-printer one is not.
    const std::vector<std::string> global_only_add{"prefix:EVERYWHERE"};
    const std::vector<std::string> global_only_remove{"substring:GLOBAL_DROP"};
    CHECK(sm.get_console_filter_user_add() == global_only_add);
    CHECK(sm.get_console_filter_user_remove() == global_only_remove);

    // B writes its own per-printer entry. A's must be unaffected.
    sm.set_console_filter_user_add({"regex:B_ONLY.*"}, ConsoleFilterScope::Printer);
    const std::vector<std::string> b_add{"prefix:EVERYWHERE", "regex:B_ONLY.*"};
    CHECK(sm.get_console_filter_user_add() == b_add);

    activate(kPrinterA);
    CHECK(sm.get_console_filter_user_add() == a_add);

    // Single-layer reads, so a settings UI can show which list an entry is in.
    CHECK(sm.get_console_filter_user_add(ConsoleFilterScope::Global) ==
          std::vector<std::string>{"prefix:EVERYWHERE"});
    CHECK(sm.get_console_filter_user_add(ConsoleFilterScope::Printer) ==
          std::vector<std::string>{"prefix:A_ONLY"});

    // Both layers really are stored in two different places.
    CHECK(cfg->exists("/console/filter_user_add"));
    CHECK(cfg->exists(a("console/filter_user_add")));
    CHECK(cfg->exists(b("console/filter_user_add")));
    CHECK(cfg->exists("/console/filter_user_remove"));
    CHECK(cfg->exists(a("console/filter_user_remove")));
    CHECK_FALSE(cfg->exists(b("console/filter_user_remove")));

    // An entry present in BOTH layers is applied once, not twice — a duplicate
    // regex spec would otherwise be compiled and matched on every console line.
    sm.set_console_filter_user_add({"prefix:EVERYWHERE", "prefix:A_ONLY"},
                                   ConsoleFilterScope::Printer);
    CHECK(sm.get_console_filter_user_add() == a_add);
}

// Cached readers: the subject/member reload is what makes the switch visible

TEST_CASE_METHOD(
    SettingsScopeFixture,
    "SettingsManager: a printer switch reloads per-printer values and keeps global ones",
    "[settings][multi-printer]") {
    sm.set_extrude_speed(17);
    sm.set_chamber_heater_assignment("heater_generic chamber");
    // Defaults to true, so false proves the value crossed the switch.
    sm.set_detection_enabled(false);
    sm.set_scanner_keymap("qwertz");

    switch_to(kPrinterB);

    CHECK(sm.get_extrude_speed() == 5);
    CHECK(sm.get_chamber_heater_assignment() == "auto");
    CHECK_FALSE(sm.get_detection_enabled());
    CHECK(sm.get_scanner_keymap() == "qwertz");

    sm.set_extrude_speed(31);
    sm.set_detection_enabled(true);
    sm.set_scanner_keymap("azerty");

    switch_to(kPrinterA);

    CHECK(sm.get_extrude_speed() == 17);
    CHECK(sm.get_chamber_heater_assignment() == "heater_generic chamber");
    CHECK(sm.get_detection_enabled());
    CHECK(sm.get_scanner_keymap() == "azerty");
}

TEST_CASE_METHOD(SettingsScopeFixture,
                 "SettingsManager: show_printer_switcher is never taken for a printer",
                 "[settings][multi-printer]") {
    sm.set_show_printer_switcher(true);

    auto ids = cfg->get_printer_ids();
    std::sort(ids.begin(), ids.end());
    const std::vector<std::string> expected{kPrinterA, kPrinterB};
    CHECK(ids == expected);
    CHECK_FALSE(cfg->set_active_printer("show_printer_switcher"));
    CHECK(cfg->get_active_printer_id() == kPrinterA);
}

// Every persisting setter once, under printer-a, then where each value landed

TEST_CASE_METHOD(SettingsScopeFixture,
                 "SettingsManager: every accessor writes to its pinned config scope",
                 "[settings][multi-printer]") {
    auto expect_per_printer = [&](const std::string& leaf) {
        INFO("per-printer leaf: " << leaf);
        CHECK(cfg->exists(a(leaf)));          // under the active printer
        CHECK_FALSE(cfg->exists(b(leaf)));    // never written to the other one
        CHECK_FALSE(cfg->exists("/" + leaf)); // and not at the root
    };
    auto expect_global = [&](const std::string& root_ptr) {
        INFO("global pointer: " << root_ptr);
        const std::string leaf = root_ptr.substr(1);
        CHECK(cfg->exists(root_ptr));
        CHECK_FALSE(cfg->exists(a(leaf)));
        CHECK_FALSE(cfg->exists(b(leaf)));
    };

    SECTION("per-printer keys") {
        sm.set_z_movement_style(ZMovementStyle::NOZZLE_MOVES);
        sm.set_extrude_speed(12);
        sm.set_ams_eject_distance(500);
        sm.set_ams_eject_velocity(120);
        sm.set_auto_color_map(true);
        sm.set_unload_after_print(true);
        sm.set_end_of_print_unload_tools(0b0101);
        sm.set_filament_auto_cooldown(false);
        sm.set_hidden_macros({"_HOME_Z"});
        sm.set_chamber_heater_assignment("heater_generic chamber");
        sm.set_chamber_sensor_assignment("temperature_sensor chamber");
        sm.set_toolhead_style(ToolheadStyle::A4T);
        sm.set_detection_policy_u1(1);
        sm.set_belt_layout(3);
        sm.set_motion_show_actual_position(true);
        sm.set_console_filter_user_add({"prefix:HERE"}, ConsoleFilterScope::Printer);
        sm.set_console_filter_user_remove({"prefix:NOT_HERE"}, ConsoleFilterScope::Printer);

        expect_per_printer("z_movement_style");
        expect_per_printer("filament/extrude_speed");
        expect_per_printer("ams/eject_distance");
        expect_per_printer("ams/eject_velocity");
        expect_per_printer("filament/auto_color_map");
        expect_per_printer("ams/unload_after_print");
        expect_per_printer("ams/end_of_print_unload_tools");
        expect_per_printer("filament/auto_cooldown");
        expect_per_printer("macros/hidden");
        expect_per_printer(wizard::CHAMBER_HEATER); // "heaters/chamber"
        expect_per_printer(wizard::CHAMBER_SENSOR); // "temp_sensors/chamber"
        expect_per_printer("appearance/toolhead_style");
        expect_per_printer("detection/policy_u1");
        expect_per_printer("belt_tension/layout");
        expect_per_printer("motion/show_actual_position");
        // The per-printer LAYER of the two-layer console user filters. Its root
        // twin is a real storage location too, so the "not at the root" half of
        // expect_per_printer would be wrong here — assert directly instead.
        CHECK(cfg->exists(a("console/filter_user_add")));
        CHECK_FALSE(cfg->exists(b("console/filter_user_add")));
        CHECK_FALSE(cfg->exists("/console/filter_user_add"));
        CHECK(cfg->exists(a("console/filter_user_remove")));
        CHECK_FALSE(cfg->exists(b("console/filter_user_remove")));
        CHECK_FALSE(cfg->exists("/console/filter_user_remove"));

        // Restore the printer-state capability set_z_movement_style() applied,
        // so the AUTO/kinematics default is what later tests observe.
        sm.set_z_movement_style(ZMovementStyle::AUTO);
    }

    SECTION("global keys") {
        sm.set_show_widget_labels(true);
        sm.set_console_filter_temps(false);
        sm.set_console_filter_firmware_noise(false);
        sm.set_console_filter_user_add({"prefix:FOO"});
        sm.set_console_filter_user_remove({"prefix:BAR"});
        sm.set_detection_enabled(false);
        sm.set_scanner_device_id("1a2b:3c4d");
        sm.set_scanner_device_name("Acme Scanner");
        sm.set_scanner_bt_address("AA:BB:CC:DD:EE:FF");
        sm.set_scanner_keymap("qwertz");
        sm.set_show_printer_switcher(true);

        expect_global("/appearance/show_widget_labels");
        expect_global("/console/filter_temps");
        expect_global("/console/filter_firmware_noise");
        // The global LAYER of the console user filters — the setters default to
        // it, so an unqualified write must still land at the root.
        expect_global("/console/filter_user_add");
        expect_global("/console/filter_user_remove");
        expect_global("/detection/enabled");
        expect_global("/scanner/usb_vendor_product");
        expect_global("/scanner/usb_device_name");
        expect_global("/scanner/bt_address");
        expect_global("/scanner/keymap");

        // Global, but its root pointer starts with /printers, so expect_global's
        // "not under a printer" form does not apply.
        CHECK(cfg->exists("/printers/show_printer_switcher"));
        CHECK_FALSE(cfg->exists(a("show_printer_switcher")));
    }
}

TEST_CASE("SettingsManager: a dropdown index outside the style list reads as Auto",
          "[settings][toolhead]") {
    CHECK(SettingsManager::dropdown_index_to_toolhead_style(-1) == ToolheadStyle::AUTO);
    CHECK(SettingsManager::dropdown_index_to_toolhead_style(kLastToolheadStyle + 1) ==
          ToolheadStyle::AUTO);
    CHECK(SettingsManager::dropdown_index_to_toolhead_style(kLastToolheadStyle) ==
          static_cast<ToolheadStyle>(kLastToolheadStyle));
}

TEST_CASE_METHOD(
    SettingsScopeFixture,
    "SettingsManager: a config reload hands the printer's lane numbering to the labels",
    "[settings][multi-printer]") {
    sm.set_number_lanes_from_zero(true);
    REQUIRE(helix::ui::lane_numbering_from_zero());

    activate(kPrinterB);
    sm.reload_from_config();
    CHECK_FALSE(helix::ui::lane_numbering_from_zero());

    activate(kPrinterA);
    sm.reload_from_config();
    CHECK(helix::ui::lane_numbering_from_zero());

    sm.set_number_lanes_from_zero(false);
}

TEST_CASE_METHOD(SettingsScopeFixture,
                 "SettingsManager: lanes count as the filament system does until the user picks",
                 "[settings][multi-printer][lane-numbering]") {
    struct DefaultReset {
        ~DefaultReset() {
            SettingsManager::instance().set_lane_numbering_default(false);
        }
    } reset;
    const auto shown = [&] { return lv_subject_get_int(sm.subject_number_lanes_from_zero()) != 0; };
    REQUIRE_FALSE(cfg->exists(a("ams/number_lanes_from_zero")));

    SECTION("a stored choice wins over the system's numbering") {
        sm.set_number_lanes_from_zero(false);
        sm.set_lane_numbering_default(true);
        CHECK_FALSE(helix::ui::lane_numbering_from_zero());
        CHECK_FALSE(shown());
        // On another printer, never set, the system's numbering applies.
        switch_to(kPrinterB);
        CHECK(helix::ui::lane_numbering_from_zero());
        switch_to(kPrinterA);
        CHECK_FALSE(helix::ui::lane_numbering_from_zero());
    }

    SECTION("a filament system connecting picks the default, a generic one keeps 1") {
        auto& ams = AmsState::instance();
        ams.init_subjects(false);
        ams.set_backend(std::make_unique<helix::AmsBackendAfc>(nullptr, nullptr));
        ams.sync_from_backend();
        CHECK(helix::ui::lane_numbering_from_zero());
        CHECK(shown());
        // A default shown is not a choice stored.
        CHECK_FALSE(cfg->exists(a("ams/number_lanes_from_zero")));

        ams.set_backend(std::make_unique<helix::printer::AmsBackendCfs>(nullptr, nullptr));
        ams.sync_from_backend();
        CHECK_FALSE(helix::ui::lane_numbering_from_zero());
        ams.set_backend(nullptr);
    }
}

// A temp dir plus HELIX_CONFIG_DIR, so a second Config instance re-reads the
// exact file the singleton saved.
class SettingsPersistenceFixture : public SettingsScopeFixture {
  protected:
    std::string temp_dir;
    std::string config_path;
    std::string saved_config_dir_;
    bool had_config_dir_ = false;

    SettingsPersistenceFixture() {
        temp_dir = (fs::temp_directory_path() / "helix_settings_scope_persist_test").string();
        fs::remove_all(temp_dir);
        fs::create_directories(temp_dir);

        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        setenv("HELIX_CONFIG_DIR", temp_dir.c_str(), 1);

        config_path = temp_dir + "/settings.json";
        ConfigTestAccess::path(*cfg) = config_path;
    }

    ~SettingsPersistenceFixture() override {
        // Runs BEFORE ~SettingsScopeFixture, which resets the singleton's path
        // back into the per-process sandbox.
        fs::remove_all(temp_dir);
        if (had_config_dir_) {
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_CONFIG_DIR");
        }
    }
};

TEST_CASE_METHOD(SettingsPersistenceFixture,
                 "SettingsManager: per-printer and global settings survive a Config re-init",
                 "[settings][multi-printer]") {
    sm.set_extrude_speed(21);
    sm.set_scanner_keymap("qwertz");
    switch_to(kPrinterB);
    sm.set_extrude_speed(44);
    REQUIRE(cfg->save());

    // A fresh Config over the same file: only the serialized layout can satisfy these.
    Config second;
    second.init(config_path);

    CHECK(second.get_active_printer_id() == kPrinterB);
    CHECK(second.get<int>(a("filament/extrude_speed"), -1) == 21);
    CHECK(second.get<int>(b("filament/extrude_speed"), -1) == 44);
    CHECK(second.get<std::string>("/scanner/keymap", "") == "qwertz");
    CHECK_FALSE(second.exists(a("scanner/keymap")));

    second.clear_path();
}

} // namespace

TEST_CASE_METHOD(SettingsScopeFixture,
                 "SettingsManager: AUTO toolhead style comes from the DB, then the AMS backend",
                 "[settings][toolhead]") {
    auto effective = [&](const char* type) {
        cfg->set<std::string>(a(wizard::PRINTER_TYPE), type);
        return sm.get_effective_toolhead_style();
    };
    AmsState::instance().set_backend(nullptr);

    SECTION("the database names the style") {
        CHECK(effective("PFA Micron") == ToolheadStyle::ANTHEAD);
        CHECK(effective("Creality Ender-3 V3") == ToolheadStyle::ENDER3);
    }

    SECTION("a backend hint applies only where the database has no style") {
        AmsState::instance().set_backend(
            std::make_unique<helix::printer::AmsBackendCfs>(nullptr, nullptr));
        CHECK(effective("Some Custom Printer") == ToolheadStyle::CREALITY_K2);
        CHECK(effective("PFA Micron") == ToolheadStyle::ANTHEAD);
    }

    AmsState::instance().set_backend(nullptr);
}
