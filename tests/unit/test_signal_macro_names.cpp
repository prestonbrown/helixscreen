// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_signal_macro_names.cpp
 * @brief The signal macro names and the forwarders that keep a visible name callable.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "helix_plugin_features.h"
#include "i_moonraker_api.h"
#include "macro_manager.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "plugin_status_refresh.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"
#include "signal_macro_names.h"
#include "sliced_signal_names.h"
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace sm = helix::signal_macros;
using nlohmann::json;
using sm::SignalCaller;
using sm::SignalNameDrift;

namespace {

/// Names of every [gcode_macro _HELIX_*] section in column 0 of the content.
std::vector<std::string> hidden_sections(const std::string& content) {
    std::vector<std::string> names;
    std::istringstream in(content);
    std::string line;
    const std::string open = "[gcode_macro _HELIX_";
    while (std::getline(in, line)) {
        if (line.rfind(open, 0) == 0 && line.back() == ']') {
            names.push_back(line.substr(13, line.size() - 14));
        }
    }
    return names;
}

json macro(const std::string& gcode, const std::string& description = "G-Code macro") {
    return {{"gcode", gcode}, {"description", description}};
}

json plus(json settings, const json& extra) {
    settings.update(extra);
    return settings;
}

/// The configfile.settings entry Klipper reports for one of our forwarders.
json forwarder(const std::string& visible) {
    return macro("RESPOND TYPE=command MSG=\"" + std::string(sm::kAliasAnnouncePrefix) + visible +
                     "\"\n" + sm::hidden_name(visible),
                 std::string(sm::kAliasDescriptionPrefix) + sm::hidden_name(visible));
}

/// Every hidden signal macro, as a printer on the current pack reports them.
json hidden_pack() {
    json s = json::object();
    for (auto visible : sm::kVisibleNames) {
        std::string key = "gcode_macro _" + std::string(visible);
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        s[key] = macro("SET_GCODE_VARIABLE MACRO=_HELIX_STATE VARIABLE=phase VALUE='\"X\"'");
    }
    s["gcode_macro helix_start_print"] = macro("_HELIX_PHASE_HOMING\nG28\n_HELIX_READY");
    return s;
}

/// The description line under `[gcode_macro <section>]` in the bundled pack.
std::string pack_description(const std::string& section) {
    std::istringstream in(helix::MacroManager::get_macro_content());
    std::string line;
    const std::string header = "[gcode_macro " + section + "]";
    const std::string prefix = "description: ";
    while (std::getline(in, line)) {
        if (line == header && std::getline(in, line) && line.rfind(prefix, 0) == 0) {
            return line.substr(prefix.size());
        }
    }
    return {};
}

/// The pack an earlier HelixScreen staged: every signal under its visible name,
/// with the descriptions the bundled pack gives the hidden ones.
json visible_pack() {
    json s = json::object();
    for (auto visible : sm::kVisibleNames) {
        std::string key = "gcode_macro " + std::string(visible);
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        s[key] = macro("SET_GCODE_VARIABLE MACRO=_HELIX_STATE VARIABLE=phase VALUE='\"X\"'",
                       pack_description(sm::hidden_name(visible)));
    }
    s["gcode_macro helix_start_print"] = macro("HELIX_PHASE_HOMING\nG28\nHELIX_READY");
    return s;
}

sm::SignalMacroScan scan_of(const json& settings) {
    return sm::scan(settings, helix::MacroManager::pack_section_names());
}

std::vector<std::string> all_names() {
    return {sm::kVisibleNames.begin(), sm::kVisibleNames.end()};
}

std::vector<std::string> all_but(std::string_view name) {
    std::vector<std::string> names;
    for (auto visible : sm::kVisibleNames) {
        if (visible != name) {
            names.emplace_back(visible);
        }
    }
    return names;
}

/// A forwarder for every signal name, as a printer staged with all eleven reports them.
json with_all_forwarders(json s) {
    for (auto visible : sm::kVisibleNames) {
        std::string key = "gcode_macro " + std::string(visible);
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        s[key] = forwarder(std::string(visible));
    }
    return s;
}

std::vector<std::string> caller_names(const sm::SignalMacroScan& scan) {
    std::vector<std::string> names;
    for (const auto& c : scan.callers) {
        names.push_back(c.name);
    }
    return names;
}

} // namespace

