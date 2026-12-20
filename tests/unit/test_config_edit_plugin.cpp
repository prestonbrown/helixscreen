// SPDX-License-Identifier: GPL-3.0-or-later

// KlipperConfigEditor and the HelixPrint plugin's config_edit feature: the
// fixture tree moonraker-plugin's pytest also reads (both parsers attribute
// every section and option to the same file and line), the route over every
// plugin_feature state, the edit list the plugin path sends, and the editor
// taking the plugin path when the feature is ready and the file API otherwise.

#include "ui_panel_calibration_pid.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/pid_calibration_panel_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "helix_plugin_features.h"
#include "klipper_config_editor.h"
#include "klipper_config_includes.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "notice.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "spool_latch_gate.h"
#include "src/api/moonraker_gcode_guards.h"
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::system;
using json = nlohmann::json;

namespace {

std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    return root + "tests/fixtures/klipper_config_tree";
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// Every config file of the fixture tree, keyed by its path under the tree.
std::map<std::string, std::string> fixture_files() {
    std::map<std::string, std::string> files;
    const std::filesystem::path root = fixture_dir();
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path().extension() == ".cfg") {
            files[std::filesystem::relative(entry.path(), root).generic_string()] =
                read_file(entry.path());
        }
    }
    return files;
}

json fixture_expected() {
    return json::parse(read_file(fixture_dir() + "/expected.json"), nullptr, false);
}

PluginFeatureMap config_edit_map(int version, bool available, bool enabled) {
    PluginFeatureMap features;
    features[kConfigEditFeature] = PluginFeatureEntry{version, available, enabled, {}, ""};
    return features;
}

/// A server.helix.config result holding one section.
json read_result(const std::string& section, json options, bool regular = true) {
    json defined = json::array();
    defined.push_back({{"file", "printer.cfg"}, {"line", 1}, {"autosave", !regular}});
    return {{"sections", {{section, {{"options", options}, {"defined_in", defined}}}}}};
}

json option(const std::string& value, bool autosave = false) {
    return {{"value", value}, {"file", "printer.cfg"}, {"line", 2}, {"autosave", autosave}};
}

/// Answers the plugin's config endpoints from test-controlled replies and
/// records every call; everything else goes to the stock mock.
class ConfigPluginMockClient : public helix::testing::MockClientSubclass {
  public:
    // The mock's restart takes 3s of simulated time to reach READY;
    // at this speed the health monitor sees it in a few milliseconds.
    ConfigPluginMockClient() {
        set_simulation_speedup(1000.0);
    }

    json config_reply;
    json edit_reply = {{"dry_run", false}, {"files", json::array()}, {"backups", json::array()}};
    bool fail_read = false;
    /// Called when the edit is written: a plugin config_edit or a backup copy.
    std::function<void()> on_write;
    /// Called when a RESTART arrives.
    std::function<void()> on_restart;
    /// Answer every request, and run its callbacks, on a worker thread the way
    /// libhv does, so a main-thread-only read in a write callback is caught.
    bool callbacks_on_thread = false;
    /// configfile.settings a printer.objects.query for configfile answers
    /// with; null leaves the query to the stock mock.
    json settings_reply;
    /// When set, printer.info answers this Klippy state (with a state message).
    std::string klippy_state_reply;
    /// When set, server.helix.config_edit answers with a lost reply (a timeout).
    bool edit_reply_lost = false;
    /// The next this many printer.info requests get no answer from Moonraker (an error reply).
    std::atomic<int> info_errors{0};

    std::vector<std::pair<std::string, json>> calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }
    std::vector<json> params_of(const std::string& method) const {
        std::vector<json> out;
        for (const auto& [m, p] : calls()) {
            if (m == method)
                out.push_back(p);
        }
        return out;
    }

    RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb,
                 uint32_t timeout_ms = 0, bool silent = false,
                 std::optional<rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        static thread_local bool on_worker = false;
        if (callbacks_on_thread && !on_worker) {
            RequestId id = 0;
            std::thread worker([&]() {
                on_worker = true;
                id = send_jsonrpc(method, params, success_cb, error_cb, timeout_ms, silent, intent);
            });
            worker.join();
            return id;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            calls_.emplace_back(method, params);
        }
        if (method == "server.helix.config") {
            if (fail_read) {
                if (error_cb)
                    error_cb(MoonrakerError::unknown("Method not found", method));
            } else if (success_cb) {
                success_cb({{"result", config_reply}});
            }
            return 0;
        }
        if (on_restart && method == "printer.restart") {
            on_restart();
        }
        if (on_write && (method == "server.helix.config_edit" || method == "server.files.copy")) {
            on_write();
        }
        if (method == "server.helix.config_edit" && edit_reply_lost) {
            MoonrakerError lost;
            lost.type = MoonrakerErrorType::TIMEOUT;
            lost.message = "no reply";
            lost.method = method;
            if (error_cb)
                error_cb(lost);
            return 0;
        }
        if (method == "server.helix.config_edit") {
            if (success_cb)
                success_cb({{"result", edit_reply}});
            return 0;
        }
        if (method == "printer.info" && info_errors.load() > 0) {
            info_errors.fetch_sub(1);
            if (error_cb)
                error_cb(MoonrakerError::unknown("link lost", method));
            return 0;
        }
        if (method == "printer.info" && !klippy_state_reply.empty()) {
            if (success_cb)
                success_cb({{"result",
                             {{"state", klippy_state_reply}, {"state_message", "MCU shutdown"}}}});
            return 0;
        }
        if (method == "printer.objects.query" && !settings_reply.is_null() &&
            params.contains("objects") && params["objects"].contains("configfile")) {
            if (success_cb)
                success_cb(
                    {{"result", {{"status", {{"configfile", {{"settings", settings_reply}}}}}}}});
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

  private:
    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, json>> calls_;
};

} // namespace

// One fixture tree, two parsers

TEST_CASE("Config fixture tree: the app's include resolution matches the plugin's",
          "[plugin_config_edit][config][includes]") {
    const auto files = fixture_files();
    const json expected = fixture_expected();
    REQUIRE(expected.is_object());

    SECTION("the same files are active") {
        std::set<std::string> want;
        for (const auto& f : expected["files"])
            want.insert(f.get<std::string>());
        CHECK(resolve_active_files(files, "printer.cfg") == want);
    }

    SECTION("each section belongs to the file of its last definition in read order") {
        KlipperConfigEditor editor;
        auto sections = editor.resolve_includes(files, "printer.cfg");
        std::map<std::string, std::string> got;
        for (const auto& [name, loc] : sections)
            got[name] = loc.file_path;
        std::map<std::string, std::string> want;
        for (const auto& [name, file] : expected["sections"].items())
            want[name] = file.get<std::string>();
        CHECK(got == want);
    }

    SECTION("each regular option is on the line the plugin names") {
        int checked = 0;
        for (const auto& [section, options] : expected["options"].items()) {
            for (const auto& [name, where] : options.items()) {
                if (where["autosave"].get<bool>())
                    continue;
                const std::string file = where["file"].get<std::string>();
                INFO("[" << section << "] " << name << " in " << file);
                REQUIRE(files.count(file) == 1);
                auto key =
                    KlipperConfigEditor::parse_structure(files.at(file)).find_key(section, name);
                REQUIRE(key.has_value());
                CHECK(key->line_number + 1 == where["line"].get<int>());
                ++checked;
            }
        }
        CHECK(checked >= 15);
    }
}

