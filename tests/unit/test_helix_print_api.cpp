// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/core/update_queue.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client.h"
#include "../../include/moonraker_job_api.h"
#include "../../include/moonraker_request_tracker.h"
#include "../../include/printer_state.h"
#include "../../include/standing_print_options.h"
#include "../../include/storage_report.h"
#include "printer_plugin_status_state.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Scripts the helix_print plugin's print_modified (always an error) and the stock
// printer.print.start (success). Callbacks fire synchronously.
namespace {
class FallbackScriptedClient : public helix::MoonrakerClient {
  public:
    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        (void)silent;
        (void)intent;
        if (method == "server.helix.print_modified") {
            ++print_modified_calls;
            print_modified_timeout_ms = timeout_ms;
            if (error_cb) {
                MoonrakerError err;
                err.type = print_modified_error;
                err.code = print_modified_code;
                err.message = "helix_print v1.0.0 print_modified bug";
                err.method = method;
                error_cb(err);
            }
            return 1;
        }
        if (method == "printer.print.start") {
            ++print_start_calls;
            print_start_filename = params.value("filename", std::string{});
            print_start_params = params;
            if (success_cb) {
                success_cb(json::object());
            }
            return 2;
        }
        return 0;
    }

    // The default is a prompt refusal from a plugin that did answer.
    MoonrakerErrorType print_modified_error = MoonrakerErrorType::VALIDATION_ERROR;
    int print_modified_code = 0;
    uint32_t print_modified_timeout_ms = 0;
    int print_modified_calls = 0;
    int print_start_calls = 0;
    std::string print_start_filename;
    json print_start_params;
};
} // namespace

namespace {
/// Answers server.helix.status with @p result, as a plugin of some vintage does.
class PluginStatusScriptedClient : public helix::MoonrakerClient {
  public:
    explicit PluginStatusScriptedClient(json result) : result_(std::move(result)) {}

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& /*params*/,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/,
        uint32_t /*timeout_ms*/ = 0, bool /*silent*/ = false,
        std::optional<helix::rpc_error_policy::CallerIntent> /*intent*/ = std::nullopt) override {
        if ((method == "server.helix.status" || method == "printer.objects.query") && success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", result_}});
        }
        return 1;
    }

  private:
    json result_;
};
} // namespace

TEST_CASE("a config file query with nothing to read tells its caller", "[print][api]") {
    PrinterState state;
    state.init_subjects(false);
    for (const json& result :
         {json{{"status", json::object()}}, json{{"status", {{"configfile", json::object()}}}}}) {
        CAPTURE(result.dump());
        PluginStatusScriptedClient client(result);
        MoonrakerAPI api(client, state);
        bool read = false;
        std::optional<MoonrakerErrorType> error;
        api.query_configfile([&](const json&) { read = true; },
                             [&](const MoonrakerError& err) { error = err.type; });
        CHECK_FALSE(read);
        CHECK(error == MoonrakerErrorType::PARSE_ERROR);
    }
}

TEST_CASE("a plugin status that names no version reports none", "[print][api][plugin_installer]") {
    PrinterState state;
    state.init_subjects(false);
    auto check = [&state](json result) {
        PluginStatusScriptedClient client(std::move(result));
        MoonrakerAPI api(client, state);
        std::optional<helix::HelixPluginInfo> info;
        api.job().check_helix_plugin([&info](const helix::HelixPluginInfo& i) { info = i; },
                                     [](const MoonrakerError&) {});
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(info.has_value());
        return *info;
    };

    const auto unversioned = check(json{{"enabled", true}});
    CHECK(unversioned.present);
    CHECK(unversioned.available);
    CHECK(unversioned.version.empty());

    const auto versioned = check(json{{"enabled", false}, {"version", "1.2.0"}});
    CHECK(versioned.version == "1.2.0");
    CHECK_FALSE(versioned.available);
}

TEST_CASE("a plugin status features map reaches the plugin_feature gate",
          "[print][api][plugin_feature]") {
    PrinterState state;
    state.init_subjects(false);
    PluginStatusScriptedClient client(
        json{{"enabled", true},
             {"version", "1.3.0"},
             {"api", 2},
             {"features",
              {{"plr", {{"version", 1}, {"available", true}, {"enabled", true}}},
               {"print_hooks", {{"version", 1}, {"available", true}, {"enabled", false}}}}}});
    MoonrakerAPI api(client, state);
    std::optional<helix::HelixPluginInfo> info;
    api.job().check_helix_plugin([&info](const helix::HelixPluginInfo& i) { info = i; },
                                 [](const MoonrakerError&) {});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(info.has_value());
    REQUIRE(info->features.size() == 2);

    auto& plugin = state.plugin_status_state();
    plugin.set_features(info->features);
    plugin.set_installed(true);
    CHECK(plugin.plugin_feature("plr", 1) == helix::PluginFeatureState::Ready);
    CHECK(plugin.plugin_feature("plr", 2) == helix::PluginFeatureState::Absent);
    CHECK(plugin.plugin_feature("print_hooks", 1) == helix::PluginFeatureState::Disabled);
    CHECK(plugin.plugin_feature("event_journal", 1) == helix::PluginFeatureState::Absent);

    plugin.set_installed(false);
    CHECK(plugin.plugin_feature("plr", 1) == helix::PluginFeatureState::Absent);

    plugin.set_installed(true);
    plugin.set_features({});
    CHECK(plugin.plugin_feature("plr", 1) == helix::PluginFeatureState::Absent);
}