TEST_CASE("the name and description tables match the bundled pack", "[signal_macros]") {
    const std::string pack = helix::MacroManager::get_macro_content();
    REQUIRE_FALSE(pack.empty());

    std::vector<std::string> pack_signals;
    for (const auto& name : hidden_sections(pack)) {
        // State, the plan, the material macros' internals and the two signals that were never
        // spelled visibly have no forwarder.
        if (name != "_HELIX_STATE" && name != "_HELIX_MATERIAL" && name != "_HELIX_MATERIAL_PA" &&
            name != "_HELIX_MATERIAL_PA_LANE" && name != "_HELIX_PLAN" &&
            name != "_HELIX_PHASE_SOAKING" && name != "_HELIX_PHASE_HEATING_CHAMBER") {
            pack_signals.push_back(name);
        }
    }

    std::vector<std::string> listed;
    for (size_t i = 0; i < sm::kVisibleNames.size(); ++i) {
        const std::string hidden = sm::hidden_name(sm::kVisibleNames[i]);
        INFO(hidden);
        CHECK(pack_description(hidden) == sm::kPackDescriptions[i]);
        listed.push_back(hidden);
    }

    std::sort(pack_signals.begin(), pack_signals.end());
    std::sort(listed.begin(), listed.end());
    CHECK(pack_signals == listed);
}

TEST_CASE("alias_block forwards visible names in pack order, dropping the rest",
          "[signal_macros]") {
    CHECK(sm::alias_block({"HELIX_PHASE_QGL", "NOT_A_SIGNAL", "HELIX_ENDED"}) ==
          "[gcode_macro HELIX_ENDED]\n"
          "description: HelixScreen alias for _HELIX_ENDED\n"
          "gcode:\n"
          "    RESPOND TYPE=command MSG=\"HELIX:ALIAS:HELIX_ENDED\"\n"
          "    _HELIX_ENDED\n"
          "\n"
          "[gcode_macro HELIX_PHASE_QGL]\n"
          "description: HelixScreen alias for _HELIX_PHASE_QGL\n"
          "gcode:\n"
          "    RESPOND TYPE=command MSG=\"HELIX:ALIAS:HELIX_PHASE_QGL\"\n"
          "    _HELIX_PHASE_QGL\n");
    CHECK(sm::alias_block({"HELIX_START_PRINT"}).empty());
}