// The route, over every plugin_feature state

TEST_CASE("config_edit_route over every plugin_feature state", "[plugin_config_edit][config]") {
    struct Row {
        const char* what;
        bool plugin_available;
        PluginFeatureMap features;
        ConfigEditRoute expected;
    };
    const Row rows[] = {
        {"no plugin", false, config_edit_map(2, true, true), ConfigEditRoute::FileApi},
        {"old plugin without a features map", true, {}, ConfigEditRoute::FileApi},
        {"switched off", true, config_edit_map(2, true, false), ConfigEditRoute::FileApi},
        {"unavailable", true, config_edit_map(2, false, false), ConfigEditRoute::FileApi},
        // Contract 1 is a plugin that reads `edits` with Moonraker's get_list,
        // which refuses the edit objects this app sends (#2144).
        {"contract 1 reads edits as strings", true, config_edit_map(1, true, true),
         ConfigEditRoute::FileApi},
        {"ready", true, config_edit_map(2, true, true), ConfigEditRoute::Plugin},
        {"ready at a newer contract", true, config_edit_map(3, true, true),
         ConfigEditRoute::Plugin},
    };
    for (const auto& row : rows) {
        INFO(row.what);
        CHECK(config_edit_route(
                  plugin_feature_state(row.plugin_available, row.features, kConfigEditFeature,
                                       kConfigEditFeatureMinVersion)) == row.expected);
    }
}

// The edit list the plugin path sends

TEST_CASE("plan_plugin_config_edits carries each option's current value",
          "[plugin_config_edit][config]") {
    using Kind = PluginConfigEditPlan::Kind;
    const json config =
        read_result("extruder", {{"control", option("pid")}, {"pid_kp", option("26.2")}});

    SECTION("SET_VALUE expects the value it replaces") {
        auto plan = plan_plugin_config_edits(
            "extruder", {{ConfigEdit::Type::SET_VALUE, "control", "mpc"}}, config);
        REQUIRE(plan.kind == Kind::Edits);
        CHECK(plan.edits == json::array({{{"section", "extruder"},
                                          {"option", "control"},
                                          {"action", "set"},
                                          {"value", "mpc"},
                                          {"expect", "pid"}}}));
    }

    SECTION("ADD_KEY of an absent key expects it absent") {
        auto plan = plan_plugin_config_edits(
            "extruder", {{ConfigEdit::Type::ADD_KEY, "heater_power", "40"}}, config);
        REQUIRE(plan.kind == Kind::Edits);
        CHECK(plan.edits[0]["action"] == "set");
        CHECK(plan.edits[0]["expect"].is_null());
    }

    SECTION("ADD_IF_ABSENT adds an absent key and leaves a present one") {
        auto plan =
            plan_plugin_config_edits("extruder",
                                     {{ConfigEdit::Type::ADD_IF_ABSENT, "control", "mpc"},
                                      {ConfigEdit::Type::ADD_IF_ABSENT, "cooling_fan", "fan"}},
                                     config);
        REQUIRE(plan.kind == Kind::Edits);
        REQUIRE(plan.edits.size() == 1);
        CHECK(plan.edits[0] == json{{"section", "extruder"},
                                    {"option", "cooling_fan"},
                                    {"action", "set"},
                                    {"value", "fan"},
                                    {"expect", nullptr}});
    }

    SECTION("REMOVE_KEY comments out a present key and skips an absent one") {
        auto plan = plan_plugin_config_edits("extruder",
                                             {{ConfigEdit::Type::REMOVE_KEY, "pid_kp", ""},
                                              {ConfigEdit::Type::REMOVE_KEY, "pid_ki", ""}},
                                             config);
        REQUIRE(plan.kind == Kind::Edits);
        REQUIRE(plan.edits.size() == 1);
        CHECK(plan.edits[0] == json{{"section", "extruder"},
                                    {"option", "pid_kp"},
                                    {"action", "remove"},
                                    {"expect", "26.2"}});
    }

    SECTION("the PID migration removes cooling_fan only where the section has one") {
        const auto to_pid = PIDCalibrationPanel::build_control_migration_edits(
            PIDCalibrationPanel::CalibMethod::PID, 50);
        auto touches_fan = [](const PluginConfigEditPlan& plan) {
            return std::any_of(plan.edits.begin(), plan.edits.end(),
                               [](const json& e) { return e["option"] == "cooling_fan"; });
        };

        auto absent = plan_plugin_config_edits("extruder", to_pid, config);
        REQUIRE(absent.kind == Kind::Edits);
        CHECK_FALSE(touches_fan(absent));

        const json mpc = read_result("extruder", {{"control", option("mpc")},
                                                  {"heater_power", option("50")},
                                                  {"cooling_fan", option("fan")}});
        auto present = plan_plugin_config_edits("extruder", to_pid, mpc);
        REQUIRE(present.kind == Kind::Edits);
        CHECK(std::count(present.edits.begin(), present.edits.end(),
                         json{{"section", "extruder"},
                              {"option", "cooling_fan"},
                              {"action", "remove"},
                              {"expect", "fan"}}) == 1);
    }

    SECTION("a key edited twice expects its own earlier edit") {
        auto plan = plan_plugin_config_edits("extruder",
                                             {{ConfigEdit::Type::SET_VALUE, "control", "mpc"},
                                              {ConfigEdit::Type::SET_VALUE, "control", "pid"}},
                                             config);
        REQUIRE(plan.kind == Kind::Edits);
        CHECK(plan.edits[1]["expect"] == "mpc");
    }

    SECTION("SET_VALUE of an absent key is an error") {
        auto plan = plan_plugin_config_edits(
            "extruder", {{ConfigEdit::Type::SET_VALUE, "heater_power", "40"}}, config);
        CHECK(plan.kind == Kind::Error);
    }

    SECTION("a missing section is an error unless every edit is ADD_KEY") {
        const json empty = json{{"sections", json::object()}};
        auto set = plan_plugin_config_edits(
            "extrudr", {{ConfigEdit::Type::SET_VALUE, "control", "mpc"}}, empty);
        CHECK(set.kind == Kind::Error);
        CHECK(set.error.find("not found") != std::string::npos);
        auto add = plan_plugin_config_edits(
            "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, empty);
        CHECK(add.kind == Kind::Edits);
    }

    SECTION("a section only the SAVE_CONFIG block has counts as missing") {
        const json autosave_only =
            read_result("input_shaper", {{"shaper_type_x", option("mzv", true)}}, false);
        auto set = plan_plugin_config_edits(
            "input_shaper", {{ConfigEdit::Type::SET_VALUE, "shaper_freq_y", "40"}}, autosave_only);
        CHECK(set.kind == Kind::Error);
    }

    SECTION("an option in the SAVE_CONFIG block goes to the file API") {
        const json autosave =
            read_result("input_shaper", {{"shaper_freq_x", option("48.2", true)}}, false);
        auto plan = plan_plugin_config_edits(
            "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, autosave);
        CHECK(plan.kind == Kind::FileApi);
    }

    SECTION("an empty list goes to the file API") {
        CHECK(plan_plugin_config_edits("extruder", {}, config).kind == Kind::FileApi);
    }
}

TEST_CASE("plugin_config_edit_backups reads the backups a config_edit names",
          "[plugin_config_edit][config]") {
    const json result = {{"backups",
                          {{{"file", "printer.cfg"}, {"backup", "printer.cfg.helixbak-1"}},
                           {{"file", ""}, {"backup", "x"}},
                           "junk"}}};
    auto backups = plugin_config_edit_backups(result);
    REQUIRE(backups.size() == 1);
    CHECK(backups[0] ==
          std::make_pair(std::string("printer.cfg.helixbak-1"), std::string("printer.cfg")));
    CHECK(plugin_config_edit_backups(json::object()).empty());
}

// The editor takes the plugin path when the feature is ready

namespace {

/// The outcome of one edit. The callbacks run on the restart monitor's thread, so a test
/// reads `succeeded` and `error` only once `done` is set, or once the executor is idle.
struct EditorRun {
    bool succeeded = false;
    std::string error;
    std::atomic<bool> done{false};

    void succeed() {
        succeeded = true;
        done = true;
    }
    void fail(const std::string& err) {
        error = err;
        done = true;
    }
};

/// Pumps the update queue until the edit has an outcome and its monitor has finished.
bool wait_for_outcome(LVGLTestFixture& fixture, const EditorRun& run) {
    return fixture.wait_until(
        [&run]() {
            helix::ui::UpdateQueue::instance().drain();
            return run.done && helix::http::HttpExecutor::fast().inflight() == 0;
        },
        15000);
}

void run_multi_edit(LVGLTestFixture& fixture, KlipperConfigEditor& editor, MoonrakerAPIMock& api,
                    const std::string& section, const std::vector<ConfigEdit>& edits,
                    EditorRun& run, int restart_timeout_ms = 300,
                    RestartKind restart = RestartKind::Klipper) {
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    editor.safe_multi_edit(
        api, section, edits, [&run]() { run.succeed(); },
        [&run](const std::string& err) { run.fail(err); }, restart_timeout_ms, {}, restart);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    // The health monitor holds `api` and `editor` by reference: never leave it running.
    REQUIRE(fixture.wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; },
                               15000));
    helix::ui::UpdateQueue::instance().drain();
    // The mock's restart arms a 1s timer; run it out inside this test.
    fixture.process_lvgl(1200);
    helix::ui::UpdateQueue::instance().drain();
}

const std::string kShaperRoot =
    "[printer]\nkinematics: corexy\n[input_shaper]\nshaper_freq_x: 40\n";

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "safe_multi_edit writes through the plugin when it is ready",
                 "[plugin_config_edit][config][editor]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"},
                    {ConfigEdit::Type::ADD_KEY, "shaper_type_x", "mzv"}},
                   run);

    CHECK(run.error.empty());
    CHECK(run.succeeded);
    auto reads = client.params_of("server.helix.config");
    REQUIRE(reads.size() == 1);
    CHECK(reads[0] == json{{"section", "input_shaper"}});
    auto writes = client.params_of("server.helix.config_edit");
    REQUIRE(writes.size() == 1);
    CHECK(writes[0]["dry_run"] == false);
    CHECK(writes[0]["edits"] == json::array({{{"section", "input_shaper"},
                                              {"option", "shaper_freq_x"},
                                              {"action", "set"},
                                              {"value", "41.6"},
                                              {"expect", "40"}},
                                             {{"section", "input_shaper"},
                                              {"option", "shaper_type_x"},
                                              {"action", "set"},
                                              {"value", "mzv"},
                                              {"expect", nullptr}}}));
    // The screen wrote nothing itself: no upload, no .helix_backup copy.
    CHECK(api.get_uploaded_config("printer.cfg") == kShaperRoot);
    CHECK(client.params_of("server.files.copy").empty());
}

