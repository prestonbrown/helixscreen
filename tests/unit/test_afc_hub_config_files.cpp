// SPDX-License-Identifier: GPL-3.0-or-later

// AFC hub settings read from and written to the file that holds the hub's [AFC_hub] section:
// AFC's installer copies templates/AFC_Turtle_1.cfg to AFC/AFC_<unit>.cfg, so a standard Box
// Turtle has no hub section in AFC.cfg at all.

#include "../lvgl_test_fixture.h"
#include "afc_config_manager.h"
#include "ams_backend_afc.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "notice.h"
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

/// config/AFC.cfg from AFC-Klipper-Add-On, cut to a few lines of each section and kept byte for
/// byte: no [AFC_hub], and no [AFC_poop] (the purge length is a macro variable there).
constexpr const char* kAfcCfg = R"([AFC]
long_moves_speed: 150           # mm/s. Default value is 150mm/s.
poop: True                      # Enable Poop.
wipe: True                      # Enable Wipe.
form_tip: False                 # Enable Tip Form.

[AFC_prep]
enable: True                    # Enable the AFC Prep routine.

[AFC_form_tip]
ramming_volume: 0
)";

/// AFC.cfg with an [AFC_poop] section, as an install that configures the purge there has.
const std::string kAfcCfgWithPoop = std::string(kAfcCfg) + "\n[AFC_poop]\npurge_length: 70\n";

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

/// config/AFC_Macro_Vars.cfg's shape: macro variables only, no hub.
constexpr const char* kMacroVarsCfg = R"([include macros/*.cfg]

[gcode_macro _AFC_GLOBAL_VARS]
variable_verbose: 1
gcode: # Leave empty
)";

/// A backend whose G-code is recorded instead of sent.
class RecordingAfc : public AmsBackendAfc {
  public:
    using AmsBackendAfc::AmsBackendAfc;
    std::vector<std::string> sent;
    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
};

/// Every notice published while it lives.
struct NoticeCapture {
    static inline std::vector<Notice> notices;
    NoticeSubscriber previous;
    NoticeCapture()
        : previous(set_notice_subscriber([](const Notice& n) { notices.push_back(n); })) {
        notices.clear();
    }
    ~NoticeCapture() {
        set_notice_subscriber(previous);
    }
};

constexpr const char* kHubIds[] = {"hub_cut_enabled", "hub_cut_dist", "hub_bowden_length",
                                   "assisted_retract"};

