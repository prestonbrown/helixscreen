// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/mock_client_subclass.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_file_api.h"
#include "plr_backend.h"
#include "print_completion.h"
#include "printer_state.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Answers list_files the way Moonraker does (paths relative to the root, the
/// whole tree whatever directory was asked for) and records deletes.
class StagingFileAPI : public MoonrakerFileAPI {
  public:
    explicit StagingFileAPI(MoonrakerClient& client) : MoonrakerFileAPI(client) {}

    void list_files(const std::string& root, const std::string& path, bool /*recursive*/,
                    FileListCallback on_success, ErrorCallback /*on_error*/) override {
        listed.push_back(root + ":" + path);
        std::vector<FileInfo> files;
        for (const std::string& p : tree) {
            FileInfo f;
            f.path = p;
            f.filename = p;
            const auto when = modified.find(p);
            f.modified = when == modified.end() ? 0.0 : when->second;
            files.push_back(f);
        }
        on_success(files);
    }

    void delete_file(const std::string& filename, SuccessCallback on_success,
                     ErrorCallback /*on_error*/) override {
        deleted.push_back(filename);
        if (on_success) {
            on_success();
        }
    }

    std::vector<std::string> tree = {".helix_temp/modified_1p_a.gcode",
                                     "helix_staging/modified_2p_b.gcode", "parts/d.gcode",
                                     "e.gcode"};
    std::map<std::string, double> modified;
    std::vector<std::string> listed;
    std::vector<std::string> deleted;
};

class StagingAPI : public MoonrakerAPIMock {
  public:
    StagingAPI(MoonrakerClient& client, PrinterState& state) : MoonrakerAPIMock(client, state) {
        auto f = std::make_unique<StagingFileAPI>(client);
        staging = f.get();
        file_api_ = std::move(f);
    }
    StagingFileAPI* staging = nullptr;
};

/// Answers server.helix.plr.status as the HelixPrint plugin does, holding a
/// power-loss snapshot of @p snapshot_file; any other reply is the mock's.
class PlrStatusClient : public helix::testing::MockClientSubclass {
  public:
    explicit PlrStatusClient(std::optional<MoonrakerError> refusal = std::nullopt)
        : MockClientSubclass(MoonrakerClientMock::PrinterType::VORON_24),
          refusal_(std::move(refusal)) {}

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (method != kPlrStatusRpc) {
            return MoonrakerClientMock::send_jsonrpc(method, params, success_cb, error_cb,
                                                     timeout_ms, silent, intent);
        }
        if (refusal_) {
            error_cb(*refusal_);
            return 0;
        }
        json snapshot = nullptr;
        if (!snapshot_file.empty()) {
            snapshot = {{"job_id", "job1"}, {"filename", snapshot_file}, {"layer", 12}};
        }
        json result = {{"saving", true}, {"snapshot", snapshot}};
        if (resume_unaccounted) {
            result["resume_unaccounted"] = *resume_unaccounted;
        }
        success_cb(json{{"result", result}});
        return 0;
    }

    std::string snapshot_file;
    /// nullopt: an older plugin that does not send the field.
    std::optional<bool> resume_unaccounted = false;

  private:
    std::optional<MoonrakerError> refusal_;
};

} // namespace

TEST_CASE("the startup sweep empties every staging directory and nothing else",
          "[print_completion][staging]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->listed ==
          std::vector<std::string>{"gcodes:.helix_temp", "gcodes:helix_staging"});
    auto deleted = api.staging->deleted;
    std::sort(deleted.begin(), deleted.end());
    CHECK(deleted == std::vector<std::string>{"gcodes/.helix_temp/modified_1p_a.gcode",
                                              "gcodes/helix_staging/modified_2p_b.gcode"});
}

TEST_CASE("the startup sweep keeps every staged copy while a plugin print link is live",
          "[print_completion][staging]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);
    // Moonraker lists only links whose target exists; the hidden default and
    // the installer's visible name both hold the plugin's links.
    const std::string link =
        GENERATE(std::string(".helix_print/full/parts/d.gcode"),
                 std::string("helix_print/full/e.gcode"), std::string(".helix_print/legacy.gcode"));
    api.staging->tree.push_back(link);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted.empty());
}