namespace {

int g_expected_restarts = 0;
std::string g_expected_restart_text;
void count_expected_restart(const UiRequest& request) {
    ++g_expected_restarts;
    g_expected_restart_text = request.text;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "safe_multi_edit restarts Klipper with RESTART, or not at all",
                 "[plugin_config_edit][config][editor][restart_kind]") {
    const RestartKind kind = GENERATE(RestartKind::Klipper, RestartKind::None);
    const PluginFeatureState route =
        GENERATE(PluginFeatureState::Absent, PluginFeatureState::Ready);
    CAPTURE(static_cast<int>(kind), route);
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    // The copy the editor makes is not simulated, so the file it would leave is seeded.
    api.set_config_files(
        {{"printer.cfg", kShaperRoot}, {config_backup_path("printer.cfg"), kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});

    g_expected_restarts = 0;
    g_expected_restart_text.clear();
    auto* previous_handler =
        set_ui_request_handler(UiRequestKind::ExpectKlippyRestart, &count_expected_restart);

    KlipperConfigEditor editor;
    editor.set_feature_state_source([route]() { return route; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run, 300, kind);
    set_ui_request_handler(UiRequestKind::ExpectKlippyRestart, previous_handler);

    // The toast names the restart that is sent; with none sent there is none.
    CHECK(g_expected_restarts == (kind == RestartKind::None ? 0 : 1));
    if (kind == RestartKind::Klipper) {
        CHECK(g_expected_restart_text == "Klipper restarting...");
    } else {
        CHECK(g_expected_restart_text.empty());
    }

    CHECK(run.error.empty());
    REQUIRE(run.succeeded);
    CHECK(client.params_of("printer.firmware_restart").empty());
    CHECK(client.params_of("printer.restart").size() == (kind == RestartKind::Klipper ? 1u : 0u));
    if (kind == RestartKind::None) {
        // The edit still went out, and nothing undid it.
        if (route == PluginFeatureState::Ready) {
            CHECK(client.params_of("server.helix.config_edit").size() == 1u);
        } else {
            const auto written = api.get_uploaded_config("printer.cfg");
            REQUIRE(written.has_value());
            CHECK(written->find("shaper_freq_x: 41.6") != std::string::npos);
            // Its backup is gone: left behind, a later failed edit would restore it over
            // whatever was saved since.
            const auto deleted = api.files_mock().deleted_files();
            CHECK(std::find(deleted.begin(), deleted.end(),
                            "config/" + config_backup_path("printer.cfg")) != deleted.end());
        }
    }
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "a restart that fails is undone with RESTART, or FIRMWARE_RESTART after a shutdown",
    "[plugin_config_edit][config][editor][restart_kind]") {
    const bool shutdown = GENERATE(false, true);
    CAPTURE(shutdown);
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});
    // Without a shutdown the edit fails on a value the restart did not take.
    client.settings_reply = {{"input_shaper", {{"shaper_freq_x", 40}}}};
    if (shutdown)
        client.klippy_state_reply = "shutdown";

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    EditorRun run;
    editor.safe_multi_edit(
        api, "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}},
        [&run]() { run.succeed(); }, [&run](const std::string& err) { run.fail(err); }, 300,
        {{"input_shaper", "shaper_freq_x", "41.6"}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find("Your config was put back") != std::string::npos);
    CHECK(run.error.find("..") == std::string::npos);
    CHECK(client.params_of("printer.firmware_restart").size() == (shutdown ? 1u : 0u));
    CHECK(client.params_of("printer.restart").size() == (shutdown ? 1u : 2u));
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "a RESTART that never went out is not read as a restart because Moonraker was silent",
    "[plugin_config_edit][config][editor][restart_watch]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    // The link dropped around the send: the RESTART failed and Moonraker went quiet. Klipper
    // is READY again afterwards, still on the old value.
    client.fail_next("printer.restart");
    client.info_errors = 2;
    client.settings_reply = {{"input_shaper", {{"shaper_freq_x", 40}}}};

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    EditorRun run;
    editor.safe_multi_edit(
        api, "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}},
        [&run]() { run.succeed(); }, [&run](const std::string& err) { run.fail(err); }, 300,
        {{"input_shaper", "shaper_freq_x", "41.6"}});
    REQUIRE(wait_for_outcome(*this, run));

    CHECK_FALSE(run.succeeded);
    CHECK(run.error == kSavedWithoutRestartError);
    CHECK(client.params_of("printer.restart").size() == 1);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "an undo RESTART whose reply is lost is watched, and one that never took is said so",
    "[plugin_config_edit][config][editor][restart_watch]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    // Klipper restarts but keeps the old value, so the edit is undone; the undo's RESTART fails.
    client.settings_reply = {{"input_shaper", {{"shaper_freq_x", 40}}}};
    std::atomic<int> restarts{0};
    ConfigPluginMockClient* raw = &client;
    client.on_restart = [&restarts, raw]() {
        if (++restarts == 2)
            raw->fail_next("printer.restart");
    };

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    EditorRun run;
    editor.safe_multi_edit(
        api, "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}},
        [&run]() { run.succeed(); }, [&run](const std::string& err) { run.fail(err); }, 300,
        {{"input_shaper", "shaper_freq_x", "41.6"}});
    REQUIRE(wait_for_outcome(*this, run));

    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find("did not go through") != std::string::npos);
    CHECK(run.error.find("restart failed") == std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "safe_multi_edit keeps the file API when the plugin is not ready",
                 "[plugin_config_edit][config][editor]") {
    const PluginFeatureState state_under_test =
        GENERATE(PluginFeatureState::Absent, PluginFeatureState::Disabled);
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);

    KlipperConfigEditor editor;
    editor.set_feature_state_source([state_under_test]() { return state_under_test; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run);

    CHECK(run.succeeded);
    CHECK(client.params_of("server.helix.config").empty());
    CHECK(client.params_of("server.helix.config_edit").empty());
    auto written = api.get_uploaded_config("printer.cfg");
    REQUIRE(written.has_value());
    CHECK(written->find("shaper_freq_x: 41.6") != std::string::npos);
}

// A job that holds the machine refuses every write and restart

namespace {

constexpr const char* kJobRefusal = "Can't restart Klipper while a print is running.";

bool restart_sent(const ConfigPluginMockClient& client) {
    return !client.params_of("printer.restart").empty();
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "safe_multi_edit and safe_edit_value refuse while a job holds the machine",
                 "[plugin_config_edit][config][editor][job_guard]") {
    const PluginFeatureState route =
        GENERATE(PluginFeatureState::Absent, PluginFeatureState::Ready);
    const bool multi = GENERATE(true, false);
    CAPTURE(route, multi);
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});

    KlipperConfigEditor editor;
    editor.set_feature_state_source([route]() { return route; });
    editor.set_restart_refusal_source([]() -> const char* { return kJobRefusal; });
    EditorRun run;
    std::vector<ConfigEdit> edits = {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}};
    if (multi) {
        run_multi_edit(*this, editor, api, "input_shaper", edits, run);
    } else {
        editor.safe_edit_value(
            api, "input_shaper", "shaper_freq_x", "41.6", [&run]() { run.succeed(); },
            [&run](const std::string& err) { run.fail(err); });
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    CHECK_FALSE(run.succeeded);
    CHECK(run.error == kJobRefusal);
    // Refused before anything is read or backed up, not just before the write.
    CHECK(client.params_of("server.helix.config").empty());
    CHECK(client.params_of("server.files.copy").empty());
    CHECK(client.params_of("server.helix.config_edit").empty());
    CHECK(api.get_uploaded_config("printer.cfg") == kShaperRoot);
    CHECK_FALSE(restart_sent(client));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a save that sends no restart is refused for the print, not for a restart",
                 "[plugin_config_edit][config][editor][job_guard]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
    const std::vector<ConfigEdit> edits = {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}};

