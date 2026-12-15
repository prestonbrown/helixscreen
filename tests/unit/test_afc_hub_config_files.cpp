// SPDX-License-Identifier: GPL-3.0-or-later

// AFC config writes: each fetches the file again and changes only its key, and hub settings
// read from and write to the file that holds the hub's [AFC_hub] section. AFC's installer
// copies templates/AFC_Turtle_1.cfg to AFC/AFC_<unit>.cfg, so a standard Box Turtle has no
// hub section in AFC.cfg at all.

#include "ui_test_utils.h"

#include "../lvgl_test_fixture.h"
#include "afc_config_manager.h"
#include "ams_backend_afc.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "test_helpers/afc_test_access.h"

#include <algorithm>
#include <any>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

namespace {

/// AFC.cfg as the installer leaves it: no [AFC_hub] section.
constexpr const char* kAfcCfg = R"([AFC]
long_moves_speed: 150
poop: True
wipe: False

[AFC_poop]
purge_length: 70
)";

/// templates/AFC_Hardware-AFC.cfg's shape: only the extruder.
constexpr const char* kHardwareCfg = R"([AFC_extruder extruder]
pin_tool_start: buffer
tool_stn: 72
)";

/// templates/AFC_Turtle_1.cfg from AFC-Klipper-Add-On, cut to the unit and hub sections and
/// kept byte for byte, inline comments included.
constexpr const char* kTurtle1Cfg = R"([include mcu/AFC_Lite.cfg]

[mcu Turtle_1]
canbus_uuid: <replace with your can UUID>
#serial: <replace with your /dev/serial/by-id/...> and comment out canbus_uuid above

[AFC_BoxTurtle Turtle_1]
hub: Turtle_1
extruder: extruder
enable_assist: True        # Setting to True enables espooler assist while printing

[AFC_hub Turtle_1]
switch_pin: ^Turtle_1:HUB   # Pin for the hub switch
afc_bowden_length: 1725     # Length of the Bowden tube from the hub to the toolhead sensor in mm.
move_dis: 75                # Distance to move the filament within the hub in mm.
#hub_clear_move_dis: 65     # Distance after hub switch becomes fast to retract to insure hub is clear
cut: False                  # Hub cutter installed (e.g. Snappy)

#--=================================================================================--#
######### Hub Cut #####################################################################
#--=================================================================================--#
assisted_retract: False     # If True, retracts are assisted to prevent loose windows on the spool
cut_cmd: AFC #CMD to use
cut_dist: 50                # How much filament to cut off (in mm).
cut_clear: 120              # How far the filament should retract back from the hub (in mm).

[AFC_led AFC_Indicator]
pin: Turtle_1:RGB1
)";

/// A second unit as boxturtle.py adds one: the template with Turtle_1 replaced by its name.
std::string unit_cfg(const std::string& name, const std::string& bowden) {
    std::string out = kTurtle1Cfg;
    for (size_t at = out.find("Turtle_1"); at != std::string::npos;
         at = out.find("Turtle_1", at + name.size())) {
        out.replace(at, 8, name);
    }
    const size_t at = out.find("1725");
    out.replace(at, 4, bowden);
    return out;
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        out.push_back(line);
    }
    return out;
}

/// The lines of @p after that differ from @p before, which must have as many.
std::vector<std::string> changed_lines(const std::string& before, const std::string& after) {
    const auto a = lines_of(before);
    const auto b = lines_of(after);
    REQUIRE(a.size() == b.size());
    std::vector<std::string> out;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) {
            out.push_back(b[i]);
        }
    }
    return out;
}

const DeviceAction* find_action(const std::vector<DeviceAction>& actions, const std::string& id) {
    const auto it = std::find_if(actions.begin(), actions.end(),
                                 [&id](const DeviceAction& a) { return a.id == id; });
    return it != actions.end() ? &*it : nullptr;
}