/// A backend that fetched its AFC config files from a mock printer's config root.
struct HubFilesFixture : LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<RecordingAfc> backend;
    std::map<std::string, std::string> files;

    HubFilesFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
    }

    std::vector<DeviceAction> fetch(std::vector<std::string> hubs) {
        api->set_config_files(files);
        backend = std::make_unique<RecordingAfc>(api.get(), nullptr);
        AfcTestAccess::hub_names(*backend) = std::move(hubs);
        AfcTestAccess::load_afc_configs(*backend);
        REQUIRE(
            advance_until([this] { return AfcTestAccess::configs_loaded(*backend).load(); }, 1000));
        return backend->get_device_actions();
    }

    /// Run @p id with @p value and let the save land; the backend's answer.
    AmsError set(const std::string& id, std::any value) {
        AmsError result = backend->execute_device_action(id, value);
        REQUIRE(result.success());
        process_lvgl(10);
        return result;
    }

    [[nodiscard]] std::string file(const std::string& path) const {
        return api->transfers_mock().get_uploaded_config(path).value_or("<none>");
    }

    [[nodiscard]] size_t downloads_of(const std::string& path) const {
        const auto& all = api->transfers_mock().config_downloads();
        return static_cast<size_t>(std::count(all.begin(), all.end(), path));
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

TEST_CASE_METHOD(HubFilesFixture, "A hub whose unit file is not there loses only its settings",
                 "[ams][afc][device_actions][config]") {
    // Turtle_2's file holds Turtle_2's hub; the hub the slider sets is Turtle_1's.
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_2.cfg", unit_cfg("Turtle_2", "800")}};
    const auto actions = fetch({"Turtle_1", "Turtle_2"});

    for (const char* id : kHubIds) {
        CHECK(find_action(actions, id) == nullptr);
    }
    CHECK(find_action(actions, "purge_enabled") != nullptr);
}

TEST_CASE_METHOD(HubFilesFixture,
                 "A unit file that fails to load is retried once, then its hub settings say so",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    api->set_config_files(files);
    api->transfers_mock().set_config_file_error("AFC/AFC_Turtle_1.cfg",
                                                MoonrakerError::timeout("download_file", 5000));
    backend = std::make_unique<RecordingAfc>(api.get(), nullptr);
    AfcTestAccess::hub_names(*backend) = {"Turtle_1"};
    AfcTestAccess::load_afc_configs(*backend);
    REQUIRE(advance_until([this] { return AfcTestAccess::configs_loaded(*backend).load(); }, 1000));
    const auto actions = backend->get_device_actions();

    CHECK(downloads_of("AFC/AFC_Turtle_1.cfg") == 2);
    const auto* cut = find_action(actions, "hub_cut_dist");
    REQUIRE(cut != nullptr);
    CHECK_FALSE(cut->enabled);
    CHECK(cut->disable_reason == "Could not read the AFC config");
    const auto* purge = find_action(actions, "purge_enabled");
    REQUIRE(purge != nullptr);
    CHECK(purge->enabled);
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

TEST_CASE_METHOD(HubFilesFixture, "Each AFC setting writes exactly its key to the file holding it",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfgWithPoop},
             {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg},
             {"AFC/AFC_Macro_Vars.cfg", kMacroVarsCfg}};
    struct Edit {
        const char* id;
        std::any value;
        const char* file;
        const char* line;
    };
    const Edit edit = GENERATE(
        Edit{"hub_cut_enabled", std::any(true), "AFC/AFC_Turtle_1.cfg", "cut: True"},
        Edit{"assisted_retract", std::any(true), "AFC/AFC_Turtle_1.cfg", "assisted_retract: True"},
        Edit{"purge_length", std::any(90.0f), "AFC/AFC.cfg", "purge_length: 90"});
    CAPTURE(edit.id);
    fetch({"Turtle_1"});
    NoticeCapture notices;
    const AmsError answer = set(edit.id, edit.value);

    CHECK(api->transfers_mock().config_uploads() == std::vector<std::string>{edit.file});
    const auto changed = changed_lines(files[edit.file], file(edit.file));
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].rfind(edit.line, 0) == 0);
    // AFC reads these at startup and has no command that applies them now: the control's
    // own confirmation carries the note, and nothing else is shown.
    CHECK(backend->sent.empty());
    CHECK(answer.suggestion == "Applies after the next Klipper restart");
    CHECK(NoticeCapture::notices.empty());
}

TEST_CASE_METHOD(HubFilesFixture, "A hub's bowden length is applied now and saved to its file",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    AfcTestAccess::hub_bowden_lengths(*backend)["Turtle_1"] = 1725.0f;
    NoticeCapture notices;
    const AmsError answer = set("hub_bowden_length", std::any(1500.5f));

    CHECK(backend->sent ==
          std::vector<std::string>{"SET_BOWDEN_LENGTH HUB=Turtle_1 LENGTH=1500.5"});
    const auto changed = changed_lines(kTurtle1Cfg, file("AFC/AFC_Turtle_1.cfg"));
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].rfind("afc_bowden_length: 1500.5", 0) == 0);
    CHECK(answer.suggestion.empty());
    CHECK(NoticeCapture::notices.empty());
}

TEST_CASE_METHOD(HubFilesFixture, "A hub's bowden length the file already holds still goes live",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    // A SET_BOWDEN_LENGTH since startup moved the running length off the file's 1725.
    AfcTestAccess::hub_bowden_lengths(*backend)["Turtle_1"] = 1500.0f;
    set("hub_bowden_length", std::any(1725.0f));

    CHECK(backend->sent == std::vector<std::string>{"SET_BOWDEN_LENGTH HUB=Turtle_1 LENGTH=1725"});
    CHECK(api->transfers_mock().config_uploads().empty());
}

TEST_CASE_METHOD(HubFilesFixture, "A hub's bowden length out of range is refused",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    AfcTestAccess::hub_bowden_lengths(*backend)["Turtle_1"] = 1725.0f;

    CHECK_FALSE(backend->execute_device_action("hub_bowden_length", std::any(50.0f)).success());
    process_lvgl(10);
    CHECK(backend->sent.empty());
    CHECK(api->transfers_mock().config_uploads().empty());
}

