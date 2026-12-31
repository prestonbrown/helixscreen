// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/telemetry_manager_test_access.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "config.h"
#include "core/update_queue.h"
#include "system/telemetry_manager.h"

#include <filesystem>
#include <future>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kUuid = "11111111-2222-4333-8444-555555555555";
constexpr const char* kSalt = "66666666-7777-4888-8999-aaaaaaaaaaaa";
// printf %s "$uuid" | sha256sum, then printf %s "<that><salt>" | sha256sum
constexpr const char* kUuidHash =
    "cf4c4732fd3b8f8a55b60871950a2f22c893ea7afd75d2146826534e3f67cc49";
constexpr const char* kDeviceId =
    "5bf9f4b3d98cb33a5ebe525a345f3fd2ea295b6d2c23b29eeb04f1139289ef96";

/// A telemetry directory whose device has the fixed identity, and a server that
/// records each deletion request and answers `status`.
struct DeletionFixture : LVGLTestFixture, TelemetryTestFixture {
    TelemetryManager& tm = TelemetryManager::instance();
    std::vector<json> bodies;
    int status = 202;

    DeletionFixture() {
        helix::Config::get_instance()->set<int64_t>("/telemetry_deletion_requested_at", 0);
        tm.shutdown();
        fs::create_directories(temp_dir() / "config");
        fs::create_directories(temp_dir() / "state");
        write_file("state/telemetry_device.json", json({{"uuid", kUuid}, {"salt", kSalt}}).dump());
        start();
    }

    ~DeletionFixture() override {
        TelemetryManagerTestAccess::join_deletion_thread(tm);
        helix::ui::UpdateQueue::instance().drain();
        helix::Config::get_instance()->set<int64_t>("/telemetry_deletion_requested_at", 0);
    }

    void start() {
        // The identity's directory is apart from config/, as on a device.
        tm.init((temp_dir() / "config").string(), (temp_dir() / "state").string());
        TelemetryManagerTestAccess::set_transport(
            tm, [this](const std::string& url, const std::string& body, int) {
                if (url == TelemetryManager::kDeletionUrl) {
                    bodies.push_back(json::parse(body));
                    return std::pair<int, std::string>{status, ""};
                }
                return std::pair<int, std::string>{0, ""};
            });
    }

    /// Let a POST in flight finish and its result be handled.
    void settle() {
        TelemetryManagerTestAccess::join_deletion_thread(tm);
        helix::ui::UpdateQueue::instance().drain();
    }

    size_t pending_requests() const {
        const std::string text = read_file("state/telemetry_deletion.json");
        return text.empty() ? 0 : json::parse(text)["requests"].size();
    }

    std::string uuid_on_disk() const {
        return json::parse(read_file("state/telemetry_device.json"))["uuid"];
    }
};

} // namespace

TEST_CASE_METHOD(DeletionFixture, "Delete My Data waits offline, retries and keeps every request",
                 "[telemetry][deletion]") {
    tm.set_enabled(true);
    tm.record_session();
    tm.save_queue();
    status = 0;

    REQUIRE(tm.request_data_deletion());
    settle();

    CHECK_FALSE(tm.is_enabled());
    CHECK(tm.queue_size() == 0);
    CHECK(json::parse(read_file("config/telemetry_queue.json")).empty());
    CHECK(uuid_on_disk() != kUuid);
    REQUIRE(bodies.size() == 1);
    CHECK(bodies[0] == json({{"uuid_hash", kUuidHash}, {"salt", kSalt}}));
    CHECK(TelemetryManager::hash_device_id(kUuid, kSalt) == kDeviceId);
    CHECK(pending_requests() == 1);
    CHECK(tm.deletion_status().waiting);

    // A second request before the first got through is added beside it.
    REQUIRE(tm.request_data_deletion());
    settle();
    CHECK(pending_requests() == 2);

    // A tick inside the backoff sends nothing; one after it sends both.
    status = 202;
    const size_t sent = bodies.size();
    TelemetryManagerTestAccess::fire_deletion_timer(tm);
    settle();
    CHECK(bodies.size() == sent);

    // An update replaces the install directory, config/ with it.
    tm.shutdown();
    fs::remove_all(temp_dir() / "config");
    start();
    CHECK(pending_requests() == 2);

    TelemetryManagerTestAccess::advance_clock(tm, std::chrono::hours{25});
    TelemetryManagerTestAccess::fire_deletion_timer(tm);
    settle();
    settle();

    CHECK(bodies.size() == sent + 2);
    CHECK_FALSE(fs::exists(temp_dir() / "state" / "telemetry_deletion.json"));
    CHECK_FALSE(tm.deletion_status().waiting);
    CHECK(tm.deletion_status().accepted_at > 0);
}