float float_value(const DeviceAction* a) {
    REQUIRE(a != nullptr);
    const auto* v = std::any_cast<float>(&a->current_value);
    REQUIRE(v != nullptr);
    return *v;
}

constexpr const char* kHubIds[] = {"hub_cut_enabled", "hub_cut_dist", "hub_bowden_length",
                                   "assisted_retract"};

/// A backend that fetched its AFC config files from a mock printer's config root.
struct HubFilesFixture : LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<AmsBackendAfc> backend;
    std::map<std::string, std::string> files;

    HubFilesFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
    }

    std::vector<DeviceAction> fetch(std::vector<std::string> hubs) {
        api->set_config_files(files);
        backend = std::make_unique<AmsBackendAfc>(api.get(), nullptr);
        AfcTestAccess::hub_names(*backend) = std::move(hubs);
        AfcTestAccess::load_afc_configs(*backend);
        REQUIRE(
            advance_until([this] { return AfcTestAccess::configs_loaded(*backend).load(); }, 1000));
        return backend->get_device_actions();
    }

    /// Run @p id with @p value and let the write land.
    void set(const std::string& id, std::any value) {
        REQUIRE(backend->execute_device_action(id, value).success());
        process_lvgl(10);
    }

    [[nodiscard]] std::string file(const std::string& path) const {
        return api->get_uploaded_config(path).value_or("<none>");
    }
};

} // namespace

TEST_CASE_METHOD(HubFilesFixture, "AFC hub settings load from the unit file AFC's installer writes",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg},
             {"AFC/AFC_Hardware.cfg", kHardwareCfg},
             {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg},
             {"printer.cfg", "[include AFC/*.cfg]\n"}};
    const auto actions = fetch({"Turtle_1"});

    for (const char* id : kHubIds) {
        const auto* a = find_action(actions, id);
        REQUIRE(a != nullptr);
        CHECK(a->enabled);
    }
    CHECK(float_value(find_action(actions, "hub_bowden_length")) == 1725.0f);
    CHECK(float_value(find_action(actions, "hub_cut_dist")) == 50.0f);

    SECTION("an edit writes that one key to the unit file and nothing else") {
        set("hub_cut_dist", std::any(42.0f));

        const auto changed = changed_lines(kTurtle1Cfg, file("AFC/AFC_Turtle_1.cfg"));
        REQUIRE(changed.size() == 1);
        CHECK(changed[0].rfind("cut_dist: 42", 0) == 0);
        CHECK(file("AFC/AFC.cfg") == kAfcCfg);
        CHECK(file("AFC/AFC_Hardware.cfg") == kHardwareCfg);
    }
}

TEST_CASE_METHOD(HubFilesFixture, "AFC hub settings kept in AFC.cfg are read and written there",
                 "[ams][afc][device_actions][config]") {
    const std::string afc = std::string(kAfcCfg) +
                            "\n[AFC_hub Turtle_1]\nafc_bowden_length: 900\ncut: True\n"
                            "cut_dist: 30\nassisted_retract: False\n";
    files = {{"AFC/AFC.cfg", afc}, {"AFC/AFC_Hardware.cfg", kHardwareCfg}};
    const auto actions = fetch({"Turtle_1"});

    CHECK(float_value(find_action(actions, "hub_bowden_length")) == 900.0f);

    set("hub_bowden_length", std::any(950.0f));
    const auto changed = changed_lines(afc, file("AFC/AFC.cfg"));
    REQUIRE(changed.size() == 1);
    CHECK(changed[0] == "afc_bowden_length: 950");
}

