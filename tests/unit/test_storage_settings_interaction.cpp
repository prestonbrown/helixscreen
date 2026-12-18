// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Storage overlay: what a consumer's Clean up button sends to the
// printer, and when. A test client answers the storage RPCs and records every call.

#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_settings_storage.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/mock_client_subclass.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix_plugin_features.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"
#include "storage_report.h"

#include <algorithm>
#include <array>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using nlohmann::json;

namespace {

/// Answers the storage RPCs from fixed replies and records every call.
class StorageRpcClient : public helix::testing::MockClientSubclass {
  public:
    /// When set, the cleanup RPC is parked until release_cleanup() answers it.
    bool hold_cleanup = false;
    /// The timelapse directory also holds a file that is not a timelapse output.
    bool foreign_file = false;
    /// The timelapse root is a directory above the gcodes root.
    bool nested_roots = false;

    std::vector<std::pair<std::string, json>> calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return calls_;
    }
    std::vector<json> params_of(const std::string& method) const {
        std::vector<json> out;
        for (const auto& [m, p] : calls()) {
            if (m == method) {
                out.push_back(p);
            }
        }
        return out;
    }
    void clear_calls() {
        std::lock_guard<std::mutex> lock(mutex_);
        calls_.clear();
    }
    void release_cleanup() {
        std::function<void()> answer;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            answer = std::move(parked_);
            parked_ = nullptr;
        }
        if (answer) {
            answer();
        }
    }

    RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/,
                 uint32_t /*timeout_ms*/ = 0, bool /*silent*/ = false,
                 std::optional<rpc_error_policy::CallerIntent> /*intent*/ = std::nullopt) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            calls_.emplace_back(method, params);
        }
        json result;
        if (method == "server.helix.storage") {
            result = {{"volume", {{"total", 1000000}, {"used", 600000}, {"free", 400000}}},
                      {"consumers", json::array({{{"name", "helix_temp"},
                                                  {"bytes", 300},
                                                  {"files", 2},
                                                  {"available", true},
                                                  {"cleanable", true}}})}};
        } else if (method == "server.helix.storage_cleanup") {
            result = {{"freed", 300}, {"errors", 0}};
            if (hold_cleanup) {
                std::lock_guard<std::mutex> lock(mutex_);
                parked_ = [success_cb, result]() { success_cb(json{{"result", result}}); };
                return 0;
            }
        } else if (method == "server.files.roots") {
            result = json::array(
                {{{"name", "gcodes"}, {"path", "/data/gcodes"}},
                 {{"name", "config"}, {"path", "/data/config"}},
                 {{"name", "timelapse"}, {"path", nested_roots ? "/data" : "/data/timelapse"}}});
        } else if (method == "server.files.get_directory") {
            const std::string path = params.value("path", "");
            json files = json::array();
            if (path == "timelapse") {
                files = json::array(
                    {{{"filename", "a.mp4"}, {"size", 100}, {"modified", 1}},
                     {{"filename", "b.mp4"}, {"size", 200}, {"modified", 1}},
                     // Still being written: too new to delete.
                     {{"filename", "new.mp4"}, {"size", 50}, {"modified", std::time(nullptr)}}});
                if (foreign_file) {
                    files.push_back({{"filename", "notes.txt"}, {"size", 5}, {"modified", 1}});
                }
            }
            result = {{"dirs", json::array()},
                      {"files", files},
                      {"disk_usage", {{"total", 1000000}, {"free", 400000}}}};
        } else if (method == "server.files.delete_file") {
            result = json::object();
        } else {
            return 0;
        }
        if (success_cb) {
            success_cb(json{{"result", result}});
        }
        return 0;
    }

  private:
    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, json>> calls_;
    std::function<void()> parked_;
};