TEST_CASE("scan reads callers, forwarders and loaded names from the config", "[signal_macros]") {
    const auto print_start = [](const std::string& gcode) {
        return plus(hidden_pack(), {{"gcode_macro print_start", macro(gcode)}});
    };
    const auto caller = [](const char* name) {
        return SignalCaller{"gcode_macro print_start", "gcode", name};
    };
    json partial = hidden_pack();
    partial.erase("gcode_macro _helix_phase_purging");
    const json two_forwarders =
        plus(hidden_pack(), {{"gcode_macro helix_ready", forwarder("HELIX_READY")},
                             {"gcode_macro helix_phase_qgl", forwarder("HELIX_PHASE_QGL")}});
    const json described =
        plus(hidden_pack(),
             {{"gcode_macro helix_ready", forwarder("HELIX_READY")},
              {"gcode_macro helix_ended",
               macro("_HELIX_ENDED", std::string(sm::kAliasDescriptionPrefix) + "_HELIX_ENDED")}});

    struct Row {
        const char* name;
        json settings;
        std::vector<SignalCaller> callers;
        std::vector<std::string> aliases;
        std::vector<std::string> foreign;
        std::vector<std::string> announcing;
        bool visible_loaded;
        bool hidden_loaded;
    };
    const Row rows[] = {
        {"PRINT_START calls a visible name",
         print_start("G28\nHELIX_READY"),
         {caller("HELIX_READY")},
         {},
         {},
         {},
         false,
         true},
        {"any letter case",
         print_start("helix_ready"),
         {caller("HELIX_READY")},
         {},
         {},
         {},
         false,
         true},
        {"longer names",
         print_start("_HELIX_READY\nHELIX_READYX\nMY_HELIX_READY"),
         {},
         {},
         {},
         {},
         false,
         true},
        {"Jinja lookup",
         print_start("{% set m = printer[\"gcode_macro HELIX_READY\"] %}"),
         {caller("HELIX_READY")},
         {},
         {},
         {},
         false,
         true},
        {"gcode outside gcode_macro sections",
         plus(hidden_pack(),
              {{"gcode_button x", {{"pin", "PA1"}, {"press_gcode", "HELIX_PHASE_HOMING"}}},
               {"delayed_gcode later", {{"gcode", "HELIX_ENDED"}, {"initial_duration", 1.0}}},
               {"idle_timeout", {{"gcode", "HELIX_RESET\nM84"}, {"timeout", 600.0}}}}),
         {{"delayed_gcode later", "gcode", "HELIX_ENDED"},
          {"gcode_button x", "press_gcode", "HELIX_PHASE_HOMING"},
          {"idle_timeout", "gcode", "HELIX_RESET"}},
         {},
         {},
         {},
         false,
         true},
        {"the old visible pack's own sections", visible_pack(), {}, {}, {}, {}, true, false},
        {"some hidden names missing", partial, {}, {}, {}, {}, false, false},
        {"our forwarders, no [respond] to speak with",
         two_forwarders,
         {},
         {"HELIX_READY", "HELIX_PHASE_QGL"},
         {},
         {},
         true,
         true},
        {"forwarders with [respond]",
         plus(described, {{"respond", json::object()}}),
         {},
         {"HELIX_READY", "HELIX_ENDED"},
         {},
         {"HELIX_READY"},
         true,
         true},
        {"a user's own macro of a signal name",
         plus(print_start("HELIX_READY"),
              {{"gcode_macro helix_ready", macro("RESPOND MSG=\"mine\"", "My ready macro")}}),
         {caller("HELIX_READY")},
         {},
         {"HELIX_READY"},
         {},
         false,
         true},
        {"a user's macro that writes _HELIX_STATE",
         plus(hidden_pack(),
              {{"gcode_macro helix_ready",
                macro("SET_GCODE_VARIABLE MACRO=_HELIX_STATE VARIABLE=print_started VALUE=True\n"
                      "M117 ready",
                      "My own ready signal")}}),
         {},
         {},
         {"HELIX_READY"},
         {},
         false,
         true},
        {"non-string options",
         plus(hidden_pack(),
              {{"gcode_macro odd", {{"gcode", 5}, {"variable_x", json::array({"HELIX_READY"})}}},
               {"not_an_object", "HELIX_READY"}}),
         {},
         {},
         {},
         {},
         false,
         true},
        {"a string", json("oops"), {}, {}, {}, {}, false, false},
        {"an array", json::array({1, 2}), {}, {}, {}, {}, false, false},
        {"null", json(nullptr), {}, {}, {}, {}, false, false},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto result = scan_of(r.settings);
        CHECK(result.callers == r.callers);
        CHECK(result.aliases == r.aliases);
        CHECK(result.foreign == r.foreign);
        CHECK(result.announcing == r.announcing);
        CHECK(result.visible_loaded == r.visible_loaded);
        CHECK(result.hidden_loaded == r.hidden_loaded);
    }
}

// drift(): what is loaded against what an update would stage

TEST_CASE("drift and names_to_alias follow the loaded state", "[signal_macros]") {
    using D = SignalNameDrift;
    using Names = std::vector<std::string>;
    const auto calling = [](json s, const char* name) {
        return plus(std::move(s), {{"gcode_macro print_start", macro(name)}});
    };
    const json forwarded = with_all_forwarders(hidden_pack());
    json ended_gone = forwarded;
    ended_gone.erase("gcode_macro helix_ended");

    struct Row {
        const char* name;
        json settings;
        Names extra;
        Names retired;
        SignalNameDrift drift;
        Names names;
    };
    const Row rows[] = {
        {"old visible pack, called",
         calling(visible_pack(), "HELIX_READY"),
         {},
         {},
         D::MoveToHidden,
         all_names()},
        {"old visible pack, nothing calling", visible_pack(), {}, {}, D::MoveToHidden, all_names()},
        {"hidden, one name called",
         calling(hidden_pack(), "HELIX_PHASE_QGL"),
         {},
         {},
         D::AddAliases,
         all_names()},
        {"one forwarder, the other ten join it",
         plus(hidden_pack(), {{"gcode_macro helix_ready", forwarder("HELIX_READY")}}),
         {},
         {},
         D::AddAliases,
         all_names()},
        {"all forwarders, nothing calling", forwarded, {}, {}, D::None, all_names()},
        {"all forwarders and a caller",
         calling(forwarded, "HELIX_READY"),
         {},
         {},
         D::None,
         all_names()},
        {"never had the visible names", hidden_pack(), {}, {}, D::None, {}},
        {"a recorded name alone", hidden_pack(), {"HELIX_ENDED"}, {}, D::AddAliases, all_names()},
        {"a recorded unknown name", hidden_pack(), {"NOT_A_SIGNAL"}, {}, D::None, {}},
        // Their macro wins, and a forwarder of the same name would merge into it.
        {"the user's own HELIX_READY",
         plus(calling(hidden_pack(), "HELIX_READY"),
              {{"gcode_macro helix_ready", macro("RESPOND MSG=\"mine\"", "My ready macro")}}),
         {},
         {},
         D::AddAliases,
         all_but("HELIX_READY")},
        {"retired, nothing calls it",
         forwarded,
         {},
         {"HELIX_ENDED"},
         D::DropAliases,
         all_but("HELIX_ENDED")},
        {"retired, but called",
         calling(forwarded, "HELIX_ENDED"),
         {},
         {"HELIX_ENDED"},
         D::None,
         all_names()},
        {"retired and already dropped",
         ended_gone,
         {},
         {"HELIX_ENDED"},
         D::None,
         all_but("HELIX_ENDED")},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto scan = scan_of(r.settings);
        CHECK(sm::drift(scan, r.extra, r.retired) == r.drift);
        CHECK(sm::names_to_alias(scan, r.extra, r.retired) == r.names);
    }
}