TEST_CASE_METHOD(HubFilesFixture, "Two hubs in two unit files each read and write their own file",
                 "[ams][afc][device_actions][config]") {
    const std::string turtle1 = unit_cfg("Turtle_1", "1725");
    const std::string turtle2 = unit_cfg("Turtle_2", "800");
    files = {{"AFC/AFC.cfg", kAfcCfg},
             {"AFC/AFC_Turtle_1.cfg", turtle1},
             {"AFC/AFC_Turtle_2.cfg", turtle2}};

    SECTION("the slider's hub is Turtle_2") {
        const auto actions = fetch({"Turtle_2", "Turtle_1"});
        CHECK(float_value(find_action(actions, "hub_bowden_length")) == 800.0f);

        set("hub_cut_dist", std::any(20.0f));
        CHECK(changed_lines(turtle2, file("AFC/AFC_Turtle_2.cfg")).size() == 1);
        CHECK(file("AFC/AFC_Turtle_1.cfg") == turtle1);
    }
    SECTION("the slider's hub is Turtle_1") {
        const auto actions = fetch({"Turtle_1", "Turtle_2"});
        CHECK(float_value(find_action(actions, "hub_bowden_length")) == 1725.0f);

        set("hub_cut_dist", std::any(20.0f));
        CHECK(changed_lines(turtle1, file("AFC/AFC_Turtle_1.cfg")).size() == 1);
        CHECK(file("AFC/AFC_Turtle_2.cfg") == turtle2);
    }
}

TEST_CASE_METHOD(HubFilesFixture, "An AFC.cfg write keeps edits made to the file since connect",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});

    // Edited on the printer after the screen read it.
    std::string edited = kAfcCfg;
    const std::string from = "long_moves_speed: 150";
    edited.replace(edited.find(from), from.size(), "long_moves_speed: 220");
    files["AFC/AFC.cfg"] = edited;
    api->set_config_files(files);

    set("purge_length", std::any(95.0f));

    const auto changed = changed_lines(edited, file("AFC/AFC.cfg"));
    REQUIRE(changed.size() == 1);
    CHECK(changed[0] == "purge_length: 95");
    CHECK(file("AFC/AFC.cfg").find("long_moves_speed: 220") != std::string::npos);
}

TEST_CASE_METHOD(HubFilesFixture, "An AFC.cfg that lost the section is not written",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}};
    fetch({});

    const std::string without_poop = "[AFC]\nlong_moves_speed: 150\n";
    files["AFC/AFC.cfg"] = without_poop;
    api->set_config_files(files);

    set("purge_length", std::any(95.0f));

    CHECK(file("AFC/AFC.cfg") == without_poop);
    // The control goes back to what the file last held.
    const auto actions = backend->get_device_actions();
    CHECK(float_value(find_action(actions, "purge_length")) == 70.0f);
}

TEST_CASE_METHOD(HubFilesFixture, "A failed AFC config write says so",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    std::vector<std::string> errors;
    helix::ui::set_test_notification_error_hook(
        [&errors](const std::string& msg) { errors.push_back(msg); });

    SECTION("a hub setting") {
        api->transfers_mock().set_config_file_error("AFC/AFC_Turtle_1.cfg",
                                                    MoonrakerError::timeout("download_file", 5000));
        set("hub_cut_dist", std::any(42.0f));
        CHECK(file("AFC/AFC_Turtle_1.cfg") == kTurtle1Cfg);
    }
    SECTION("purge length") {
        api->transfers_mock().set_config_file_error("AFC/AFC.cfg",
                                                    MoonrakerError::timeout("download_file", 5000));
        set("purge_length", std::any(95.0f));
        CHECK(file("AFC/AFC.cfg") == kAfcCfg);
    }
    CHECK(errors.size() == 1);
    helix::ui::set_test_notification_error_hook(nullptr);
}

