// SPDX-License-Identifier: GPL-3.0-or-later

// Delete My Data: the saved requests, the local clearing and the send.
//
// Everything here runs on the main thread except the POST itself, whose result
// comes back through the update queue.

#include "config.h"
#include "core/file_io.h"
#include "core/update_queue.h"
#include "helix_thread.h"
#include "json_utils.h"
#include "runtime_config.h"
#include "system/device_identity.h"
#include "system/ingest_client.h"
#include "system/sha256_util.h"
#include "system/telemetry_manager.h"
#include "system/usage_history.h"
#include "telemetry_manager_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>

#include "hv/json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace helix::telemetry_manager_detail;

namespace {

/// Unix time of the last request the server accepted, in settings.json.
constexpr const char* kAcceptedAtKey = "/telemetry_deletion_requested_at";

/// How long after startup the first retry runs, then the period of the timer.
constexpr uint32_t kFirstRetryMs = 30 * 1000;
constexpr uint32_t kRetryTickMs = 60 * 60 * 1000;
constexpr int kMaxRetryHours = 24;
constexpr int kPostTimeoutSec = 15;

} // namespace

std::string TelemetryManager::deletion_path() const {
    // A --test run shares the config directory with real runs, which must never
    // send what it wrote.
    const RuntimeConfig* rc = get_runtime_config();
    const bool test_mode = rc != nullptr && rc->is_test_mode();
    return config_dir_ + (test_mode ? "/telemetry_deletion_test.json" : "/telemetry_deletion.json");
}

nlohmann::json TelemetryManager::read_deletions() const {
    json requests = json::array();
    const auto text = helix::text_io::read_file(deletion_path());
    if (!text) {
        return requests;
    }
    const json stored = json::parse(*text, nullptr, false);
    const json* list = helix::json_util::find_array(stored, "requests");
    if (list == nullptr) {
        return requests;
    }
    for (const auto& request : *list) {
        if (!helix::json_util::safe_string(request, "uuid_hash").empty() &&
            !helix::json_util::safe_string(request, "salt").empty()) {
            requests.push_back(request);
        }
    }
    return requests;
}

bool TelemetryManager::write_deletions(const nlohmann::json& requests) const {
    const std::string path = deletion_path();
    if (requests.empty()) {
        std::error_code ec;
        fs::remove(path, ec);
        return !ec;
    }
    json document;
    document["requests"] = requests;
    return helix::text_io::write_file_atomic(path, helix::json_util::safe_dump(document, 2),
                                             helix::text_io::Durability::Fsync);
}

bool TelemetryManager::request_data_deletion() {
    if (!initialized_.load() || shutting_down_.load()) {
        return false;
    }

    std::string uuid_hash;
    std::string salt;
    {
        std::lock_guard<std::mutex> lock(identity_mutex_);
        uuid_hash = helix::sha256_hex(device_uuid_);
        salt = device_salt_;
    }

    json requests = read_deletions();
    const bool known = std::any_of(requests.begin(), requests.end(), [&](const json& r) {
        return helix::json_util::safe_string(r, "uuid_hash") == uuid_hash &&
               helix::json_util::safe_string(r, "salt") == salt;
    });
    if (!known) {
        json request;
        request["uuid_hash"] = uuid_hash;
        request["salt"] = salt;
        request["requested_at"] = wall_now_sec();
        requests.push_back(std::move(request));
    }
    if (!write_deletions(requests)) {
        spdlog::error("[TelemetryManager] Could not save the deletion request; nothing changed");
        return false;
    }

    finish_deletion_locally();
    spdlog::info("[TelemetryManager] Data deletion requested");
    deletion_backoff_hours_ = 0;
    send_next_deletion();
    return true;
}

void TelemetryManager::finish_deletion_locally() {
    set_enabled(false);

    std::pair<std::string, std::string> old_identity;
    {
        std::lock_guard<std::mutex> lock(identity_mutex_);
        old_identity = {device_uuid_, device_salt_};
    }
    {
        // Before the queue is cleared, so an event another thread is building
        // with the old id cannot land behind the clear.
        const std::string old_id = hash_device_id(old_identity.first, old_identity.second);
        std::lock_guard<std::mutex> lock(mutex_);
        retired_ids_.push_back(old_id);
    }
    clear_all_data();
    discard_usage_counts(tracker_now());
    save_queue();
    std::error_code ec;
    fs::remove(fs::path(config_dir_) / kAccumulatorFile, ec);

    // A copy of the old identity left where identities used to live.
    const std::string legacy = config_dir_ + "/" + helix::telemetry::kDeviceIdentityFile;
    if (legacy != get_device_id_path() && read_device_identity(legacy) == old_identity) {
        fs::remove(legacy, ec);
    }

    json data;
    {
        std::lock_guard<std::mutex> lock(identity_mutex_);
        device_uuid_ = generate_uuid_v4();
        device_salt_ = generate_uuid_v4();
        data["uuid"] = device_uuid_;
        data["salt"] = device_salt_;
    }
    if (!helix::text_io::write_file_atomic(get_device_id_path(),
                                           helix::json_util::safe_dump(data, 2),
                                           helix::text_io::Durability::Fsync)) {
        // The old identity is still on disk, so the next start repeats this and
        // the request is held until it has.
        spdlog::error("[TelemetryManager] Could not save the new device identity");
    }
}