// What MacroManager stages and reports from the scan

namespace {

helix::PrinterDiscovery printer_with(const json& settings, const json& objects) {
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.set_signal_macro_scan(scan_of(settings));
    return hw;
}

const json kOldPackObjects =
    json::array({"gcode_macro HELIX_READY", "gcode_macro _HELIX_STATE",
                 "gcode_macro HELIX_START_PRINT", "gcode_macro HELIX_UNLOAD_FILAMENT"});

const json kCurrentPackObjects =
    json::array({"gcode_macro _HELIX_READY", "gcode_macro _HELIX_STATE", "gcode_macro _HELIX_PLAN",
                 "gcode_macro HELIX_START_PRINT", "gcode_macro HELIX_UNLOAD_FILAMENT",
                 "gcode_macro HELIX_MATERIAL_OFFSET", "gcode_macro _HELIX_MATERIAL_PA",
                 "gcode_macro _HELIX_MATERIAL_PA_LANE"});

} // namespace

TEST_CASE("macro_content_for appends the forwarders the printer needs", "[signal_macros]") {
    const std::string base = helix::MacroManager::get_macro_content();
    struct Row {
        const char* name;
        json settings;
        json objects;
        std::vector<std::string> recorded;
        std::vector<std::string> forwarded;
    };
    // Nothing in the old pack's config calls a visible name, but a sliced file's
    // start G-code may, and the scan cannot see it.
    const Row rows[] = {
        {"old visible pack", visible_pack(), kOldPackObjects, {}, all_names()},
        {"a name the user defined",
         plus(visible_pack(), {{"gcode_macro helix_ready", macro("M117 mine", "Mine")}}),
         kOldPackObjects,
         {},
         all_but("HELIX_READY")},
        {"never had the visible names", hidden_pack(), kCurrentPackObjects, {}, {}},
        {"a sliced file's name was recorded",
         hidden_pack(),
         kCurrentPackObjects,
         {"HELIX_READY"},
         all_names()},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const std::string content =
            helix::MacroManager::macro_content_for(printer_with(r.settings, r.objects), r.recorded);
        if (r.forwarded.empty()) {
            CHECK(content == base);
            continue;
        }
        REQUIRE(content.rfind(base, 0) == 0);
        CHECK(content.substr(base.size()).find(sm::alias_block(r.forwarded)) != std::string::npos);
        for (const auto& name : all_names()) {
            if (std::find(r.forwarded.begin(), r.forwarded.end(), name) == r.forwarded.end()) {
                CAPTURE(name);
                CHECK(content.find("[gcode_macro " + name + "]") == std::string::npos);
            }
        }
    }
}

TEST_CASE("evaluate_status offers an update when a called name has no definition",
          "[signal_macros]") {
    using S = helix::MacroInstallStatus;
    const auto hidden = printer_with(hidden_pack(), kCurrentPackObjects);
    helix::PrinterDiscovery unscanned;
    unscanned.parse_objects(kCurrentPackObjects);

    CHECK(helix::MacroManager::evaluate_status(
              printer_with(plus(hidden_pack(), {{"gcode_macro print_start", macro("HELIX_READY")}}),
                           kCurrentPackObjects)) == S::OUTDATED);
    CHECK(helix::MacroManager::evaluate_status(hidden, {}) == S::INSTALLED);
    CHECK(helix::MacroManager::evaluate_status(hidden, {"HELIX_READY"}) == S::OUTDATED);
    CHECK(helix::MacroManager::evaluate_status(unscanned) == S::INSTALLED);
}

namespace {

/// Runs the real discovery sequence over the mock's handlers.
class ScanDiscoveryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    void discover_printer_real() {
        MoonrakerClient::discover_printer([]() {}, [](const std::string&) {});
    }
};

} // namespace