TEST_CASE_METHOD(HubFilesFixture, "A bare [AFC_hub] section is the hub AFC names AFC_hub",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg},
             {"AFC/AFC_Turtle_1.cfg", "[AFC_hub]\nafc_bowden_length: 900\n"}};
    fetch({"AFC_hub"});
    AfcTestAccess::hub_bowden_lengths(*backend)["AFC_hub"] = 900.0f;
    set("hub_bowden_length", std::any(950.0f));

    CHECK(backend->sent == std::vector<std::string>{"SET_BOWDEN_LENGTH HUB=AFC_hub LENGTH=950"});
}

TEST_CASE_METHOD(HubFilesFixture, "A hub set in AFC.cfg and its unit file uses the later file",
                 "[ams][afc][device_actions][config]") {
    // Klipper reads AFC.cfg, then AFC_Turtle_1.cfg, and a later value wins.
    const std::string afc =
        std::string(kAfcCfg) + "\n[AFC_hub Turtle_1]\ncut_dist: 30\nassisted_retract: True\n";
    std::string turtle = kTurtle1Cfg;
    const size_t retract = turtle.find("assisted_retract:");
    turtle.erase(retract, turtle.find('\n', retract) + 1 - retract);
    files = {{"AFC/AFC.cfg", afc}, {"AFC/AFC_Turtle_1.cfg", turtle}};
    const auto actions = fetch({"Turtle_1"});

    CHECK(float_value(find_action(actions, "hub_cut_dist")) == 50.0f);
    // A key only AFC.cfg sets is AFC.cfg's.
    const auto* retract_row = find_action(actions, "assisted_retract");
    REQUIRE(retract_row != nullptr);
    CHECK(*std::any_cast<bool>(&retract_row->current_value));

    set("hub_cut_dist", std::any(42.0f));
    set("assisted_retract", std::any(false));
    CHECK(changed_lines(turtle, file("AFC/AFC_Turtle_1.cfg")).size() == 1);
    CHECK(file("AFC/AFC_Turtle_1.cfg").find("cut_dist: 42") != std::string::npos);
    const auto afc_changed = changed_lines(afc, file("AFC/AFC.cfg"));
    REQUIRE(afc_changed.size() == 1);
    CHECK(afc_changed[0] == "assisted_retract: False");
}

TEST_CASE_METHOD(HubFilesFixture, "Purge length shows only where AFC.cfg has an [AFC_poop] section",
                 "[ams][afc][device_actions][config]") {
    SECTION("upstream AFC.cfg has none") {
        files = {{"AFC/AFC.cfg", kAfcCfg}};
        const auto actions = fetch({});
        CHECK(find_action(actions, "purge_length") == nullptr);
        CHECK(find_action(actions, "purge_enabled") != nullptr);
    }
    SECTION("an AFC.cfg with one") {
        files = {{"AFC/AFC.cfg", kAfcCfgWithPoop}};
        CHECK(float_value(find_action(fetch({}), "purge_length")) == 70.0f);
    }
}

TEST_CASE_METHOD(HubFilesFixture, "A failed AFC setting write says so and keeps the file's value",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    api->transfers_mock().set_config_upload_error("AFC/AFC_Turtle_1.cfg",
                                                  MoonrakerError::timeout("upload_file", 5000));
    NoticeCapture notices;
    set("hub_cut_dist", std::any(42.0f));

    REQUIRE(NoticeCapture::notices.size() == 1);
    CHECK(NoticeCapture::notices[0].severity == NoticeSeverity::ERROR);
    CHECK(NoticeCapture::notices[0].message.rfind("Failed to save configuration", 0) == 0);
    CHECK_FALSE(
        AfcTestAccess::unit_configs(*backend).at("AFC/AFC_Turtle_1.cfg")->has_unsaved_changes());
    CHECK(float_value(find_action(backend->get_device_actions(), "hub_cut_dist")) == 50.0f);
    CHECK(file("AFC/AFC_Turtle_1.cfg") == kTurtle1Cfg);
}

TEST_CASE_METHOD(HubFilesFixture, "An AFC setting set to the value its file holds writes nothing",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    NoticeCapture notices;
    set("hub_cut_dist", std::any(50.0f));
    set("hub_bowden_length", std::any(1725.0f));
    set("hub_cut_enabled", std::any(false));

    CHECK(api->transfers_mock().config_uploads().empty());
    CHECK(backend->sent.empty());
    CHECK(NoticeCapture::notices.empty());
}