    SECTION("a running print refuses in words about the change") {
        editor.set_restart_refusal_source(
            []() -> const char* { return helix::restart_while_printing_message(); });
        EditorRun run;
        run_multi_edit(*this, editor, api, "input_shaper", edits, run, 300, RestartKind::None);
        CHECK_FALSE(run.succeeded);
        CHECK(run.error == "Can't change this while a print is running.");
        CHECK(api.get_uploaded_config("printer.cfg") == kShaperRoot);
    }
    SECTION("a spool latch guards restarts only, so a save without one goes through") {
        editor.set_restart_refusal_source(
            []() -> const char* { return helix::spool_latch_restart_message(); });
        EditorRun run;
        run_multi_edit(*this, editor, api, "input_shaper", edits, run, 300, RestartKind::None);
        CHECK(run.succeeded);
        CHECK(api.get_uploaded_config("printer.cfg").value_or("").find("shaper_freq_x: 41.6") !=
              std::string::npos);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "the default job source reads the print lifecycle: printing, paused and "
                 "preparing refuse, standby edits",
                 "[plugin_config_edit][config][editor][job_guard]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    ps.set_klippy_state_sync(KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    enum class Held { Standby, Printing, Paused, Preparing };
    const Held held = GENERATE(Held::Standby, Held::Printing, Held::Paused, Held::Preparing);
    CAPTURE(static_cast<int>(held));
    switch (held) {
    case Held::Standby:
        break;
    case Held::Printing:
        helix::test::set_wire_state(ps, PrintJobState::PRINTING);
        break;
    case Held::Paused:
        helix::test::set_wire_state(ps, PrintJobState::PAUSED);
        break;
    case Held::Preparing:
        ps.print_state().begin_preparing(PrintJobRef{"chosen.gcode", "", ""});
        break;
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run);

    if (held == Held::Standby) {
        CHECK(run.succeeded);
        CHECK(run.error.empty());
        CHECK(restart_sent(client));
    } else {
        CHECK_FALSE(run.succeeded);
        CHECK(run.error == kJobRefusal);
        CHECK(client.params_of("server.files.copy").empty());
        CHECK(api.get_uploaded_config("printer.cfg") == kShaperRoot);
        CHECK_FALSE(restart_sent(client));
    }
    PrinterStateTestAccess::reset(ps);
}

namespace {} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a print that starts after the write refuses the restart, puts the edit back and "
                 "never announces a restart",
                 "[plugin_config_edit][config][editor][job_guard]") {
    const PluginFeatureState route =
        GENERATE(PluginFeatureState::Absent, PluginFeatureState::Ready);
    CAPTURE(route);
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    ps.set_klippy_state_sync(KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    g_expected_restarts = 0;
    auto* previous_handler =
        set_ui_request_handler(UiRequestKind::ExpectKlippyRestart, &count_expected_restart);

    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    const std::string backup = config_backup_path("printer.cfg");
    // The editor's own backup of printer.cfg is in the config root, where the restore copies it
    // back from.
    api.set_config_files({{"printer.cfg", kShaperRoot}, {backup, kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});
    // The printer takes a job while the edit is being written: the editor's entry
    // check saw an idle printer, its default source is the real one.
    bool started = false;
    client.on_write = [&started, &ps]() {
        if (!started) {
            started = true;
            helix::test::set_wire_state(ps, PrintJobState::PRINTING);
        }
    };

    KlipperConfigEditor editor;
    editor.set_feature_state_source([route]() { return route; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run);

    CHECK(started);
    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find(kJobRefusal) != std::string::npos);
    CHECK_FALSE(restart_sent(client));
    CHECK(g_expected_restarts == 0);
    if (route == PluginFeatureState::Absent) {
        // The backup is copied back over the file the edit had replaced.
        bool restored = false;
        for (const json& copy : client.params_of("server.files.copy")) {
            restored = restored || (copy.value("source", "") == "config/" + backup &&
                                    copy.value("dest", "") == "config/printer.cfg");
        }
        CHECK(restored);
    }
    set_ui_request_handler(UiRequestKind::ExpectKlippyRestart, previous_handler);
    PrinterStateTestAccess::reset(ps);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a print that starts while the files are copied back gets no undo restart",
                 "[plugin_config_edit][config][editor][job_guard]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    ps.set_klippy_state_sync(KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    // The restart takes, but not the value, so the edit is undone.
    client.settings_reply = {{"input_shaper", {{"shaper_freq_x", 40}}}};
    // The first copy is the backup; the second puts the file back, and a job starts there.
    int copies = 0;
    client.on_write = [&copies, &ps]() {
        if (++copies == 2) {
            helix::ui::queue_update("test::print_starts", [&ps]() {
                helix::test::set_wire_state(ps, PrintJobState::PRINTING);
            });
        }
    };

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    EditorRun run;
    editor.safe_multi_edit(
        api, "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}},
        [&run]() { run.succeed(); }, [&run](const std::string& err) { run.fail(err); }, 300,
        {{"input_shaper", "shaper_freq_x", "41.6"}});
    REQUIRE(wait_for_outcome(*this, run));

    CHECK(copies == 2);
    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find("not restarted") != std::string::npos);
    // Only the restart that tried the edit went out.
    CHECK(client.params_of("printer.restart").size() == 1);
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
    PrinterStateTestAccess::reset(ps);
}

TEST_CASE_METHOD(LVGLTestFixture, "an editor destroyed while its config loads never calls back",
                 "[plugin_config_edit][config][editor][lifetime]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    bool called = false;
    {
        KlipperConfigEditor editor;
        editor.load_config_files(
            api, [&called](std::map<std::string, SectionLocation>) { called = true; },
            [&called](const std::string&) { called = true; });
    }
    wait_until([]() { return false; }, 300);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(called);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "an editor destroyed while its upload is in flight sends nothing after",
                 "[plugin_config_edit][config][editor][lifetime]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    api.transfers_mock().mock_hold_config_uploads();
    {
        KlipperConfigEditor editor;
        editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
        editor.safe_multi_edit(
            api, "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, []() {},
            [](const std::string&) {}, 300);
        REQUIRE(wait_until(
            [&]() {
                helix::ui::UpdateQueue::instance().drain();
                return api.transfers_mock().held_config_uploads() == 1;
            },
            5000));
    }
    api.transfers_mock().release_held_config_uploads();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(client.params_of("printer.restart").empty());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "an idle Save with the real default source writes, announces and restarts",
                 "[plugin_config_edit][config][editor][job_guard]") {
    const PluginFeatureState route =
        GENERATE(PluginFeatureState::Absent, PluginFeatureState::Ready);
    CAPTURE(route);
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    ps.set_klippy_state_sync(KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    g_expected_restarts = 0;
    auto* previous_handler =
        set_ui_request_handler(UiRequestKind::ExpectKlippyRestart, &count_expected_restart);

    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});

    client.callbacks_on_thread = true;

    KlipperConfigEditor editor;
    editor.set_feature_state_source([route]() { return route; });
    EditorRun run;
    // The save's callbacks run on a worker thread here, so a loaded host can take
    // longer than the threadless cases' 300 ms to see the restart through.
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run, 5000);

    INFO("error: " << run.error);
    CHECK(run.error.empty());
    CHECK(run.succeeded);
    CHECK(restart_sent(client));
    CHECK(g_expected_restarts == 1);
    set_ui_request_handler(UiRequestKind::ExpectKlippyRestart, previous_handler);
    PrinterStateTestAccess::reset(ps);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "plugin path falls back to the file API for a SAVE_CONFIG option or a failed read",
                 "[plugin_config_edit][config][editor]") {
    const bool fail_read = GENERATE(false, true);
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.fail_read = fail_read;
    client.config_reply =
        read_result("input_shaper", {{"shaper_freq_x", option("48.2", true)}}, false);

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run);

    CHECK(run.succeeded);
    CHECK(client.params_of("server.helix.config").size() == 1);
    CHECK(client.params_of("server.helix.config_edit").empty());
    auto written = api.get_uploaded_config("printer.cfg");
    REQUIRE(written.has_value());
    CHECK(written->find("shaper_freq_x: 41.6") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "plugin path restores the plugin's backups when Klipper comes back in error",
                 "[plugin_config_edit][config][editor]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kShaperRoot}});
    // Moonraker stays connected; Klippy refuses the new config (#2157).
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.set_restart_outcome(MoonrakerClientMock::KlippyState::ERROR);
    client.set_klippy_error_message("Option 'heater_power' is not valid in section 'extruder'");
    client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});
    client.edit_reply = {
        {"dry_run", false},
        {"files", {"printer.cfg"}},
        {"backups", {{{"file", "printer.cfg"}, {"backup", "printer.cfg.helixbak-20261022-1"}}}}};

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::SET_VALUE, "shaper_freq_x", "41.6"}}, run);

    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find("Your config was put back") != std::string::npos);
    CHECK(run.error.find("heater_power' is not valid") != std::string::npos);
    auto copies = client.params_of("server.files.copy");
    REQUIRE(copies.size() == 1);
    CHECK(copies[0]["source"] == "config/printer.cfg.helixbak-20261022-1");
    CHECK(copies[0]["dest"] == "config/printer.cfg");
}