// The plugin answers print_modified only after the same Klipper ack printer.print.start waits
// on, and it starts the print before it answers. A stock start replaces only a plugin that
// answered with a fault of its own: after a timeout or a lost connection the print may be
// running (and reading the temp copy), a 400 refuses the request, and on 507 (no space) the
// copy is gone.
TEST_CASE("HelixPrint API - only a faulty plugin reply falls back to printer.print.start",
          "[print][api][2038][1451][plugin_storage]") {
    const struct {
        const char* name;
        MoonrakerErrorType error;
        int code;
        bool stock_start;
    } rows[] = {
        {"endpoint bug", MoonrakerErrorType::VALIDATION_ERROR, 0, true},
        {"refused as invalid", MoonrakerErrorType::VALIDATION_ERROR, 400, false},
        {"never answered", MoonrakerErrorType::TIMEOUT, 0, false},
        {"connection lost", MoonrakerErrorType::CONNECTION_LOST, 0, false},
        {"no space", MoonrakerErrorType::VALIDATION_ERROR, helix::storage::kNoSpaceRpcCode, false},
    };
    const std::string temp_path = ".helix_temp/modified_1_benchy.gcode";
    for (const auto& row : rows) {
        INFO(row.name);
        FallbackScriptedClient client;
        client.print_modified_error = row.error;
        client.print_modified_code = row.code;
        PrinterState state;
        state.init_subjects(false);
        MoonrakerAPI api(client, state);
        helix::screen_start_ledger().withdraw_any();

        std::optional<ModifiedPrintResult> result;
        std::optional<int> error_code;
        api.job().start_modified_print(
            "benchy.gcode", temp_path, {"bed_leveling_disabled"},
            [&](const ModifiedPrintResult& r) { result = r; },
            [&](const MoonrakerError& err) { error_code = err.code; }, {{"tools", "2,,1"}});
        helix::ui::UpdateQueue::instance().drain();

        CHECK(client.print_modified_calls == 1);
        // At the tracker default it would give up while a print that heats in its start
        // macro is running; it can never deserve less than printer.print.start's ceiling.
        CHECK(client.print_modified_timeout_ms >
              helix::MoonrakerRequestTracker::kDefaultRequestTimeoutMs);
        CHECK(client.print_modified_timeout_ms >= MoonrakerJobAPI::kPrintStartTimeoutMs);

        CHECK(client.print_start_calls == (row.stock_start ? 1 : 0));
        CHECK(result.has_value() == row.stock_start);
        CHECK(error_code.has_value() == !row.stock_start);
        if (row.stock_start) {
            // The temp path verbatim (already gcodes-root-relative) and the print's tool map.
            CHECK(client.print_start_filename == temp_path);
            CHECK(client.print_start_params.value("tools", std::string{}) == "2,,1");
            REQUIRE(result.has_value());
            CHECK(result->status == "printing");
            CHECK(result->original_filename == "benchy.gcode");
            CHECK(result->print_filename == temp_path);
        } else {
            CHECK(error_code == row.code);
        }
        if (row.code == helix::storage::kNoSpaceRpcCode) {
            // Nothing started, so the screen's start note is withdrawn: a print some other
            // client starts next is not taken for this one.
            CHECK_FALSE(helix::screen_start_ledger().withdraw_any());
        }
    }
}

TEST_CASE("HelixPrint API - start_modified_print sends nothing for a bad path",
          "[print][api][security]") {
    const struct {
        const char *original, *temp;
        bool sent;
        const char* error; // text the refusal carries, when it matters
    } rows[] = {
        {"../../../etc/passwd", ".helix_temp/mod_123.gcode", false, "directory traversal"},
        {"test\nfile.gcode", ".helix_temp/mod_123.gcode", false, ""},
        {"benchy.gcode", "../../../etc/passwd", false, "directory traversal"},
        {"benchy.gcode", ".helix_temp/mod\n123.gcode", false, ""},
        {"benchy.gcode", ".helix_temp/mod_benchy.gcode", true, ""},
        {"prints/2024/benchy.gcode", ".helix_temp/mod_benchy.gcode", true, ""},
    };
    for (const auto& row : rows) {
        CAPTURE(row.original, row.temp);
        FallbackScriptedClient client;
        PrinterState state;
        state.init_subjects(false);
        MoonrakerAPI api(client, state);

        bool succeeded = false;
        std::string error;
        api.job().start_modified_print(
            row.original, row.temp, {"test_mod"},
            [&](const ModifiedPrintResult&) { succeeded = true; },
            [&](const MoonrakerError& err) { error = err.message; });
        helix::ui::UpdateQueue::instance().drain();

        CHECK(client.print_modified_calls == (row.sent ? 1 : 0));
        CHECK(succeeded == row.sent); // sent: the scripted fallback starts it
        CHECK(error.empty() == row.sent);
        CHECK(error.find(row.error) != std::string::npos);
    }
}