TEST_CASE_METHOD(HubFilesFixture,
                 "A hub key set in AFC.cfg and the unit file is read and written in the unit file",
                 "[ams][afc][device_actions][config]") {
    // Klipper reads AFC.cfg first and the unit file after it: the unit file's value wins.
    const std::string afc =
        std::string(kAfcCfg) + "\n[AFC_hub Turtle_1]\nafc_bowden_length: 900\nmove_speed: 10\n";
    files = {{"AFC/AFC.cfg", afc}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    const auto actions = fetch({"Turtle_1"});

    CHECK(float_value(find_action(actions, "hub_bowden_length")) == 1725.0f);
    set("hub_bowden_length", std::any(1800.0f));
    CHECK(changed_lines(kTurtle1Cfg, file("AFC/AFC_Turtle_1.cfg")).size() == 1);
    CHECK(file("AFC/AFC.cfg") == afc);
}

TEST_CASE_METHOD(HubFilesFixture,
                 "A hub key only AFC.cfg sets is written there, though the unit file holds the hub",
                 "[ams][afc][device_actions][config]") {
    std::string unit = kTurtle1Cfg;
    const std::string line =
        "cut_dist: 50                # How much filament to cut off (in mm).\n";
    REQUIRE(unit.find(line) != std::string::npos);
    unit.erase(unit.find(line), line.size());
    const std::string afc = std::string(kAfcCfg) + "\n[AFC_hub Turtle_1]\ncut_dist: 30\n";
    files = {{"AFC/AFC.cfg", afc}, {"AFC/AFC_Turtle_1.cfg", unit}};
    const auto actions = fetch({"Turtle_1"});

    CHECK(float_value(find_action(actions, "hub_cut_dist")) == 30.0f);
    set("hub_cut_dist", std::any(35.0f));
    const auto changed = changed_lines(afc, file("AFC/AFC.cfg"));
    REQUIRE(changed.size() == 1);
    CHECK(changed[0] == "cut_dist: 35");
    CHECK(file("AFC/AFC_Turtle_1.cfg") == unit);
}

TEST_CASE_METHOD(HubFilesFixture, "A write queued from a write's answer is fetched once",
                 "[ams][afc][afc_config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}};
    api->set_config_files(files);
    helix::AsyncLifetimeGuard guard;
    AfcConfigManager mgr(api.get(), guard.token());
    mgr.load_from_string(kAfcCfg, "AFC/AFC.cfg");

    mgr.write_key("AFC_poop", "purge_length", "80", [&mgr](bool ok, const std::string&) {
        REQUIRE(ok);
        mgr.write_key("AFC", "long_moves_speed", "200", nullptr);
    });
    process_lvgl(50);

    const auto& downloads = api->transfers_mock().config_downloads();
    CHECK(std::count(downloads.begin(), downloads.end(), "AFC/AFC.cfg") == 2);
    CHECK(file("AFC/AFC.cfg").find("purge_length: 80") != std::string::npos);
    CHECK(file("AFC/AFC.cfg").find("long_moves_speed: 200") != std::string::npos);
    CHECK_FALSE(mgr.has_unsaved_changes());
}

TEST_CASE_METHOD(HubFilesFixture, "An AFC config value set to what it already is is not written",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    const auto& downloads = api->transfers_mock().config_downloads();
    const size_t before = downloads.size();

    set("hub_cut_dist", std::any(50.0f));
    set("hub_cut_enabled", std::any(false));
    set("purge_length", std::any(70.0f));
    CHECK(downloads.size() == before);

    set("purge_length", std::any(71.0f));
    CHECK(downloads.size() == before + 1);
}

TEST_CASE_METHOD(HubFilesFixture,
                 "An AFC config key removed from the file since connect is not "
                 "added back",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}};
    fetch({});
    std::vector<std::string> errors;
    helix::ui::set_test_notification_error_hook(
        [&errors](const std::string& msg) { errors.push_back(msg); });

    const std::string without_key = "[AFC]\nlong_moves_speed: 150\n\n[AFC_poop]\nverbose: 1\n";
    files["AFC/AFC.cfg"] = without_key;
    api->set_config_files(files);

    set("purge_length", std::any(95.0f));

    CHECK(file("AFC/AFC.cfg") == without_key);
    CHECK(errors.size() == 1);
    const auto actions = backend->get_device_actions();
    CHECK(float_value(find_action(actions, "purge_length")) == 70.0f);
    helix::ui::set_test_notification_error_hook(nullptr);
}