// A restart counts only when Klippy is READY on the new config (#2157)

namespace {

const std::string kExtruderRoot = "[include machine.cfg]\n[printer]\nkinematics: corexy\n";

json extruder_read() {
    return read_result("extruder", {{"control", option("pid")}});
}

json plugin_backups() {
    return {{"dry_run", false},
            {"files", {"machine.cfg"}},
            {"backups", {{{"file", "machine.cfg"}, {"backup", "machine.cfg.helixbak-1"}}}}};
}

json extruder_settings(const std::string& control) {
    return {{"extruder", {{"control", control}, {"heater_power", 50.0}}}};
}

} // namespace

TEST_CASE("judge_restart_poll counts a READY or ERROR only once the restart shows",
          "[plugin_config_edit][config][restart_watch]") {
    SECTION("a READY lingering from before the restart is not the new Klippy") {
        RestartWatch watch = restart_watch_for(30000);
        CHECK(judge_restart_poll(watch, KlippyState::READY, 500) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, std::nullopt, 1000) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::STARTUP, 1500) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::READY, 4000) == RestartVerdict::Ready);
    }
    SECTION("an ERROR after the restart fails at once") {
        RestartWatch watch = restart_watch_for(30000);
        CHECK(judge_restart_poll(watch, KlippyState::STARTUP, 500) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::ERROR, 1000) == RestartVerdict::Failed);
    }
    SECTION("an ERROR from before the restart is waited past") {
        RestartWatch watch = restart_watch_for(30000);
        CHECK(judge_restart_poll(watch, KlippyState::ERROR, 500) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::ERROR, 2000) == RestartVerdict::Failed);
    }
    SECTION("a restart too fast to see still counts once it settles") {
        RestartWatch watch = restart_watch_for(30000);
        CHECK(judge_restart_poll(watch, KlippyState::READY, 1999) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::READY, 2000) == RestartVerdict::Ready);
    }
    SECTION("a plain RESTART that is ready within a second is never read as no restart") {
        RestartWatch watch = restart_watch_for(kSafeEditRestartTimeoutMs);
        CHECK(watch.settle_ms == 2000);
        CHECK(judge_restart_poll(watch, KlippyState::READY, 800) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::READY, 2000) == RestartVerdict::Ready);
    }
    SECTION("a Klippy still starting gets the allowance, then fails") {
        RestartWatch watch = restart_watch_for(10000);
        CHECK(judge_restart_poll(watch, KlippyState::STARTUP, 15000) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::STARTUP, 20000) == RestartVerdict::Failed);
    }
    SECTION("a SHUTDOWN waits out the timeout, then fails") {
        RestartWatch watch = restart_watch_for(10000);
        CHECK(judge_restart_poll(watch, KlippyState::SHUTDOWN, 9999) == RestartVerdict::Waiting);
        CHECK(judge_restart_poll(watch, KlippyState::SHUTDOWN, 10000) == RestartVerdict::Failed);
    }
}

