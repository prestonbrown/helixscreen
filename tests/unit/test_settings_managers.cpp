// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_config_write_counter.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "config.h"
#include "core/notification_threshold.h"
#include "core/subject.h"
#include "logging_init.h"
#include "safety_settings_manager.h"
#include "settings_manager.h"
#include "system/subject_registry.h"
#include "system_settings_manager.h"
#include "wizard_config_paths.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;

// Which settings are stored per printer (/printers/<active>/<leaf>) and which
// globally (/<root path>). A key moving between the two leaks one printer's
// setting onto every other, or resets a global preference on every switch.
//
// Live readers follow set_active_printer() at once. Subject-backed values and the
// cached strings follow only the deinit/init pair a printer switch performs, which
// SettingsScopeFixture::switch_to() reproduces.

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

namespace {

// Seeds the config the load path reads, then rebuilds the subject cache the
// way a printer switch does. init_subjects() is one-shot for the process, so
// the rebuild needs the deinit/init pair — and the destructor must put the
// defaults back, or every later init_subjects() call in the binary no-ops and
// reads this test's values (same hazard as above).
class LoadClampFixture : public HelixTestFixture {
  protected:
    helix::Config* cfg = helix::Config::get_instance();
    helix::SettingsManager& sm = helix::SettingsManager::instance();

    LoadClampFixture() {
        helix::setup_printer_data(
            *cfg,
            {{"motion", {{"jog_speed_xy", 1}, {"jog_speed_z", 999999}, {"turbo_outer", 999.0}}}});
        reload();
    }

    ~LoadClampFixture() override {
        helix::test::reset_config_singleton();
        reload();
    }