TEST_CASE_METHOD(HubFilesFixture,
                 "An AFC setting write keeps what changed in the file since connect",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    // A web editor changes the unit file after the screen read it.
    std::string edited = kTurtle1Cfg;
    edited.replace(edited.find("move_dis: 75"), 12, "move_dis: 80");
    edited += "# tuned by hand\n";
    files["AFC/AFC_Turtle_1.cfg"] = edited;
    api->set_config_files(files);

    set("hub_cut_dist", std::any(42.0f));

    const auto changed = changed_lines(edited, file("AFC/AFC_Turtle_1.cfg"));
    REQUIRE(changed.size() == 1);
    CHECK(changed[0].rfind("cut_dist: 42", 0) == 0);
}

TEST_CASE_METHOD(HubFilesFixture,
                 "An AFC setting whose section or key left the file since connect is not written",
                 "[ams][afc][device_actions][config]") {
    // The hub as loaded has no assisted_retract line: setting it adds one.
    std::string turtle = kTurtle1Cfg;
    const size_t retract = turtle.find("assisted_retract:");
    turtle.erase(retract, turtle.find('\n', retract) + 1 - retract);
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", turtle}};
    fetch({"Turtle_1"});

    std::string now;
    const char* id = nullptr;
    std::any value;
    SECTION("the hub section moved out of the file") {
        now = "[AFC_BoxTurtle Turtle_1]\nhub: Turtle_1\n";
        id = "assisted_retract";
        value = std::any(true);
    }
    SECTION("the key the copy had was deleted") {
        now = turtle;
        const size_t dist = now.find("cut_dist:");
        now.erase(dist, now.find('\n', dist) + 1 - dist);
        id = "hub_cut_dist";
        value = std::any(42.0f);
    }
    files["AFC/AFC_Turtle_1.cfg"] = now;
    api->set_config_files(files);
    NoticeCapture notices;

    set(id, value);

    CHECK(file("AFC/AFC_Turtle_1.cfg") == now);
    REQUIRE(NoticeCapture::notices.size() == 1);
    CHECK(NoticeCapture::notices[0].severity == NoticeSeverity::ERROR);
}

TEST_CASE_METHOD(HubFilesFixture, "A hub cutter set in its unit file makes the tip method a cut",
                 "[ams][afc][device_actions][config][tip_method]") {
    std::string turtle = kTurtle1Cfg;
    turtle.replace(turtle.find("cut: False"), 10, "cut: True ");
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", turtle}};
    fetch({"Turtle_1"});

    CHECK(AfcTestAccess::system_info(*backend).tip_method == TipMethod::CUT);
}

TEST_CASE_METHOD(HubFilesFixture, "Two AFC setting writes to one file both land, in order",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    api->transfers_mock().mock_hold_config_uploads();
    set("hub_cut_dist", std::any(42.0f));
    set("assisted_retract", std::any(true)); // queued behind the first
    const auto& copy = AfcTestAccess::unit_configs(*backend).at("AFC/AFC_Turtle_1.cfg")->parser();

    api->transfers_mock().release_held_config_uploads();
    process_lvgl(10);
    // The first write landed; the copy still shows the queued one.
    CHECK(copy.get_bool("AFC_hub Turtle_1", "assisted_retract", false));
    REQUIRE(api->transfers_mock().held_config_uploads() == 1);
    api->transfers_mock().release_held_config_uploads();
    process_lvgl(10);

    const std::string now = file("AFC/AFC_Turtle_1.cfg");
    CHECK(changed_lines(kTurtle1Cfg, now).size() == 2);
    CHECK(now.find("cut_dist: 42") != std::string::npos);
    CHECK(now.find("assisted_retract: True") != std::string::npos);
    CHECK(copy.get_float("AFC_hub Turtle_1", "cut_dist", 0.0f) == 42.0f);
    CHECK(copy.get_bool("AFC_hub Turtle_1", "assisted_retract", false));
}

TEST_CASE_METHOD(HubFilesFixture,
                 "A hub key no file sets is added to the later file holding the hub",
                 "[ams][afc][device_actions][config]") {
    const std::string afc = std::string(kAfcCfg) + "\n[AFC_hub Turtle_1]\ncut_dist: 30\n";
    std::string turtle = kTurtle1Cfg;
    const size_t retract = turtle.find("assisted_retract:");
    turtle.erase(retract, turtle.find('\n', retract) + 1 - retract);
    files = {{"AFC/AFC.cfg", afc}, {"AFC/AFC_Turtle_1.cfg", turtle}};
    fetch({"Turtle_1"});
    set("assisted_retract", std::any(true));

    CHECK(api->transfers_mock().config_uploads() ==
          std::vector<std::string>{"AFC/AFC_Turtle_1.cfg"});
    CHECK(file("AFC/AFC_Turtle_1.cfg").find("assisted_retract: True") != std::string::npos);
}