TEST_CASE("settings_hold compares what configfile.settings reports",
          "[plugin_config_edit][config][restart_watch]") {
    const json settings = {{"extruder", {{"control", "mpc"}, {"heater_power", 50.0}}},
                           {"heater_bed", {{"control", "pid"}}}};
    std::string why;
    CHECK(settings_hold(settings, {{"extruder", "control", "mpc"}}));
    CHECK(settings_hold(settings, {{"Extruder", "Control", "MPC"}}));
    CHECK(settings_hold(settings, {{"extruder", "heater_power", "50"}}));
    CHECK(settings_hold(settings, {}));
    CHECK_FALSE(settings_hold(settings, {{"heater_bed", "control", "mpc"}}, &why));
    CHECK(why == "[heater_bed] control is 'pid', not 'mpc'");
    CHECK_FALSE(settings_hold(settings, {{"extruder", "cooling_fan", "fan"}}, &why));
    CHECK(why == "[extruder] cooling_fan is unset, not 'fan'");
    CHECK_FALSE(settings_hold(json(nullptr), {{"extruder", "control", "mpc"}}));
}

TEST_CASE_METHOD(LVGLTestFixture, "an expected setting the restart did not take reverts the edit",
                 "[plugin_config_edit][config][editor][restart_watch]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files(
        {{"printer.cfg", kExtruderRoot}, {"machine.cfg", "[extruder]\ncontrol: pid\n"}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = extruder_read();
    client.edit_reply = plugin_backups();
    // Klippy comes back READY, but a SAVE_CONFIG copy kept the old control.
    client.settings_reply = extruder_settings("pid");

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    EditorRun run;
    editor.safe_multi_edit(
        api, "extruder", {{ConfigEdit::Type::ADD_KEY, "control", "mpc"}},
        [&run]() { run.succeed(); }, [&run](const std::string& err) { run.fail(err); }, 300,
        {{"extruder", "control", "mpc"}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
    helix::ui::UpdateQueue::instance().drain();

    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find("still uses the old value") != std::string::npos);
    CHECK(run.error.find("Your config was put back") != std::string::npos);
    auto copies = client.params_of("server.files.copy");
    REQUIRE(copies.size() == 1);
    CHECK(copies[0]["source"] == "config/machine.cfg.helixbak-1");
    CHECK(copies[0]["dest"] == "config/machine.cfg");
}

TEST_CASE_METHOD(LVGLTestFixture, "a PID to MPC migration calibrates only on a confirmed MPC",
                 "[plugin_config_edit][config][pid][restart_watch]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files(
        {{"printer.cfg", kExtruderRoot}, {"machine.cfg", "[extruder]\ncontrol: pid\n"}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = extruder_read();
    client.edit_reply = plugin_backups();

    // The settings layer takes no change while the app's Klippy is not ready.
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    PIDCalibrationPanel panel;
    panel.init_subjects();
    panel.set_api(&api);
    using Access = helix::ui::PIDCalibrationPanelTestAccess;
    Access::use_mpc(panel);
    auto& editor = Access::config_editor(panel);
    editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    Access::set_migration_restart_timeout_ms(panel, 300);

    auto migrate = [&]() {
        Access::start_mpc_migration(panel);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(
            wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
        helix::ui::UpdateQueue::instance().drain();
    };

    SECTION("Klippy halted on the new config: no calibration, the edit reverted") {
        client.set_restart_outcome(MoonrakerClientMock::KlippyState::ERROR);
        client.set_klippy_error_message("Option 'heater_power' is not valid in section 'extruder'");
        migrate();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::ERROR);
        CHECK(Access::error_message(panel).find("Your config was put back") != std::string::npos);
        CHECK(client.params_of("server.files.copy").size() == 1);
    }
    SECTION("Klippy ready but still on PID: no calibration, the edit reverted") {
        client.settings_reply = extruder_settings("pid");
        migrate();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::ERROR);
        CHECK(Access::error_message(panel).find("still uses the old value") != std::string::npos);
        CHECK(client.params_of("server.files.copy").size() == 1);
    }
    SECTION("Klippy ready on MPC: calibration starts") {
        client.settings_reply = extruder_settings("mpc");
        migrate();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
        CHECK(client.params_of("server.files.copy").empty());
    }
    SECTION("Klippy ready on MPC before the client hears it: calibration waits for it") {
        // The editor's printer.info poll sees READY a moment before the
        // client's notify_klippy_ready, and the API refuses gcode until then.
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
        client.settings_reply = extruder_settings("mpc");
        auto mpc_sent = [&]() {
            for (const auto& p : client.params_of("printer.gcode.script")) {
                if (p.value("script", "").find("MPC_CALIBRATE") != std::string::npos)
                    return true;
            }
            return false;
        };
        migrate();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::MIGRATING);
        CHECK_FALSE(mpc_sent());

        state.set_klippy_state_sync(helix::KlippyState::READY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
        CHECK(mpc_sent());
    }
    SECTION("Klippy shuts down again during the wait: no heating on the next READY") {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
        client.settings_reply = extruder_settings("mpc");
        migrate();
        REQUIRE(panel.get_state() == PIDCalibrationPanel::State::MIGRATING);

        state.set_klippy_state_sync(helix::KlippyState::STARTUP);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(panel.get_state() == PIDCalibrationPanel::State::MIGRATING);

        // An e-stop or MCU fault, then a restart inside the wait.
        state.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::ERROR);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::ERROR);
        for (const auto& p : client.params_of("printer.gcode.script")) {
            CHECK(p.value("script", "").find("MPC_CALIBRATE") == std::string::npos);
        }
    }
    SECTION("Abort during the wait: no heating on the next READY") {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
        client.settings_reply = extruder_settings("mpc");
        migrate();
        REQUIRE(panel.get_state() == PIDCalibrationPanel::State::MIGRATING);

        Access::abort_clicked(panel);
        // A second migration confirmed while the first wait's READY is due.
        Access::enter_migrating(panel);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        for (const auto& p : client.params_of("printer.gcode.script")) {
            CHECK(p.value("script", "").find("MPC_CALIBRATE") == std::string::npos);
        }
    }
    SECTION("Klippy never reported ready to the client: the wait ends in an error") {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
        client.settings_reply = extruder_settings("mpc");
        migrate();
        REQUIRE(panel.get_state() == PIDCalibrationPanel::State::MIGRATING);

        process_lvgl(400);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(panel.get_state() == PIDCalibrationPanel::State::ERROR);
    }
    // The restart's simulated return to READY runs on a mock thread; let it land here.
    process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLTestFixture, "safe_edit_value takes the plugin path when it is ready",
                 "[plugin_config_edit][config][editor]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", "[probe]\nz_offset: 1.2\n"}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
    client.config_reply = read_result("probe", {{"z_offset", option("1.2")}});

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    bool succeeded = false;
    editor.safe_edit_value(
        api, "probe", "z_offset", "1.3", [&]() { succeeded = true; }, [](const std::string&) {},
        300);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(1200);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(succeeded);
    auto writes = client.params_of("server.helix.config_edit");
    REQUIRE(writes.size() == 1);
    CHECK(writes[0]["edits"][0]["expect"] == "1.2");
    CHECK(writes[0]["edits"][0]["value"] == "1.3");
}