TEST_CASE("discovery records which signal names the config calls", "[signal_macros][discovery]") {
    LVGLTestFixture fixture;
    helix::testing::ShutdownFirst<ScanDiscoveryClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.set_config_settings_section("gcode_macro my_start", macro("G28\nHELIX_READY"));

    REQUIRE_FALSE(client.hardware().signal_macro_scan().has_value());
    client.discover_printer_real();
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const auto scan = client.hardware().signal_macro_scan();
    REQUIRE(scan.has_value());
    const SignalCaller expected{"gcode_macro my_start", "gcode", "HELIX_READY"};
    CHECK(std::find(scan->callers.begin(), scan->callers.end(), expected) != scan->callers.end());
}

// Names a sliced file calls

TEST_CASE("unknown_signal_command reads the signal name Klipper did not know", "[signal_macros]") {
    CHECK(sm::unknown_signal_command("// Unknown command:\"HELIX_READY\"") == "HELIX_READY");
    CHECK(sm::unknown_signal_command("!! Unknown command:\"helix_phase_qgl\"") ==
          "HELIX_PHASE_QGL");
    CHECK_FALSE(sm::unknown_signal_command("Unknown command:\"_HELIX_READY\""));
    CHECK_FALSE(sm::unknown_signal_command("Unknown command:\"FOO\""));
    CHECK_FALSE(sm::unknown_signal_command("Unknown command:\"HELIX_READY"));
    CHECK_FALSE(sm::unknown_signal_command("HELIX:READY"));
}

namespace {

/// Restores the active printer's recorded names when it goes out of scope.
struct RecordedNamesScope {
    helix::Config* cfg = helix::Config::get_instance();
    std::string key = cfg->df() + "helix_macros/sliced_signal_names";
    std::string quiet_key = cfg->df() + "helix_macros/alias_quiet_prints";
    json saved = cfg->get<json>(key, json());
    json saved_quiet = cfg->get<json>(quiet_key, json());
    RecordedNamesScope() {
        cfg->set<json>(key, json::array());
        cfg->set<json>(quiet_key, json::object());
    }
    ~RecordedNamesScope() {
        cfg->set<json>(key, saved);
        cfg->set<json>(quiet_key, saved_quiet);
    }
};

} // namespace