void TelemetryManager::resume_unfinished_deletion() {
    const json requests = read_deletions();
    if (requests.empty()) {
        return;
    }
    std::string uuid_hash;
    std::string salt;
    {
        std::lock_guard<std::mutex> lock(identity_mutex_);
        uuid_hash = helix::sha256_hex(device_uuid_);
        salt = device_salt_;
    }
    for (const auto& request : requests) {
        if (helix::json_util::safe_string(request, "uuid_hash") == uuid_hash &&
            helix::json_util::safe_string(request, "salt") == salt) {
            spdlog::info("[TelemetryManager] Finishing an interrupted data deletion");
            finish_deletion_locally();
            return;
        }
    }
}

void TelemetryManager::send_next_deletion() {
    if (deletion_sending_ || !initialized_.load() || shutting_down_.load()) {
        return;
    }
    const char* override_url = std::getenv("HELIX_DELETION_URL");
    // The same rule that keeps a mock printer's events off the server.
    if (override_url == nullptr && mock_printer_in_use()) {
        return;
    }
    const std::string url = override_url != nullptr ? override_url : kDeletionUrl;

    // Only a request whose identity the device no longer holds: until then the
    // local clearing is not complete on disk.
    const auto stored = read_device_identity(get_device_id_path());
    json request;
    for (const auto& candidate : read_deletions()) {
        const bool still_ours = stored &&
                                helix::sha256_hex(stored->first) ==
                                    helix::json_util::safe_string(candidate, "uuid_hash") &&
                                stored->second == helix::json_util::safe_string(candidate, "salt");
        if (!still_ours) {
            request = candidate;
            break;
        }
    }
    if (request.is_null()) {
        return;
    }

    const std::string uuid_hash = helix::json_util::safe_string(request, "uuid_hash");
    const std::string salt = helix::json_util::safe_string(request, "salt");
    json body;
    body["uuid_hash"] = uuid_hash;
    body["salt"] = salt;

    if (deletion_thread_.joinable()) {
        deletion_thread_.join();
    }
    deletion_sending_ = true;
    deletion_attempted_at_ = tracker_now();
    try {
        deletion_thread_ = helix::make_thread(
            [this, post = post_, url, body = helix::json_util::safe_dump(body), uuid_hash, salt]() {
                int status = 0;
                // As for events: no HTTPS without a CA store to verify against.
                if (url.rfind("https://", 0) != 0 || helix::ingest::transport_available()) {
                    status = post(url, body, kPostTimeoutSec).first;
                }
                if (shutting_down_.load()) {
                    return;
                }
                helix::ui::queue_update(
                    "TelemetryManager::deletion_result", [uuid_hash, salt, status]() {
                        TelemetryManager::instance().on_deletion_result(uuid_hash, salt, status);
                    });
            });
    } catch (const std::system_error& e) {
        deletion_sending_ = false;
        spdlog::error("[TelemetryManager] Failed to spawn deletion thread: {}", e.what());
    }
}

void TelemetryManager::on_deletion_result(const std::string& uuid_hash, const std::string& salt,
                                          int status) {
    deletion_sending_ = false;
    if (!initialized_.load() || shutting_down_.load()) {
        return;
    }

    json requests = read_deletions();
    const auto it = std::find_if(requests.begin(), requests.end(), [&](const json& r) {
        return helix::json_util::safe_string(r, "uuid_hash") == uuid_hash &&
               helix::json_util::safe_string(r, "salt") == salt;
    });
    if (it != requests.end()) {
        json request = *it;
        requests.erase(it);
        if (status == 202) {
            // The date is saved before the request goes, so the screen never
            // loses track of it.
            auto* cfg = helix::Config::get_instance();
            cfg->set<int64_t>(kAcceptedAtKey,
                              helix::json_util::safe_int64(request, "requested_at", 0));
            cfg->save();
            write_deletions(requests);
            deletion_backoff_hours_ = 0;
            spdlog::info("[TelemetryManager] Deletion request accepted");
            send_next_deletion();
        } else {
            // To the back, so one the server keeps refusing holds up no other.
            requests.push_back(std::move(request));
            write_deletions(requests);
            deletion_backoff_hours_ = std::clamp(deletion_backoff_hours_ * 2, 1, kMaxRetryHours);
            spdlog::warn("[TelemetryManager] Deletion request not accepted (HTTP {}), retrying "
                         "in {} h",
                         status, deletion_backoff_hours_);
        }
    }
    if (deletion_listener_) {
        deletion_listener_();
    }
}

TelemetryManager::DeletionStatus TelemetryManager::deletion_status() const {
    DeletionStatus result;
    if (!initialized_.load()) {
        return result;
    }
    result.waiting = !read_deletions().empty();
    result.accepted_at = helix::Config::get_instance()->get<int64_t>(kAcceptedAtKey, 0);
    return result;
}

void TelemetryManager::set_deletion_listener(std::function<void()> listener) {
    deletion_listener_ = std::move(listener);
}

void TelemetryManager::start_deletion_retries() {
    if (deletion_timer_ || !initialized_.load()) {
        return;
    }
    deletion_timer_ = lv_timer_create(
        [](lv_timer_t* timer) {
            lv_timer_set_period(timer, kRetryTickMs);
            static_cast<TelemetryManager*>(lv_timer_get_user_data(timer))->on_deletion_timer();
        },
        kFirstRetryMs, this);
}

void TelemetryManager::on_deletion_timer() {
    // The minute of slack keeps a tick that arrives a moment early from waiting
    // a whole period more.
    const auto wait = std::chrono::hours{deletion_backoff_hours_} - std::chrono::minutes{1};
    if (deletion_backoff_hours_ > 0 && tracker_now() - deletion_attempted_at_ < wait) {
        return;
    }
    send_next_deletion();
}