TEST_CASE_METHOD(DeletionFixture,
                 "A deletion interrupted after saving its request is finished at "
                 "the next start",
                 "[telemetry][deletion]") {
    tm.set_enabled(true);
    tm.record_session();
    tm.save_queue();
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    write_file(
        "state/telemetry_deletion.json",
        json({{"requests", {{{"uuid_hash", kUuidHash}, {"salt", kSalt}, {"requested_at", 1000}}}}})
            .dump());

    start();

    CHECK_FALSE(tm.is_enabled());
    CHECK_FALSE(helix::Config::get_instance()->get<bool>("/telemetry_enabled", true));
    CHECK(tm.queue_size() == 0);
    CHECK(uuid_on_disk() != kUuid);
    CHECK(pending_requests() == 1);
}

TEST_CASE_METHOD(DeletionFixture, "Nothing changes when the deletion request cannot be saved",
                 "[telemetry][deletion]") {
    tm.set_enabled(true);
    tm.record_session();
    const fs::path file = temp_dir() / "state" / "telemetry_deletion.json";
    write_file("state/telemetry_deletion.json", "{half a requ");
    fs::permissions(file, fs::perms::none);
    // Root reads a file whatever its mode says.
    if (geteuid() != 0) {
        CHECK_FALSE(tm.request_data_deletion());
    }
    fs::permissions(file, fs::perms::owner_all);
    fs::remove(file);
    fs::create_directories(file);

    CHECK_FALSE(tm.request_data_deletion());

    CHECK(tm.is_enabled());
    CHECK(tm.queue_size() == 1);
    CHECK(uuid_on_disk() == kUuid);
    CHECK(bodies.empty());

    // A damaged file is kept under another name, never written over.
    fs::remove_all(file);
    write_file("state/telemetry_deletion.json", "{half a requ");
    REQUIRE(tm.request_data_deletion());
    bool kept = false;
    for (const auto& entry : fs::directory_iterator(temp_dir() / "state")) {
        const std::string name = entry.path().filename().string();
        kept = kept || (name.rfind("telemetry_deletion.json.unreadable-", 0) == 0 &&
                        read_file("state/" + name) == "{half a requ");
    }
    CHECK(kept);
}

TEST_CASE_METHOD(DeletionFixture, "A batch already being sent puts nothing back after a deletion",
                 "[telemetry][deletion]") {
    std::promise<void> posting;
    std::promise<void> answer;
    auto answered = answer.get_future().share();
    TelemetryManagerTestAccess::set_transport(
        tm, [&posting, answered](const std::string& url, const std::string&, int) {
            if (url == TelemetryManager::kDeletionUrl) {
                return std::pair<int, std::string>{0, ""};
            }
            posting.set_value();
            answered.wait();
            return std::pair<int, std::string>{200, ""};
        });
    tm.set_enabled(true);
    tm.record_session();
    tm.try_send(true);
    posting.get_future().wait();

    REQUIRE(tm.request_data_deletion());
    tm.set_enabled(true);
    tm.record_session();
    answer.set_value();
    TelemetryManagerTestAccess::join_send_thread(tm);

    // The event recorded since is still here: the old send removed nothing.
    REQUIRE(tm.queue_size() == 1);
    CHECK(tm.get_queue_snapshot()[0]["device_id"] != kDeviceId);
}