TEST_CASE("the watcher records what a print called when it ends, with one notice",
          "[signal_macros]") {
    LVGLTestFixture fixture;
    RecordedNamesScope recorded;
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    auto respond = [&](const std::string& line) {
        client.dispatch_method_callback("notify_gcode_response", {{"params", json::array({line})}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };

    std::vector<std::vector<std::string>> notices;
    helix::SlicedSignalWatcher watcher(
        &client, [&](const std::vector<std::string>& names) { notices.push_back(names); });

    // Typed in a console with no print running: neither recorded nor announced.
    respond("// Unknown command:\"HELIX_READY\"");
    watcher.on_print_active(true);
    watcher.on_print_active(false);
    CHECK(sm::recorded_signal_names().empty());
    CHECK(notices.empty());

    // One print calling two names over several frames: nothing until it ends,
    // then one record and one notice listing them in pack order.
    watcher.on_print_active(true);
    respond("// Unknown command:\"HELIX_READY\"");
    respond("// Unknown command:\"HELIX_PHASE_HOMING\"");
    respond("// Unknown command:\"HELIX_READY\"");
    respond("// Unknown command:\"FOO\"");
    CHECK(sm::recorded_signal_names().empty());
    CHECK(notices.empty());
    watcher.on_print_active(false);
    CHECK(sm::recorded_signal_names() ==
          std::vector<std::string>{"HELIX_READY", "HELIX_PHASE_HOMING"});
    REQUIRE(notices.size() == 1);
    CHECK(notices[0] == std::vector<std::string>{"HELIX_READY", "HELIX_PHASE_HOMING"});

    // The next print calling the same names is not announced again.
    watcher.on_print_active(true);
    respond("// Unknown command:\"HELIX_READY\"");
    watcher.on_print_active(false);
    CHECK(notices.size() == 1);
}

TEST_CASE("the sliced-file notice points at the update only when it is offered",
          "[signal_macros]") {
    const auto offered = sm::sliced_signal_notice({"HELIX_READY", "HELIX_ENDED"}, true);
    CHECK(offered.find("HELIX_READY, HELIX_ENDED") != std::string::npos);
    CHECK(offered.find("Update Helper Macros") != std::string::npos);
    CHECK(sm::sliced_signal_notice({"HELIX_READY"}, false).find("Update Helper Macros") ==
          std::string::npos);
}

// What the helper-macros row says about the names

namespace {

/// A hidden-pack printer whose PRINT_START still calls the visible names, as
/// a 1.0.x phase-tracking instrumentation leaves it.
json instrumented_print_start() {
    json s = hidden_pack();
    s["gcode_macro print_start"] = macro("G28\nHELIX_PHASE_HOMING\nM109 S200\nHELIX_READY");
    return s;
}

} // namespace

TEST_CASE("signal_names_line says what the macros row reports", "[signal_macros]") {
    using L = sm::SignalNamesLine;
    using P = helix::PluginFeatureState;
    using R = sm::SignalMigrationReport;
    const json instrumented = instrumented_print_start();
    struct Row {
        const char* name;
        json settings;
        bool installed;
        bool reported;
        helix::PluginFeatureState feature;
        const char* state; // the plugin's migration report
        sm::SignalMigrationReport report;
        sm::SignalNamesLine line;
    };
    const Row rows[] = {
        {"old visible pack", visible_pack(), true, true, P::Ready, "done", R::WillRename, L::None},
        {"hidden, nothing calls", hidden_pack(), false, false, P::Absent, "", R::Unknown,
         L::AllHidden},
        {"forwarders loaded", with_all_forwarders(hidden_pack()), true, true, P::Ready, "done",
         R::WillRename, L::AliasesKept},
        {"the user's own caller",
         plus(hidden_pack(), {{"gcode_macro my_start", macro("HELIX_READY")}}), false, false,
         P::Absent, "", R::Unknown, L::AliasesKept},
        {"the plugin renames", instrumented, true, true, P::Ready, "done", R::WillRename,
         L::PluginWillRename},
        {"waiting for the pack", instrumented, true, true, P::Ready, "waiting_for_pack",
         R::WillRename, L::PluginWillRename},
        {"old plugin", instrumented, true, false, P::Absent, "", R::Unknown,
         L::UpdatePluginToRename},
        {"no plugin", instrumented, false, false, P::Absent, "", R::Unknown, L::AliasesKept},
        // No marker block: the call is hand-written and stays.
        {"nothing found", instrumented, true, true, P::Ready, "nothing", R::NothingFound,
         L::AliasesKept},
        {"no report", instrumented, true, true, P::Ready, "", R::Unknown, L::AliasesKept},
        {"report disabled", instrumented, true, true, P::Ready, "disabled", R::WontRename,
         L::AliasesKept},
        {"firmware managed", instrumented, true, true, P::Ready, "firmware_managed", R::WontRename,
         L::AliasesKept},
        {"needs attention", instrumented, true, true, P::Ready, "needs_attention", R::WontRename,
         L::AliasesKept},
        {"failed", instrumented, true, true, P::Ready, "failed", R::WontRename, L::AliasesKept},
        {"switched off in moonraker.conf", instrumented, true, true, P::Disabled, "disabled",
         R::WontRename, L::AliasesKept},
        {"reported but unable to run", instrumented, true, true, P::Absent, "", R::Unknown,
         L::AliasesKept},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(sm::signal_migration_report(r.state) == r.report);
        sm::SignalMigrationPlugin plugin;
        plugin.installed = r.installed;
        plugin.reported = r.reported;
        plugin.feature = r.feature;
        plugin.report = r.report;
        CHECK(sm::signal_names_line(scan_of(r.settings), plugin) == r.line);
    }
}

TEST_CASE("the macros row's signal line follows the scan and the plugin", "[signal_macros]") {
    LVGLTestFixture fixture;
    helix::PrinterPluginStatusState status;
    status.init_subjects(false);
    auto line = [&status] {
        return static_cast<sm::SignalNamesLine>(
            lv_subject_get_int(status.get_helix_macros_signal_names_subject()));
    };

    CHECK(line() == sm::SignalNamesLine::None);
    helix::PluginFeatureEntry ready;
    ready.version = 1;
    ready.available = true;
    ready.enabled = true;
    status.set_signal_macro_scan(scan_of(instrumented_print_start()));
    CHECK(line() == sm::SignalNamesLine::AliasesKept);
    status.set_installed(true);
    CHECK(line() == sm::SignalNamesLine::UpdatePluginToRename);
    status.set_features({{"signal_macro_migration", ready}});
    status.set_signal_migration_report(sm::SignalMigrationReport::WillRename);
    CHECK(line() == sm::SignalNamesLine::PluginWillRename);

    // A fresh session reads neither the last scan nor the last report.
    status.deinit_subjects();
    status.init_subjects(false);
    status.set_installed(true);
    CHECK(line() == sm::SignalNamesLine::None);
    status.set_signal_macro_scan(scan_of(instrumented_print_start()));
    status.set_features({{"signal_macro_migration", ready}});
    CHECK(line() == sm::SignalNamesLine::AliasesKept);
    status.deinit_subjects();
}

// Narrowing the forwarders to the names something calls (#2006)

TEST_CASE("announced_alias reads a forwarder line and nothing else", "[signal_macros]") {
    CHECK(sm::announced_alias("// HELIX:ALIAS:HELIX_READY") == "HELIX_READY");
    CHECK(sm::announced_alias("HELIX:ALIAS:HELIX_PHASE_QGL") == "HELIX_PHASE_QGL");
    CHECK_FALSE(sm::announced_alias("// HELIX:READY"));
    CHECK_FALSE(sm::announced_alias("// HELIX:ALIAS:NOT_A_SIGNAL"));
    CHECK_FALSE(sm::announced_alias("// HELIX:ALIAS:HELIX_READYX"));
    CHECK_FALSE(sm::announced_alias("// HELIX:ALIAS:"));
}

namespace {

/// A watcher whose printer reports `loaded` forwarders at each print start.
struct AliasWatcherRig {
    LVGLTestFixture fixture;
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    std::vector<std::string> loaded{"HELIX_READY", "HELIX_ENDED"};
    bool fresh = true;
    bool completed = true;
    int retired_calls = 0;
    std::unique_ptr<helix::SlicedSignalWatcher> watcher;

    AliasWatcherRig() {
        restart_app();
    }
    /// A new watcher holds no counts: only what was saved in the settings carries over.
    void restart_app() {
        watcher.reset();
        watcher = std::make_unique<helix::SlicedSignalWatcher>(
            &client, [](const std::vector<std::string>&) {});
        watcher->set_print_probes({[this] { return loaded; }, [this] { return fresh; },
                                   [this] { return completed; }, [this] { ++retired_calls; }});
    }
    void say(const std::string& line) {
        client.dispatch_method_callback("notify_gcode_response", {{"params", json::array({line})}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void print(const std::vector<std::string>& lines = {}) {
        watcher->on_print_active(true);
        for (const auto& line : lines) {
            say(line);
        }
        watcher->on_print_active(false);
    }
};

const std::string kReadyHit = "// HELIX:ALIAS:HELIX_READY";

} // namespace

TEST_CASE("completed prints without a hit retire a forwarder", "[signal_macros]") {
    REQUIRE(sm::kAliasDropAfterPrints == 5);
    const std::vector<std::string> both{"HELIX_READY", "HELIX_ENDED"};
    const std::vector<std::string> ended{"HELIX_ENDED"};
    // One letter per print: q quiet, h HELIX_READY heard, c cancelled, H heard but
    // cancelled, j joined part-way, e no announcing forwarders loaded. R restarts the app.
    struct Row {
        const char* name;
        const char* prints;
        std::vector<std::string> retired;
    };
    const Row rows[] = {
        {"one short", "qqqq", {}},
        {"five quiet prints", "qqqqq", both},
        {"heard on the last counted print", "qqqqh", ended},
        {"a hit clears the count", "qqqqhqqqq", ended},
        {"cancelled prints prove nothing", "cccccc", {}},
        {"nor do prints joined part-way", "jjjjjj", {}},
        {"nor prints with nothing loaded", "eeeeee", {}},
        {"a hit in a cancelled print still clears", "qqqqHq", ended},
        {"the count survives a restart", "qqqRq", {}},
        {"and carries on after it", "qqqRqq", both},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        RecordedNamesScope recorded;
        AliasWatcherRig rig;
        for (const char* p = r.prints; *p != '\0'; ++p) {
            if (*p == 'R') {
                rig.restart_app();
                continue;
            }
            rig.completed = *p != 'c' && *p != 'H';
            rig.fresh = *p != 'j';
            rig.loaded = *p == 'e' ? std::vector<std::string>{}
                                   : std::vector<std::string>{"HELIX_READY", "HELIX_ENDED"};
            if (*p == 'h' || *p == 'H') {
                rig.print({kReadyHit});
            } else {
                rig.print();
            }
        }
        CHECK(sm::retired_signal_names() == r.retired);
        CHECK(rig.retired_calls == (r.retired.empty() ? 0 : 1));
    }
}

TEST_CASE("a dropped name a later file calls comes back", "[signal_macros]") {
    RecordedNamesScope recorded;
    AliasWatcherRig rig;
    for (int i = 0; i < sm::kAliasDropAfterPrints; ++i) {
        rig.print();
    }
    REQUIRE(sm::retired_signal_names().size() == 2);
    CHECK(helix::MacroManager::evaluate_status(
              printer_with(with_all_forwarders(hidden_pack()), kCurrentPackObjects)) ==
          helix::MacroInstallStatus::OUTDATED);

    rig.loaded.clear();
    rig.print({"// Unknown command:\"HELIX_READY\""});

    CHECK(sm::retired_signal_names() == std::vector<std::string>{"HELIX_ENDED"});
    CHECK(sm::recorded_signal_names() == std::vector<std::string>{"HELIX_READY"});
    CHECK(sm::names_to_alias(scan_of(hidden_pack()), sm::recorded_signal_names(),
                             sm::retired_signal_names()) == all_but("HELIX_ENDED"));
}

// PluginStatusRefresh: the plugin's signal migration report reaching the row

namespace {

void drain_all() {
    for (int i = 0; i < 8; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
}

/// The mock Moonraker with the HelixPrint plugin answering, published as the
/// app's, on a printer whose PRINT_START still carries the visible calls. The
/// plugin's report says it renamed those calls.
struct MigrationReportFx : LVGLTestFixture {
    helix::ScopedEnv plugin{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    std::unique_ptr<MoonrakerAPIMock> api;
    helix::IMoonrakerAPI* previous_api = nullptr;
    std::unique_ptr<helix::PluginStatusRefresh> refresh;

    MigrationReportFx() {
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPIMock>(client, get_printer_state());
        previous_api = get_moonraker_api();
        set_moonraker_api(api.get());
        get_printer_state().plugin_status_state().set_signal_macro_scan(
            scan_of(instrumented_print_start()));
        helix::MoonrakerClientMockTestAccess::set_method_handler(
            client, "server.helix.signal_migration",
            [](MoonrakerClientMock*, const json&, helix::SharedCallback<void(const json&)> success,
               helix::SharedCallback<void(const MoonrakerError&)>) -> bool {
                success(json{{"result", {{"state", "done"}}}});
                return true;
            });
        drain_all();
    }
    ~MigrationReportFx() override {
        refresh.reset();
        drain_all();
        set_moonraker_api(previous_api);
        auto& ps = get_printer_state();
        ps.plugin_status_state().set_signal_macro_scan(std::nullopt);
        ps.set_helix_plugin_features({});
        ps.set_helix_plugin_installed(false);
        ps.set_signal_migration_report(sm::SignalMigrationReport::Unknown);
        drain_all();
        client.stop_temperature_simulation();
        client.disconnect();
    }

    static sm::SignalNamesLine line() {
        return static_cast<sm::SignalNamesLine>(lv_subject_get_int(
            get_printer_state().plugin_status_state().get_helix_macros_signal_names_subject()));
    }
};

} // namespace

TEST_CASE_METHOD(MigrationReportFx,
                 "the plugin's signal migration report reaches the macros row on a probe",
                 "[signal_macros][plugin_status][2044]") {
    auto& ps = get_printer_state();
    auto& status = ps.plugin_status_state();
    ps.set_helix_plugin_installed(true);
    drain_all();
    refresh = std::make_unique<helix::PluginStatusRefresh>();
    refresh->refresh();
    drain_all();

    // The plugin's status arrived with the feature its report is served under.
    REQUIRE(status.plugin_feature_reported("signal_macro_migration", 1));
    // A report read earlier has gone stale since.
    ps.set_signal_migration_report(sm::SignalMigrationReport::NothingFound);
    drain_all();
    REQUIRE(line() == sm::SignalNamesLine::AliasesKept);

    SECTION("a probe") {
        // Discovery hands over the plugin's status, and the refresh follows.
        ps.set_helix_plugin_features(status.features());
        drain_all();
        CHECK(line() == sm::SignalNamesLine::PluginWillRename);
    }
    SECTION("a probe of a plugin without the feature asks it for no report") {
        // The installed plugin predates the feature, so it serves no report.
        helix::PluginFeatureMap older = status.features();
        older.erase("signal_macro_migration");
        ps.set_helix_plugin_features(older);
        drain_all();
        const int asked = client.call_count("server.helix.signal_migration");

        ps.set_helix_plugin_features(status.features());
        drain_all();

        CHECK(client.call_count("server.helix.signal_migration") == asked);
    }
}