// Backups and the SAVE_CONFIG block on the file-API path

TEST_CASE("config backups live under .helix_backups at the file's own path",
          "[plugin_config_edit][config]") {
    CHECK(config_backup_path("printer.cfg") == ".helix_backups/printer.cfg.helix_backup");
    CHECK(config_backup_path("conf.d/a.cfg") == ".helix_backups/conf.d/a.cfg.helix_backup");
    CHECK(config_backup_original(".helix_backups/conf.d/a.cfg.helix_backup") == "conf.d/a.cfg");
    CHECK_FALSE(config_backup_original("printer.cfg.helix_backup"));
    CHECK_FALSE(config_backup_original(".helix_backups/printer.cfg.helixbak-20261022-101500"));
    CHECK_FALSE(config_backup_original(".helix_backups/.helix_backup"));
}

namespace {

const std::string kRootWithAutosave = "[include shaper.cfg]\n"
                                      "[printer]\n"
                                      "kinematics: corexy\n"
                                      "\n"
                                      "#*# <---------------------- SAVE_CONFIG "
                                      "---------------------->\n"
                                      "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are "
                                      "auto-generated.\n"
                                      "#*#\n"
                                      "#*# [input_shaper]\n"
                                      "#*# shaper_freq_x = 48.2\n";
const std::string kShaperInclude = "[input_shaper]\nshaper_type_y: ei\n";

} // namespace

TEST_CASE("config_edit_target_file sends a SAVE_CONFIG-only option to printer.cfg",
          "[plugin_config_edit][config]") {
    KlipperConfigEditor editor;
    const std::map<std::string, std::string> files = {{"printer.cfg", kRootWithAutosave},
                                                      {"shaper.cfg", kShaperInclude}};
    const auto sections = editor.resolve_includes(files, "printer.cfg");
    REQUIRE(sections.at("input_shaper").file_path == "shaper.cfg");

    CHECK(config_edit_target_file(sections, kRootWithAutosave, "input_shaper",
                                  {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}) ==
          "printer.cfg");
    CHECK(config_edit_target_file(sections, kRootWithAutosave, "input_shaper",
                                  {{ConfigEdit::Type::ADD_KEY, "shaper_type_y", "mzv"}}) ==
          "shaper.cfg");
    CHECK(config_edit_target_file(sections, kRootWithAutosave, "input_shaper",
                                  {{ConfigEdit::Type::ADD_KEY, "damping_ratio_x", "0.1"}}) ==
          "shaper.cfg");
    CHECK(config_edit_target_file(sections, kRootWithAutosave, "firmware_retraction",
                                  {{ConfigEdit::Type::ADD_KEY, "retract_length", "1"}}) ==
          "printer.cfg");
    CHECK(config_edit_target_file(sections, kRootWithAutosave, "firmware_retraction",
                                  {{ConfigEdit::Type::SET_VALUE, "retract_length", "1"}})
              .empty());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "file API writes a SAVE_CONFIG-only option into printer.cfg behind a backup",
                 "[plugin_config_edit][config][editor]") {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api(client, state);
    api.set_config_files({{"printer.cfg", kRootWithAutosave}, {"shaper.cfg", kShaperInclude}});
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);

    KlipperConfigEditor editor;
    editor.set_feature_state_source([]() { return PluginFeatureState::Absent; });
    EditorRun run;
    run_multi_edit(*this, editor, api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run);

    CHECK(run.succeeded);
    auto root = api.get_uploaded_config("printer.cfg");
    REQUIRE(root.has_value());
    CHECK(root->find("[input_shaper]\nshaper_freq_x: 41.6") < root->find("#*# <---"));
    CHECK(api.get_uploaded_config("shaper.cfg") == kShaperInclude);

    auto dirs = client.params_of("server.files.post_directory");
    REQUIRE(dirs.size() == 1);
    CHECK(dirs[0]["path"] == "config/.helix_backups");
    auto copies = client.params_of("server.files.copy");
    REQUIRE(copies.size() == 1);
    CHECK(copies[0]["source"] == "config/printer.cfg");
    CHECK(copies[0]["dest"] == "config/.helix_backups/printer.cfg.helix_backup");
}

TEST_CASE_METHOD(LVGLTestFixture, "the --test Kalico printer on PID switches to MPC and calibrates",
                 "[plugin_config_edit][config][pid][restart_watch]") {
    // HELIX_MOCK_KALICO_CONTROL=pid: the mock serves a printer.cfg on PID, and a
    // restart reads the [extruder] the migration wrote back.
    ScopedEnv kalico("HELIX_MOCK_KALICO", "1");
    ScopedEnv control("HELIX_MOCK_KALICO_CONTROL", "pid");
    PrinterState state;
    MoonrakerClientMock client;
    client.set_simulation_speedup(1000.0);
    MoonrakerAPIMock api(client, state);
    MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);

    // The settings layer takes no change while the app's Klippy is not ready.
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    PIDCalibrationPanel panel;
    panel.init_subjects();
    panel.set_api(&api);
    using Access = helix::ui::PIDCalibrationPanelTestAccess;
    Access::use_mpc(panel);
    auto& editor = Access::config_editor(panel);
    // As in --test: the plugin route is offered, the mock has no
    // server.helix.config, and the file API serves the edit.
    editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    Access::set_migration_restart_timeout_ms(panel, 2000);

    Access::start_mpc_migration(panel);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
    helix::ui::UpdateQueue::instance().drain();

    INFO("error: " << Access::error_message(panel));
    CHECK(panel.get_state() == PIDCalibrationPanel::State::CALIBRATING);
    CHECK(client.impl().kalico_extruder_control() == "mpc");
    auto written = api.get_uploaded_config("printer.cfg");
    REQUIRE(written.has_value());
    CHECK(written->find("control: mpc") != std::string::npos);
    process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();
}

// The plugin route checks the merged config too

namespace {

json option_in(const std::string& value, const std::string& file) {
    return {{"value", value}, {"file", file}, {"line", 2}, {"autosave", false}};
}

const std::vector<ConfigEdit> kNonlinearEdits = {
    {ConfigEdit::Type::REMOVE_KEY, "pressure_advance", ""},
    {ConfigEdit::Type::ADD_KEY, "pressure_advance_model", "tanh"}};

struct PluginBench {
    PrinterState state;
    helix::testing::ShutdownFirst<ConfigPluginMockClient> client;
    MoonrakerAPIMock api{client, state};
    KlipperConfigEditor editor;