struct StorageInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    PrinterState& state = get_printer_state();
    helix::testing::ShutdownFirst<StorageRpcClient> client;
    IMoonrakerClient* previous_client = nullptr;

    /// @p plugin_ready: the HelixPrint plugin reports its storage feature as ready.
    void open(bool plugin_ready) {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        PrinterStateTestAccess::reset(state);
        state.init_subjects(true);
        auto& plugin = state.plugin_status_state();
        plugin.set_installed(plugin_ready);
        plugin.set_features(plugin_ready ? parse_plugin_features(json{{"features",
                                                                       {{storage::kStorageFeature,
                                                                         {{"version", 1},
                                                                          {"available", true},
                                                                          {"enabled", true},
                                                                          {"reason", nullptr}}}}}})
                                         : PluginFeatureMap{});
        previous_client = get_moonraker_client();
        set_moonraker_client(&client);
        REQUIRE(helix::settings::get_storage_settings_overlay().show(lv_screen_active()));
        pump();
        REQUIRE_FALSE(client.calls().empty());
    }

    ~StorageInteractionFixture() {
        client.release_cleanup();
        pump();
        set_moonraker_client(previous_client);
        StaticPanelRegistry::instance().destroy_all();
        auto& plugin = state.plugin_status_state();
        plugin.set_features({});
        plugin.set_installed(false);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        PrinterStateTestAccess::reset(state);
    }

    void pump() {
        for (int i = 0; i < 4; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    void tap_clean(const char* consumer) {
        const std::string name = std::string("storage_clean_") + consumer;
        lv_obj_t* button = lv_obj_find_by_name(lv_screen_active(), name.c_str());
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        pump();
    }

    /// Presses the open confirmation's button; false when no dialog is open.
    bool press_dialog(const char* button_name) {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        if (dialog == nullptr) {
            return false;
        }
        lv_obj_t* button = lv_obj_find_by_name(dialog, button_name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        pump();
        return true;
    }
};

} // namespace

TEST_CASE_METHOD(StorageInteractionFixture,
                 "Storage: tapping Clean up deletes nothing until confirmed",
                 "[storage_settings][ui_interaction][panel_interaction]") {
    open(true);
    client.clear_calls();

    tap_clean("helix_temp");

    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK(client.params_of("server.helix.storage_cleanup").empty());
    CHECK(client.params_of("server.files.delete_file").empty());
}

TEST_CASE_METHOD(StorageInteractionFixture, "Storage: cancelling the confirmation deletes nothing",
                 "[storage_settings][ui_interaction][panel_interaction]") {
    open(true);
    client.clear_calls();

    tap_clean("helix_temp");
    REQUIRE(press_dialog("btn_secondary"));

    CHECK(client.params_of("server.helix.storage_cleanup").empty());
}

TEST_CASE_METHOD(StorageInteractionFixture,
                 "Storage: confirming sends one plugin cleanup naming that consumer",
                 "[storage_settings][ui_interaction][panel_interaction]") {
    open(true);
    client.clear_calls();

    tap_clean("helix_temp");
    REQUIRE(press_dialog("btn_primary"));

    const auto sent = client.params_of("server.helix.storage_cleanup");
    REQUIRE(sent.size() == 1);
    CHECK(sent[0]["consumer"] == "helix_temp");
    CHECK(client.params_of("server.files.delete_file").empty());
}

TEST_CASE_METHOD(StorageInteractionFixture,
                 "Storage: a second tap while a cleanup runs opens nothing and sends nothing",
                 "[storage_settings][ui_interaction][panel_interaction]") {
    client.hold_cleanup = true;
    open(true);
    client.clear_calls();

    tap_clean("helix_temp");
    REQUIRE(press_dialog("btn_primary"));
    REQUIRE(client.params_of("server.helix.storage_cleanup").size() == 1);

    tap_clean("helix_temp");
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(client.params_of("server.helix.storage_cleanup").size() == 1);

    // Once the printer answers, the next cleanup goes out.
    client.hold_cleanup = false;
    client.release_cleanup();
    pump();
    tap_clean("helix_temp");
    REQUIRE(press_dialog("btn_primary"));
    CHECK(client.params_of("server.helix.storage_cleanup").size() == 2);
}

TEST_CASE_METHOD(StorageInteractionFixture,
                 "Storage: without the plugin, cleanup deletes each old timelapse video itself",
                 "[storage_settings][ui_interaction][panel_interaction]") {
    open(false);
    client.clear_calls();

    tap_clean("timelapse");
    CHECK(client.params_of("server.files.delete_file").empty());
    REQUIRE(press_dialog("btn_primary"));

    CHECK(client.params_of("server.helix.storage_cleanup").empty());
    std::vector<std::string> deleted;
    for (const json& p : client.params_of("server.files.delete_file")) {
        deleted.push_back(p["path"]);
    }
    std::sort(deleted.begin(), deleted.end());
    // The video still being written stays.
    CHECK(deleted == std::vector<std::string>{"timelapse/a.mp4", "timelapse/b.mp4"});
}

TEST_CASE_METHOD(StorageInteractionFixture,
                 "Storage: a timelapse directory holding other files is never cleaned without the "
                 "plugin",
                 "[storage_settings][ui_interaction][panel_interaction]") {
    client.foreign_file = true;
    open(false);
    client.clear_calls();

    tap_clean("timelapse");
    press_dialog("btn_primary");

    CHECK(client.params_of("server.files.delete_file").empty());
}

TEST_CASE_METHOD(StorageInteractionFixture,
                 "Storage: a timelapse root that holds the gcodes root is never cleaned without "
                 "the plugin",
                 "[storage_settings][ui_interaction][panel_interaction]") {
    client.nested_roots = true;
    open(false);
    client.clear_calls();

    tap_clean("timelapse");
    press_dialog("btn_primary");

    CHECK(client.params_of("server.files.delete_file").empty());
}