TEST_CASE_METHOD(HubFilesFixture, "An AFC write whose answer queues another writes each once",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    AfcConfigManager* unit = AfcTestAccess::unit_configs(*backend).at("AFC/AFC_Turtle_1.cfg").get();
    const size_t before = downloads_of("AFC/AFC_Turtle_1.cfg");
    bool second = false;
    unit->write_key("AFC_hub Turtle_1", "cut_dist", "42", [&](bool, const std::string&) {
        unit->write_key("AFC_hub Turtle_1", "assisted_retract", "True",
                        [&](bool ok, const std::string&) { second = ok; });
    });
    process_lvgl(10);
    process_lvgl(10);

    CHECK(second);
    CHECK(downloads_of("AFC/AFC_Turtle_1.cfg") - before == 2);
    const std::string now = file("AFC/AFC_Turtle_1.cfg");
    CHECK(now.find("cut_dist: 42") != std::string::npos);
    CHECK(now.find("assisted_retract: True") != std::string::npos);
}

TEST_CASE_METHOD(HubFilesFixture, "A hub whose unit file failed to load is not read from AFC.cfg",
                 "[ams][afc][device_actions][config]") {
    // AFC_Turtle_1.cfg, which Klipper reads after AFC.cfg, may set the hub over it.
    const std::string afc = std::string(kAfcCfg) + "\n[AFC_hub Turtle_1]\ncut_dist: 30\n";
    files = {{"AFC/AFC.cfg", afc}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    api->transfers_mock().set_config_file_error("AFC/AFC_Turtle_1.cfg",
                                                MoonrakerError::timeout("download_file", 5000));
    const auto actions = fetch({"Turtle_1"});

    const auto* cut = find_action(actions, "hub_cut_dist");
    REQUIRE(cut != nullptr);
    CHECK_FALSE(cut->enabled);
    CHECK(cut->disable_reason == "Could not read the AFC config");
    CHECK_FALSE(backend->execute_device_action("hub_cut_dist", std::any(42.0f)).success());
    process_lvgl(10);
    CHECK(api->transfers_mock().config_uploads().empty());
}

TEST_CASE_METHOD(HubFilesFixture, "A hub's bowden length before the hub reports one",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});

    SECTION("is saved for the next restart, inside the slider's range") {
        const AmsError answer = set("hub_bowden_length", std::any(1500.5f));
        CHECK(backend->sent.empty());
        CHECK(file("AFC/AFC_Turtle_1.cfg").find("afc_bowden_length: 1500.5") != std::string::npos);
        CHECK(answer.suggestion == "Applies after the next Klipper restart");
    }
    SECTION("is refused outside it") {
        CHECK_FALSE(backend->execute_device_action("hub_bowden_length", std::any(50.0f)).success());
        CHECK_FALSE(
            backend->execute_device_action("hub_bowden_length", std::any(2500.0f)).success());
        process_lvgl(10);
        CHECK(api->transfers_mock().config_uploads().empty());
    }
}

TEST_CASE_METHOD(HubFilesFixture, "The bowden slider sends its length as the file writes it",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    AfcTestAccess::hub_bowden_lengths(*backend)["Turtle_1"] = 1725.0f;
    set("bowden_length", std::any(1500.5f));

    CHECK(backend->sent ==
          std::vector<std::string>{"SET_BOWDEN_LENGTH HUB=Turtle_1 LENGTH=1500.5"});
}

TEST_CASE_METHOD(HubFilesFixture,
                 "An AFC file reloaded mid-write keeps the queued edit in the copy",
                 "[ams][afc][device_actions][config]") {
    files = {{"AFC/AFC.cfg", kAfcCfg}, {"AFC/AFC_Turtle_1.cfg", kTurtle1Cfg}};
    fetch({"Turtle_1"});
    api->transfers_mock().mock_hold_config_uploads();
    set("hub_cut_dist", std::any(42.0f));
    AfcConfigManager* unit = AfcTestAccess::unit_configs(*backend).at("AFC/AFC_Turtle_1.cfg").get();
    unit->load_from_string(kTurtle1Cfg, "AFC/AFC_Turtle_1.cfg");

    CHECK(unit->parser().get_float("AFC_hub Turtle_1", "cut_dist", 0.0f) == 42.0f);
    CHECK(unit->has_unsaved_changes());
}