    PluginBench(std::map<std::string, std::string> files, json options) {
        api.set_config_files(std::move(files));
        MoonrakerClientTestAccess::force_connection_state(client, ConnectionState::CONNECTED);
        client.config_reply = read_result("extruder", std::move(options));
        editor.set_feature_state_source([]() { return PluginFeatureState::Ready; });
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "the plugin route does not leave another file's copy of a removed key",
                 "[plugin_config_edit][config][editor][merged]") {
    PluginBench bench({{"printer.cfg", "[include early.cfg]\n[extruder]\nstep_pin: PA1\n"},
                       {"early.cfg", "[extruder]\npressure_advance: 0.04\n"}},
                      {{"pressure_advance", option_in("0.04", "early.cfg")}});
    EditorRun run;
    run_multi_edit(*this, bench.editor, bench.api, "extruder", kNonlinearEdits, run);

    CHECK(run.error.empty());
    CHECK(run.succeeded);
    // Two files change, which the plugin cannot write as one edit.
    CHECK(bench.client.params_of("server.helix.config_edit").empty());
    CHECK(bench.api.get_uploaded_config("early.cfg").value_or("").find("#pressure_advance: 0.04") !=
          std::string::npos);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "a written key that a later include redefines is set there as well as where it was read",
    "[plugin_config_edit][config][editor][merged]") {
    // The plugin reports the option in printer.cfg, but later.cfg is read after it and wins.
    PluginBench bench({{"printer.cfg", "[extruder]\npressure_advance: 0.04\n[include later.cfg]\n"},
                       {"later.cfg", "[extruder]\npressure_advance: 0.09\n"}},
                      {{"pressure_advance", option_in("0.04", "printer.cfg")}});
    EditorRun run;
    run_multi_edit(*this, bench.editor, bench.api, "extruder",
                   {{ConfigEdit::Type::ADD_KEY, "pressure_advance", "0.0375"}}, run);

    CHECK(run.succeeded);
    // Two files change, so the plugin does not write it.
    CHECK(bench.client.params_of("server.helix.config_edit").empty());
    const auto later = bench.api.get_uploaded_config("later.cfg");
    REQUIRE(later.has_value());
    CHECK(later->find("pressure_advance: 0.0375") != std::string::npos);
    CHECK(later->find("0.09") == std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "the plugin route comments out every repeat of a removed key",
                 "[plugin_config_edit][config][editor][merged]") {
    PluginBench bench(
        {{"printer.cfg",
          "[extruder]\npressure_advance: 0.04\nstep_pin: PA1\npressure_advance: 0.05\n"}},
        {{"pressure_advance", option_in("0.05", "printer.cfg")}});
    EditorRun run;
    run_multi_edit(*this, bench.editor, bench.api, "extruder", kNonlinearEdits, run);

    CHECK(run.succeeded);
    CHECK(bench.client.params_of("server.helix.config_edit").empty());
    const std::string written = bench.api.get_uploaded_config("printer.cfg").value_or("");
    CHECK(written.find("#pressure_advance: 0.04") != std::string::npos);
    CHECK(written.find("#pressure_advance: 0.05") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "the plugin route removes a key the SAVE_CONFIG block also holds",
                 "[plugin_config_edit][config][editor][merged]") {
    const std::string root = "[extruder]\npressure_advance: 0.04\n\n"
                             "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
                             "#*# DO NOT EDIT THIS BLOCK OR BELOW.  The contents are "
                             "auto-generated.\n#*#\n#*# [extruder]\n#*# pressure_advance = 0.05\n";
    PluginBench bench({{"printer.cfg", root}},
                      {{"pressure_advance", option_in("0.04", "printer.cfg")}});
    EditorRun run;
    run_multi_edit(*this, bench.editor, bench.api, "extruder", kNonlinearEdits, run);

    CHECK(run.error.empty());
    CHECK(run.succeeded);
    const auto edits = bench.client.params_of("server.helix.config_edit");
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].dump().find("pressure_advance_model") != std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a plugin edit whose reply is lost is not reported as refused",
                 "[plugin_config_edit][config][editor]") {
    PluginBench bench({{"printer.cfg", kShaperRoot}}, {{"shaper_freq_x", option("40")}});
    bench.client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});
    bench.client.edit_reply_lost = true;
    EditorRun run;
    run_multi_edit(*this, bench.editor, bench.api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run);

    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find("may or may not be saved") != std::string::npos);
    CHECK(run.error.find("refused") == std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture, "a plugin edit whose RESTART is refused is saved, not failed",
                 "[plugin_config_edit][config][editor][restart_watch]") {
    PluginBench bench({{"printer.cfg", kShaperRoot}}, {{"shaper_freq_x", option("40")}});
    bench.client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});
    bench.client.fail_next("printer.restart");
    EditorRun run;
    run_multi_edit(*this, bench.editor, bench.api, "input_shaper",
                   {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}}, run, 600);

    CHECK_FALSE(run.succeeded);
    CHECK(run.error == kSavedWithoutRestartError);
    CHECK(bench.client.params_of("server.helix.config_edit").size() == 1);
    // Nothing is restored: the edit is on disk for the next restart.
    CHECK(bench.client.params_of("server.files.copy").empty());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a print that starts while a plugin edit is judged gets no second restart",
                 "[plugin_config_edit][config][editor][job_guard]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    ps.set_klippy_state_sync(KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    PluginBench bench({{"printer.cfg", kShaperRoot}}, {{"shaper_freq_x", option("40")}});
    bench.client.config_reply = read_result("input_shaper", {{"shaper_freq_x", option("40")}});
    bench.client.settings_reply = {{"input_shaper", {{"shaper_freq_x", 40.0}}}};
    bench.client.edit_reply = {
        {"dry_run", false},
        {"files", json::array()},
        {"backups", {{{"file", "printer.cfg"}, {"backup", "printer.cfg.helixbak-1"}}}}};
    bool started = false;
    bench.client.on_restart = [&started, &ps]() {
        if (!started) {
            started = true;
            helix::ui::queue_update("test::print_starts", [&ps]() {
                helix::test::set_wire_state(ps, PrintJobState::PRINTING);
            });
        }
    };
    bench.editor.set_restart_poll_interval(std::chrono::milliseconds(1));
    EditorRun run;
    bench.editor.safe_multi_edit(
        bench.api, "input_shaper", {{ConfigEdit::Type::ADD_KEY, "shaper_freq_x", "41.6"}},
        [&run]() { run.succeed(); }, [&run](const std::string& err) { run.fail(err); }, 3000,
        {{"input_shaper", "shaper_freq_x", "41.6"}}, RestartKind::Klipper);
    REQUIRE(wait_for_outcome(*this, run));

    CHECK(started);
    CHECK_FALSE(run.succeeded);
    CHECK(run.error.find("not restarted") != std::string::npos);
    CHECK(bench.client.params_of("printer.restart").size() == 1);
    // The plugin's own backup is put back.
    const auto copies = bench.client.params_of("server.files.copy");
    REQUIRE(copies.size() == 1);
    CHECK(copies[0].value("dest", "") == "config/printer.cfg");
    REQUIRE(wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
    PrinterStateTestAccess::reset(ps);
}