    void reload() {
        sm.deinit_subjects();
        sm.init_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(LoadClampFixture, "Out-of-range motion values are clamped, loaded or set",
                 "[settings_motion]") {
    // A hand-edited settings.json.
    CHECK(sm.get_jog_speed_xy() == 60);
    CHECK(sm.get_jog_speed_z() == 60000);
    CHECK(sm.get_jog_distance(helix::JogMode::Turbo, true) == Catch::Approx(200.0f));

    sm.set_jog_speed_z(1500);
    CHECK(sm.get_jog_speed_z() == 1500);
    for (const int ask : {0, 999999}) {
        const int expected = ask == 0 ? 60 : 60000;
        sm.set_jog_speed_xy(ask);
        CHECK(sm.get_jog_speed_xy() == expected);
        sm.set_jog_speed_z(ask);
        CHECK(sm.get_jog_speed_z() == expected);
    }

    sm.set_jog_distance(helix::JogMode::Turbo, true, 25.0f);
    CHECK(sm.get_jog_distance(helix::JogMode::Turbo, true) == Catch::Approx(25.0f));
    sm.set_jog_distance(helix::JogMode::Turbo, true, 0.0f);
    CHECK(sm.get_jog_distance(helix::JogMode::Turbo, true) == Catch::Approx(0.01f));
    sm.set_jog_distance(helix::JogMode::Turbo, true, 999.0f);
    // The persisted value: the getter clamps on read and would mask the write clamp.
    CHECK(cfg->get<float>(cfg->df() + "motion/turbo_outer") == Catch::Approx(200.0f));

    sm.set_jog_distance(helix::JogMode::Fine, false, 5.0f);
    sm.reset_jog_distances();
    CHECK(sm.get_jog_distance(helix::JogMode::Fine, false) == Catch::Approx(0.1f));
}

TEST_CASE_METHOD(LVGLTestFixture, "SafetySettingsManager default values after init",
                 "[safety_settings]") {
    // ERASE the sections rather than pre-seed them: a seeded key is read straight back and
    // the compiled-in fallbacks never run. Erasing also keeps this independent of the
    // set/get case, which persists into the same Config singleton.
    auto& config_data = ConfigTestAccess::data(*Config::get_instance());
    config_data.erase("safety");
    config_data.erase("notifications");

    auto& m = SafetySettingsManager::instance();
    m.deinit_subjects();
    m.init_subjects();

    CHECK(m.get_estop_require_confirmation());
    CHECK_FALSE(m.get_cancel_escalation_enabled());
    CHECK(m.get_cancel_escalation_timeout_seconds() == 30);
    CHECK(m.get_macro_require_confirmation());
    // Bypassing min_extrude_temp is opt-in, for macros that heat the nozzle (#978).
    CHECK_FALSE(m.get_allow_cold_extrude());
    CHECK(m.get_tool_change_require_confirmation());
    CHECK(m.get_motors_off_require_confirmation());
    CHECK(m.get_power_require_confirmation());
    CHECK(m.get_power_target() == PowerTarget::Ask);
    // "All": the gate suppresses nothing out of the box (#1213).
    CHECK(m.get_min_toast_severity() == 0);
    CHECK(helix::ui::notifications::get_min_toast_severity_cache() == 0);

    m.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "SafetySettingsManager set values read back everywhere",
                 "[safety_settings]") {
    using M = SafetySettingsManager;
    struct Row {
        const char* name;
        void (*set)(M&, int);
        int (*get)(M&);
        int (*shown)(M&); // what the UI or the toast gate reads
        int value;
        int stored;
        int expected_shown;
    };
    const auto set_estop = [](M& m, int v) { m.set_estop_require_confirmation(v != 0); };
    const auto get_estop = [](M& m) { return int(m.get_estop_require_confirmation()); };
    const auto estop = [](M& m) {
        return int(lv_subject_get_int(m.subject_estop_require_confirmation()));
    };
    const auto set_esc = [](M& m, int v) { m.set_cancel_escalation_enabled(v != 0); };
    const auto get_esc = [](M& m) { return int(m.get_cancel_escalation_enabled()); };
    const auto esc = [](M& m) {
        return int(lv_subject_get_int(m.subject_cancel_escalation_enabled()));
    };
    const auto set_cold = [](M& m, int v) { m.set_allow_cold_extrude(v != 0); };
    const auto get_cold = [](M& m) { return int(m.get_allow_cold_extrude()); };
    const auto cold = [](M& m) { return int(lv_subject_get_int(m.subject_allow_cold_extrude())); };
    const auto set_wait = [](M& m, int v) { m.set_cancel_escalation_timeout_seconds(v); };
    const auto get_wait = [](M& m) { return int(m.get_cancel_escalation_timeout_seconds()); };
    // The subject holds the dropdown index, not the seconds.
    const auto wait = [](M& m) {
        return int(lv_subject_get_int(m.subject_cancel_escalation_timeout()));
    };
    const auto set_toast = [](M& m, int v) { m.set_min_toast_severity(v); };
    const auto get_toast = [](M& m) { return int(m.get_min_toast_severity()); };
    const auto toast = [](M&) {
        return int(helix::ui::notifications::get_min_toast_severity_cache());
    };

    const Row rows[] = {
        {"estop on", set_estop, get_estop, estop, 1, 1, 1},
        {"estop off", set_estop, get_estop, estop, 0, 0, 0},
        {"escalation on", set_esc, get_esc, esc, 1, 1, 1},
        {"escalation off", set_esc, get_esc, esc, 0, 0, 0},
        {"cold extrude on", set_cold, get_cold, cold, 1, 1, 1},
        {"cold extrude off", set_cold, get_cold, cold, 0, 0, 0},
        {"wait 15", set_wait, get_wait, wait, 15, 15, 0},
        {"wait 30", set_wait, get_wait, wait, 30, 30, 1},
        {"wait 60", set_wait, get_wait, wait, 60, 60, 2},
        {"wait 120", set_wait, get_wait, wait, 120, 120, 3},
        // Other values snap up to the next bucket, and 120 is the last.
        {"wait 10", set_wait, get_wait, wait, 10, 15, 0},
        {"wait 20", set_wait, get_wait, wait, 20, 30, 1},
        {"wait 45", set_wait, get_wait, wait, 45, 60, 2},
        {"wait 90", set_wait, get_wait, wait, 90, 120, 3},
        {"wait 200", set_wait, get_wait, wait, 200, 120, 3},
        {"toast level 2", set_toast, get_toast, toast, 2, 2, 2},
        {"toast level 1", set_toast, get_toast, toast, 1, 1, 1},
        {"toast level 0", set_toast, get_toast, toast, 0, 0, 0},
        // A corrupt value clamps to "All" rather than silently suppressing.
        {"toast level 7", set_toast, get_toast, toast, 7, 0, 0},
    };

    auto& m = SafetySettingsManager::instance();
    Config::get_instance();
    m.init_subjects();
    for (const Row& row : rows) {
        INFO(row.name);
        row.set(m, row.value);
        CHECK(row.get(m) == row.stored);
        CHECK(row.shown(m) == row.expected_shown);
    }
    m.deinit_subjects();
}

// SystemSettingsManager Tests

// Log level subject

namespace {

// Put the logger in the shape a device runs in: persistent sinks at `level`,
// logger floor held at debug so the ring buffer keeps feeding the debug bundle.
void init_logging_at(spdlog::level::level_enum level) {
    helix::logging::LogConfig cfg;
    cfg.target = helix::logging::LogTarget::Console;
    cfg.enable_console = false;
    cfg.level = spdlog::level::info;
    helix::logging::init(cfg);
    helix::logging::set_runtime_level(level);
}

// The log-level case runs logging::init() in a forked child
// (helix::run_in_forked_child): init() replaces the process default logger,
// which the process-lifetime worker pools read without a lock whenever they
// log, and a child has no thread but the caller.

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "SystemSettingsManager log level: a saved value, else the sinks'",
                 "[system_settings][subprocess]") {
    // Index 0 is warn (what the sinks run at), 3 is trace (a saved choice outranks them).
    struct Row {
        const char* saved;
        const char* index;
    };
    for (const Row row : {Row{"", "0"}, {"trace", "3"}}) {
        CAPTURE(row.saved);
        const auto child = helix::run_in_forked_child([&row] {
            init_logging_at(spdlog::level::warn);

            Config::get_instance()->set<std::string>("/log_level", row.saved);

            SystemSettingsManager::instance().deinit_subjects();
            SystemSettingsManager::instance().init_subjects();

            return helix::ForkedValues{
                {"logger_level", std::to_string(spdlog::get_level())},
                {"effective", std::to_string(helix::logging::effective_log_level())},
                {"index", std::to_string(SystemSettingsManager::instance().get_log_level_index())}};
        });
        INFO(child.note);
        REQUIRE(child.ok);

        // The logger floor is debug (the ring buffer's), so anything reading
        // spdlog::get_level() sees "debug" on a device whose sinks are at warn.
        REQUIRE(child.value("logger_level") == std::to_string(spdlog::level::debug));
        REQUIRE(child.value("effective") == std::to_string(spdlog::level::warn));
        CHECK(child.value("index") == row.index);
    }
}

// subject_get_bool_or(): the guard that keeps a default-true setting from
// reporting false while its subject is still uninitialized
// (prestonbrown/helixscreen#1288).

TEST_CASE_METHOD(LVGLTestFixture,
                 "subject_get_bool_or reads an initialized int subject, else the fallback",
                 "[subject][settings][defaults]") {
    // The fallback wins: a default-true setting must not read false just because nobody
    // has called init_subjects() yet.
    const auto falls_back = [](lv_subject_t& s) {
        return subject_get_bool_or(s, true) && !subject_get_bool_or(s, false);
    };
    const auto reads = [](lv_subject_t& s, bool value) {
        return subject_get_bool_or(s, true) == value && subject_get_bool_or(s, false) == value;
    };

    lv_subject_t zeroed{}; // SUBJECT_API_OK: the zeroed storage the guard must reject
    REQUIRE(zeroed.type == LV_SUBJECT_TYPE_INVALID);
    CHECK(falls_back(zeroed));

    // lv_subject_get_int() returns 0 for any non-int subject.
    helix::Subject pointer;
    pointer.init_pointer(nullptr);
    REQUIRE(pointer.get()->type != LV_SUBJECT_TYPE_INT);
    CHECK(falls_back(*pointer.get()));

    helix::Subject subject; // its node is an INT placeholder from construction
    REQUIRE(subject.get()->type == LV_SUBJECT_TYPE_INT);
    CHECK(falls_back(*subject.get()));

    subject.init_int(0);
    CHECK(reads(*subject.get(), false));
    lv_subject_set_int(&subject, 42);
    CHECK(reads(*subject.get(), true));
    subject.reset();
    CHECK(falls_back(*subject.get()));
}