TEST_CASE("the startup sweep keeps the staged copy a power-loss snapshot resumes from",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client;
    // An archive plate printed straight from its staged copy (#2321).
    client.snapshot_file = ".helix_temp/modified_1p_a.gcode";
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted ==
          std::vector<std::string>{"gcodes/helix_staging/modified_2p_b.gcode"});
}

TEST_CASE("the startup sweep keeps every staged copy for a snapshot without a job record",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client;
    client.resume_unaccounted = true;
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted.empty());
}

TEST_CASE("the startup sweep deletes only week-old copies while the power-loss status is unknown",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client(
        MoonrakerError::timeout(kPlrStatusRpc, 5000));
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);
    // The printer's clock reads mid-2021, years behind the screen's: the age
    // is measured against the printer's newest staged copy, never the screen's clock.
    const double printer_now = 1625000000.0;
    api.staging->tree.push_back(".helix_temp/modified_3p_c.gcode");
    api.staging->modified[".helix_temp/modified_3p_c.gcode"] = printer_now;
    // A copy from an hour ago may be the one a snapshot resumes from.
    api.staging->modified[".helix_temp/modified_1p_a.gcode"] = printer_now - 3600;
    api.staging->modified["helix_staging/modified_2p_b.gcode"] = printer_now;
    api.staging->tree.push_back("helix_staging/modified_4p_d.gcode");
    api.staging->modified["helix_staging/modified_4p_d.gcode"] = printer_now - 8 * 24 * 3600;

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted ==
          std::vector<std::string>{"gcodes/helix_staging/modified_4p_d.gcode"});
}

TEST_CASE("a future-dated file outside the staging dirs never moves the sweep's clock",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client(
        MoonrakerError::timeout(kPlrStatusRpc, 5000));
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);
    const double printer_now = 1625000000.0;
    // A copy that kept its source's mtime, a year ahead of the printer.
    api.staging->modified["e.gcode"] = printer_now + 365 * 24 * 3600;
    api.staging->tree.push_back(".helix_temp/modified_3p_c.gcode");
    api.staging->modified[".helix_temp/modified_1p_a.gcode"] = printer_now - 3600;
    api.staging->modified[".helix_temp/modified_3p_c.gcode"] = printer_now - 8 * 24 * 3600;
    api.staging->modified["helix_staging/modified_2p_b.gcode"] = printer_now;

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted ==
          std::vector<std::string>{"gcodes/.helix_temp/modified_3p_c.gcode"});
}

TEST_CASE("the startup sweep keeps everything when the printer's clock is unset",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client(
        MoonrakerError::timeout(kPlrStatusRpc, 5000));
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);
    // A board without an RTC that booted before NTP stamps files near 1970.
    api.staging->modified["e.gcode"] = 9 * 24 * 3600;
    api.staging->modified["helix_staging/modified_2p_b.gcode"] = 1000;

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted.empty());
}

TEST_CASE("the startup sweep treats an older plugin's silence on lost job records as unknown",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client;
    client.resume_unaccounted = std::nullopt;
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);
    const double printer_now = 1625000000.0;
    api.staging->modified[".helix_temp/modified_1p_a.gcode"] = printer_now - 3600;
    api.staging->modified["helix_staging/modified_2p_b.gcode"] = printer_now;
    api.staging->tree.push_back("helix_staging/modified_4p_d.gcode");
    api.staging->modified["helix_staging/modified_4p_d.gcode"] = printer_now - 8 * 24 * 3600;

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted ==
          std::vector<std::string>{"gcodes/helix_staging/modified_4p_d.gcode"});
}

TEST_CASE("the startup sweep runs in full without the HelixPrint plugin",
          "[print_completion][staging][plr]") {
    helix::testing::ShutdownFirst<PlrStatusClient> client(MoonrakerError::from_json_rpc(
        {{"code", -32601}, {"message", "Method not found"}}, kPlrStatusRpc));
    PrinterState state;
    state.init_subjects(false);
    StagingAPI api(client, state);

    cleanup_stale_helix_temp_files(&api);

    CHECK(api.staging->deleted.size() == 2);
}
