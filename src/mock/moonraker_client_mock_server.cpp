// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_io.h"
#include "core/http_executor.h"
#include "env_knobs.h"
#include "json_utils.h"
#include "mock/moonraker_client_mock_impl.h"
#include "mock_disk_usage.h"
#include "moonraker_client_mock_internal.h"
#include "pa_calibration.h"
#include "printer_discovery.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

/// Moonraker lists `spoolman` in server.info only when the component is
/// configured. Reporting it on the WIRE — rather than short-circuiting the
/// capability flag after discovery — is what lets the real discovery sequence's
/// spoolman branch be exercised at all.
nlohmann::json mock_server_components(bool with_spoolman) {
    nlohmann::json comps = nlohmann::json::array({"file_manager", "database", "machine", "history",
                                                  "announcements", "job_queue", "update_manager"});
    if (with_spoolman) {
        comps.push_back("spoolman");
    }
    return comps;
}

// The companion_status relay's timing, as helix_companion.py has it.
constexpr double kCompanionRebroadcastS = 10.0;
constexpr double kCompanionMaxAgeS = 60.0;

// Why `status` is not a v1 message the plugin accepts, or "" when it is:
// validate_status() in helix_companion.py, which answers the first with a 400.
std::string companion_status_problem(const json& status) {
    constexpr size_t kMaxStatusBytes = 2048;
    if (!status.is_object()) {
        return "status must be an object";
    }
    const json* version = helix::json_util::find_member(status, "version");
    if (version == nullptr || !version->is_number_integer() || *version != 1) {
        return "unsupported status version";
    }
    struct Field {
        const char* key;
        bool nullable;
        enum { Int, Percent, String } kind;
    };
    static constexpr Field kFields[] = {
        {"phase", true, Field::String},
        {"phase_progress", false, Field::Percent},
        {"phase_message", false, Field::String},
        {"preprint_remaining_s", true, Field::Int},
        {"progress", false, Field::Percent},
        {"eta_s", true, Field::Int},
        {"layer", true, Field::Int},
        {"layers", true, Field::Int},
    };
    if (status.size() != std::size(kFields) + 1) {
        return "status keys must be exactly the v1 keys";
    }
    for (const Field& f : kFields) {
        const json* value = helix::json_util::find_member(status, f.key);
        if (value == nullptr) {
            return "status keys must be exactly the v1 keys";
        }
        if (value->is_null()) {
            if (!f.nullable) {
                return std::string(f.key) + " must not be null";
            }
            continue;
        }
        const bool ok = f.kind == Field::String
                            ? value->is_string()
                            : value->is_number_integer() &&
                                  (f.kind == Field::Int || (*value >= 0 && *value <= 100));
        if (!ok) {
            return std::string(f.key) + " has the wrong type or range";
        }
    }
    if (helix::json_util::safe_dump(status).size() > kMaxStatusBytes) {
        return "status too large";
    }
    return "";
}

double steady_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

namespace mock_internal {

namespace {

/// Splits "a.b.c" into segments; a dotless key yields one segment.
std::vector<std::string> split_key(const std::string& key) {
    std::vector<std::string> segments;
    size_t start = 0;
    while (true) {
        const size_t dot = key.find('.', start);
        segments.push_back(
            key.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    return segments;
}

/// The record at a dotted key, or null when the namespace, any intermediate
/// record, or the final member is absent.
json* find_db_value(json& db, const std::string& ns, const std::string& key) {
    auto* ns_it = helix::json_util::find_object(db, ns);
    if (ns_it == nullptr) {
        return nullptr;
    }
    json* node = ns_it;
    for (const auto& segment : split_key(key)) {
        auto member = node->find(segment);
        if (member == node->end()) {
            return nullptr;
        }
        node = &member.value();
    }
    return node;
}

/// Writes @p value at a dotted key the way Moonraker's post_item does: "a.b"
/// writes member b of record a, creating a when absent.
void store_db_value(json& db, const std::string& ns, const std::string& key, const json& value) {
    const std::vector<std::string> segments = split_key(key);
    json& root = db[ns];
    if (!root.is_object()) {
        root = json::object();
    }
    json* node = &root;
    for (size_t i = 0; i + 1 < segments.size(); ++i) {
        if (!node->contains(segments[i]) || !(*node)[segments[i]].is_object()) {
            (*node)[segments[i]] = json::object();
        }
        node = &(*node)[segments[i]];
    }
    (*node)[segments.back()] = value;
}

/// Moonraker's database raises ServerError(..., 404), which its JSON-RPC layer
/// sends as code -32601 with the message kept.
MoonrakerError db_not_found(const std::string& method, const std::string& what) {
    return MoonrakerError::from_json_rpc({{"code", -32601}, {"message", what + " not found"}},
                                         method);
}

/// Moonraker's answer for a method it has not registered, as when the
/// spoolman component is not configured.
MoonrakerError method_not_found(const std::string& method) {
    return MoonrakerError::from_json_rpc({{"code", -32601}, {"message", "Method not found"}},
                                         method);
}

} // namespace

void register_server_handlers(std::unordered_map<std::string, MethodHandler>& registry) {
    // The openams [openams_spoolman] component's endpoints, present only when
    // a test loads the component (set_openams_spoolman).
    const auto absent = [](const std::string& method,
                           const helix::SharedCallback<void(const MoonrakerError&)>& error_cb) {
        if (error_cb) {
            MoonrakerError err;
            err.code = -32601;
            err.message = "Method not found";
            err.method = method;
            error_cb(err);
        }
    };
    registry["server.openams_spoolman.status"] =
        [absent](MoonrakerClientMock* self, const json& /*params*/,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        if (!self->impl().openams_spoolman()) {
            absent("server.openams_spoolman.status", error_cb);
            return true;
        }
        if (success_cb) {
            success_cb(
                json{{"jsonrpc", "2.0"}, {"result", self->impl().openams_spoolman_status()}});
        }
        return true;
    };
    registry["server.openams_spoolman.edit"] =
        [absent](MoonrakerClientMock* self, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        if (!self->impl().openams_spoolman()) {
            absent("server.openams_spoolman.edit", error_cb);
            return true;
        }
        self->impl().record_openams_spoolman_edit(params);
        if (success_cb) {
            success_cb(
                json{{"jsonrpc", "2.0"},
                     {"result", {{"spool_id", 1}, {"created", false}, {"bay", json::object()}}}});
        }
        return true;
    };

    // server.config - Moonraker's own configuration.
    // https://moonraker.readthedocs.io/en/latest/web_api/#get-server-configuration
    // job_queue.automatic_transition defaults to false the way Moonraker's
    // does; HELIX_MOCK_JOB_QUEUE_AUTOMATIC_TRANSITION=1 flips it so the
    // true-branch UI behaviour is reachable in a --test run.
    registry["server.config"] =
        []([[maybe_unused]] MoonrakerClientMock* self, [[maybe_unused]] const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           [[maybe_unused]] helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const bool automatic_transition =
            helix::env_flag("HELIX_MOCK_JOB_QUEUE_AUTOMATIC_TRANSITION");

        json response = {{"jsonrpc", "2.0"},
                         {"result",
                          {{"config",
                            {{"job_queue", {{"automatic_transition", automatic_transition}}},
                             {"power printer_psu", {{"bound_services", {"klipper"}}}}}}}}};

        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // server.database.get_item - read one key from the mock database, or the
    // whole namespace when no key is given. A missing key or namespace answers
    // the JSON-RPC 404 the real server does, which is the signal callers treat
    // as "nothing stored yet".
    registry["server.database.get_item"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const auto ns_field = helix::json_util::read_field<std::string>(params, "namespace");
        const json* key_field = helix::json_util::find_member(params, "key");
        if (!ns_field || (key_field && !key_field->is_string())) {
            if (error_cb) {
                error_cb(MoonrakerError::validation_error("server.database.get_item",
                                                          "get_item: 'namespace' is required"));
            }
            return true;
        }
        std::string ns = *ns_field;
        json& db = self->impl().mock_db();
        if (!key_field) {
            auto ns_it = db.find(ns);
            if (ns_it == db.end()) {
                if (error_cb) {
                    error_cb(db_not_found("server.database.get_item", "Namespace " + ns));
                }
                return true;
            }
            if (success_cb) {
                success_cb(
                    json{{"result", {{"namespace", ns}, {"key", nullptr}, {"value", *ns_it}}}});
            }
            return true;
        }
        std::string key = key_field->get<std::string>();
        json* value = find_db_value(db, ns, key);
        if (value == nullptr) {
            if (error_cb) {
                error_cb(db_not_found("server.database.get_item",
                                      "Key '" + key + "' in namespace '" + ns + "'"));
            }
            return true;
        }
        if (success_cb) {
            success_cb(json{{"result", {{"namespace", ns}, {"key", key}, {"value", *value}}}});
        }
        return true;
    };

    // server.database.post_item - write one key to the mock database.
    registry["server.database.post_item"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const auto ns_field = helix::json_util::read_field<std::string>(params, "namespace");
        const auto key_field = helix::json_util::read_field<std::string>(params, "key");
        const json* value = helix::json_util::find_member(params, "value");
        if (!ns_field || !key_field || !value) {
            if (error_cb) {
                error_cb(MoonrakerError::validation_error(
                    "server.database.post_item",
                    "post_item: 'namespace', 'key' and 'value' are required"));
            }
            return true;
        }
        const std::string& ns = *ns_field;
        const std::string& key = *key_field;
        store_db_value(self->impl().mock_db(), ns, key, *value);
        spdlog::debug("[MoonrakerClientMock] database post_item: {}/{}", ns, key);
        if (success_cb) {
            success_cb(json{{"result", {{"namespace", ns}, {"key", key}, {"value", *value}}}});
        }
        return true;
    };

    // server.database.delete_item - delete one (possibly dotted) key from the
    // mock database. A missing key answers the JSON-RPC 404 the real server
    // does, which MoonrakerAPI::database_delete_item normalizes to success —
    // leaving this unregistered would freeze any caller waiting on either
    // callback, because unimplemented methods invoke neither.
    registry["server.database.delete_item"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const auto ns_field = helix::json_util::read_field<std::string>(params, "namespace");
        const auto key_field = helix::json_util::read_field<std::string>(params, "key");
        if (!ns_field || !key_field) {
            if (error_cb) {
                error_cb(MoonrakerError::validation_error(
                    "server.database.delete_item",
                    "delete_item: 'namespace' and 'key' are required"));
            }
            return true;
        }
        std::string ns = *ns_field;
        std::string key = *key_field;
        const std::vector<std::string> segments = split_key(key);
        // The PARENT record is what erases the child: the namespace object for
        // a dotless key, the intermediate record for a dotted one.
        json& db = self->impl().mock_db();
        json* parent = nullptr;
        if (segments.size() > 1) {
            parent = find_db_value(db, ns, key.substr(0, key.rfind('.')));
        } else {
            if (auto* ns_obj = helix::json_util::find_object(db, ns)) {
                parent = ns_obj;
            }
        }
        if (parent == nullptr || parent->find(segments.back()) == parent->end()) {
            if (error_cb) {
                error_cb(db_not_found("server.database.delete_item",
                                      "Key '" + key + "' in namespace '" + ns + "'"));
            }
            return true;
        }
        parent->erase(segments.back());
        spdlog::debug("[MoonrakerClientMock] database delete_item: {}/{}", ns, key);
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", json::object()}});
        }
        return true;
    };
    // server.connection.identify - Identify client to Moonraker for notifications
    // https://moonraker.readthedocs.io/en/latest/web_api/#identify-connection
    registry["server.connection.identify"] =
        [](MoonrakerClientMock* /*self*/, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        // HELIX_MOCK_FORCE_LOGINS=1: a Moonraker with force_logins, refusing a client
        // that brought no credential it accepts.
        if (helix::env_flag("HELIX_MOCK_FORCE_LOGINS")) {
            if (error_cb) {
                MoonrakerError err;
                err.type = MoonrakerErrorType::JSON_RPC_ERROR;
                err.code = 401;
                err.message = "Unauthorized";
                err.method = "server.connection.identify";
                error_cb(err);
            }
            return true;
        }
        // Log the identification for debugging
        std::string client_name = params.value("client_name", "unknown");
        std::string version = params.value("version", "unknown");
        std::string type = params.value("type", "unknown");

        spdlog::debug("[MoonrakerClientMock] server.connection.identify: {} v{} ({})", client_name,
                      version, type);

        // Return a successful response with mock connection_id
        // This matches the real Moonraker response format
        static std::atomic<int> connection_counter{1000};
        json response = {{"jsonrpc", "2.0"},
                         {"result", {{"connection_id", connection_counter.fetch_add(1)}}}};

        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // server.spoolman.status - Spoolman connectivity, queried by the real
    // discovery sequence whenever the component appears in server.info.
    registry["server.spoolman.status"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        const int active = self->impl().spoolman_mock().get_mock_active_spool_id();
        json response = {{"jsonrpc", "2.0"},
                         {"result",
                          {{"spoolman_connected", self->impl().is_mock_spoolman_enabled()},
                           {"pending_reports", json::array()},
                           {"spool_id", active > 0 ? json(active) : json(nullptr)}}}};
        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // server.spoolman.post_spool_id - set the active spool.
    registry["server.spoolman.post_spool_id"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        if (!self->impl().is_mock_spoolman_enabled()) {
            if (error_cb) {
                error_cb(method_not_found("server.spoolman.post_spool_id"));
            }
            return true;
        }
        const int id = helix::json_util::read_integer_field(params, "spool_id").value_or(0);
        self->impl().spoolman_mock().set_active_spool_id(id);
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"},
                            {"result", {{"spool_id", id > 0 ? json(id) : json(nullptr)}}}});
        }
        return true;
    };

    // server.spoolman.proxy - Spoolman's REST API, answered by the mock
    // Spoolman server with the JSON Spoolman returns.
    registry["server.spoolman.proxy"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        if (!self->impl().is_mock_spoolman_enabled()) {
            if (error_cb) {
                error_cb(method_not_found("server.spoolman.proxy"));
            }
            return true;
        }
        json result;
        MoonrakerError err;
        const bool ok = self->impl().spoolman_mock().proxy(params, result, err);
        const int latency_ms = self->impl().spoolman_mock().external_search_latency_ms();
        const std::string path = helix::json_util::safe_string(params, "path");
        if (path == "/v1/info" && self->impl().spoolman_mock().hold_info) {
            self->impl().spoolman_mock().held_info.push_back(
                [ok, result, err, success_cb, error_cb]() {
                    if (!ok) {
                        if (error_cb) {
                            error_cb(err);
                        }
                    } else if (success_cb) {
                        success_cb(json{{"jsonrpc", "2.0"}, {"result", result}});
                    }
                });
            return true;
        }
        if (latency_ms > 0 && path.rfind("/v1/external/filament/search", 0) == 0) {
            // Answer from a worker thread after the delay, as a real response
            // arrives on the WebSocket thread.
            helix::http::HttpExecutor::fast().submit(
                [ok, latency_ms, result = std::move(result), err, success_cb, error_cb]() mutable {
                    std::this_thread::sleep_for(std::chrono::milliseconds(latency_ms));
                    if (!ok) {
                        if (error_cb) {
                            error_cb(err);
                        }
                    } else if (success_cb) {
                        success_cb(json{{"jsonrpc", "2.0"}, {"result", std::move(result)}});
                    }
                });
            return true;
        }
        if (!ok) {
            if (error_cb) {
                error_cb(err);
            }
            return true;
        }
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", std::move(result)}});
        }
        return true;
    };

    // server.webcams.list - HELIX_MOCK_WEBCAMS, or one unnamed MJPEG feed
    registry["server.webcams.list"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        json webcams = json::array();
        for (const auto& cam : self->impl().mock_webcams()) {
            webcams.push_back({{"name", cam.name},
                               {"service", cam.service},
                               {"stream_url", cam.stream_url},
                               {"snapshot_url", cam.snapshot_url},
                               {"enabled", true}});
        }
        if (webcams.empty()) {
            webcams.push_back({{"name", ""},
                               {"service", "mjpegstreamer"},
                               {"stream_url", "/webcam/?action=stream"},
                               {"snapshot_url", "/webcam/?action=snapshot"},
                               {"enabled", true}});
        }
        {
            auto& posted = self->impl().posted_webcams();
            std::lock_guard<std::mutex> lock(posted.mutex);
            for (const auto& item : posted.items) {
                webcams.push_back(item);
            }
        }
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", {{"webcams", webcams}}}});
        }
        return true;
    };

    // server.webcams.post_item / delete_item, keyed as Moonraker keys them: by uid when
    // the request carries one (404 when no entry has it), else by name.
    auto webcam_str = [](const json& j, const char* key) {
        return helix::json_util::read_field<std::string>(j, key).value_or(std::string());
    };
    auto find_webcam = [webcam_str](std::vector<json>& items, const json& params) {
        const std::string uid = webcam_str(params, "uid");
        const char* key = uid.empty() ? "name" : "uid";
        const std::string want = uid.empty() ? webcam_str(params, "name") : uid;
        return std::find_if(items.begin(), items.end(),
                            [&](const json& e) { return webcam_str(e, key) == want; });
    };
    // Moonraker's JSON-RPC layer reports its 404 as -32601 with the message kept.
    auto not_found = [](const helix::SharedCallback<void(const MoonrakerError&)>& error_cb,
                        const char* method) {
        if (error_cb) {
            MoonrakerError err;
            err.type = MoonrakerErrorType::JSON_RPC_ERROR;
            err.code = -32601;
            err.message = "Webcam not found";
            err.method = method;
            error_cb(err);
        }
        return true;
    };
    registry["server.webcams.post_item"] =
        [find_webcam,
         not_found](MoonrakerClientMock* self, const json& params,
                    helix::SharedCallback<void(const json&)> success_cb,
                    helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        json stored;
        {
            auto& posted = self->impl().posted_webcams();
            std::lock_guard<std::mutex> lock(posted.mutex);
            auto& items = posted.items;
            auto it = find_webcam(items, params);
            if (it == items.end()) {
                if (params.contains("uid")) {
                    return not_found(error_cb, "server.webcams.post_item");
                }
                json item = params;
                const json* enabled = helix::json_util::find_member(params, "enabled");
                item["enabled"] = enabled ? *enabled : json(true);
                item["uid"] = "mock-webcam-" + std::to_string(++posted.next_uid);
                items.push_back(item);
                stored = item;
            } else {
                for (const auto& [key, value] : params.items()) {
                    if (key != "uid") {
                        (*it)[key] = value;
                    }
                }
                stored = *it;
            }
        }
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", {{"webcam", stored}}}});
        }
        return true;
    };
    registry["server.webcams.delete_item"] =
        [find_webcam,
         not_found](MoonrakerClientMock* self, const json& params,
                    helix::SharedCallback<void(const json&)> success_cb,
                    helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        json removed;
        {
            auto& posted = self->impl().posted_webcams();
            std::lock_guard<std::mutex> lock(posted.mutex);
            auto& items = posted.items;
            auto it = find_webcam(items, params);
            if (it == items.end()) {
                return not_found(error_cb, "server.webcams.delete_item");
            }
            removed = *it;
            items.erase(it);
        }
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", {{"webcam", removed}}}});
        }
        return true;
    };

    // machine.device_power.devices - four devices, none with MOCK_EMPTY_POWER
    registry["machine.device_power.devices"] =
        [](MoonrakerClientMock* /*self*/, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        json devices = json::array();
        if (!helix::env_flag("MOCK_EMPTY_POWER")) {
            auto device = [](const char* name, const char* type, const char* status, bool locked) {
                return json{{"device", name},
                            {"type", type},
                            {"status", status},
                            {"locked_while_printing", locked}};
            };
            devices = {device("printer_psu", "gpio", "on", false),
                       device("chamber_light", "klipper_device", "on", true),
                       device("exhaust_fan", "klipper_device", "off", false),
                       device("led_strip", "gpio", "on", false)};
        }
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", {{"devices", devices}}}});
        }
        return true;
    };

    // server.helix.status - HelixPrint plugin presence.
    // Absent by default, which is the state a fresh printer is in and the one
    // the Advanced panel's Install row is bound to. HELIX_MOCK_HELIX_PLUGIN=1
    // reports it installed, =disabled installed with `enabled: False`. Leaving
    // this method unregistered is not the same
    // thing: an unimplemented method invokes NEITHER callback, so the plugin
    // subject stays at its -1 unknown and every surface gated on it is
    // unreachable in a mock run.
    registry["server.helix.status"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const char* mode = std::getenv("HELIX_MOCK_HELIX_PLUGIN");
        const bool disabled = mode && std::string(mode) == "disabled";
        const bool installed = disabled || helix::env_flag("HELIX_MOCK_HELIX_PLUGIN");
        if (!installed) {
            // Moonraker answers an unknown endpoint with a JSON-RPC error, and
            // that error is what tells the app the plugin is absent rather than
            // merely unprobed.
            if (error_cb) {
                error_cb(MoonrakerError::unknown("Method not found", "server.helix.status"));
            }
            return true;
        }
        // HELIX_MOCK_HELIX_PLUGIN_LINK_DIR names the plugin's link directory
        // (`symlink_dir`), as a plugin installed on a printer whose Klipper
        // skips dot-directories reports a visible one.
        const char* link_dir = std::getenv("HELIX_MOCK_HELIX_PLUGIN_LINK_DIR");
        // The features map in the plugin's status shape (api 2). convert_3mf
        // owns its switch; a plugin set to enabled: False starts no converter,
        // so it reports the feature unavailable, as the real plugin does.
        json convert_3mf = {{"version", 1},
                            {"available", !disabled},
                            {"enabled", !disabled},
                            {"reason", disabled ? json("plugin_disabled") : json(nullptr)}};
        json response = {{"jsonrpc", "2.0"},
                         {"result",
                          {{"enabled", !disabled},
                           {"version", "1.0.1"},
                           {"symlink_dir", link_dir && *link_dir ? link_dir : ".helix_print"},
                           {"api", 2},
                           {"features", {{"convert_3mf", convert_3mf}}}}}};
        response["result"]["features"]["event_journal"] = convert_3mf;
        if (json plr = self->impl().mock_plr_feature_entry(); !disabled && !plr.is_null()) {
            response["result"]["features"]["plr"] = std::move(plr);
        }
        if (!disabled) {
            // print_hooks acts on prints, so it is off until opted into, as
            // the plugin reads it: helix-screen/plugin_features.print_hooks.
            // HELIX_MOCK_PRINT_HOOKS=unavailable reports it unable to run, as a
            // plugin whose hooks module failed to load does.
            const char* hooks_mode = std::getenv("HELIX_MOCK_PRINT_HOOKS");
            const bool hooks_unavailable = hooks_mode && std::string(hooks_mode) == "unavailable";
            const json opt_in =
                self->impl().mock_db_get("helix-screen", "plugin_features.print_hooks");
            response["result"]["features"]["print_hooks"] = {
                {"version", 1},
                {"available", !hooks_unavailable},
                {"enabled", !hooks_unavailable && opt_in.is_boolean() && opt_in.get<bool>()},
                {"reason", hooks_unavailable ? json("load_failed") : json(nullptr)}};
            // Automatic storage cleanup acts on files, so it is off until opted into.
            const json auto_cleanup =
                self->impl().mock_db_get("helix-screen", "plugin_features.storage_auto_cleanup");
            response["result"]["features"]["storage_auto_cleanup"] = {
                {"version", 1},
                {"available", true},
                {"enabled", auto_cleanup.is_boolean() && auto_cleanup.get<bool>()},
                {"reason", nullptr}};
            // filament_accounting is on unless opted out, as the plugin reads
            // helix-screen/plugin_features.
            const json filament_opt_in =
                self->impl().mock_db_get("helix-screen", "plugin_features.filament_accounting");
            response["result"]["features"]["filament_accounting"] = {
                {"version", 1},
                {"available", true},
                {"enabled", !filament_opt_in.is_boolean() || filament_opt_in.get<bool>()},
                {"reason", nullptr}};
            // photos only observes, so it is on unless opted out.
            const json photos_opt_in =
                self->impl().mock_db_get("helix-screen", "plugin_features.photos");
            // HELIX_MOCK_PHOTOS=unavailable reports it unable to reach the camera.
            const char* photos_mode = std::getenv("HELIX_MOCK_PHOTOS");
            const bool photos_unavailable =
                photos_mode && std::string(photos_mode) == "unavailable";
            response["result"]["features"]["photos"] = {
                {"version", 1},
                {"available", !photos_unavailable},
                {"enabled", !photos_unavailable &&
                                !(photos_opt_in.is_boolean() && !photos_opt_in.get<bool>())},
                {"reason", photos_unavailable
                               ? json("snapshot_unreachable: /webcam/?action=snapshot")
                               : json(nullptr)}};
            // fit_check_blocks_autostart acts on prints the same way: off until
            // opted into.
            const json fit_opt_in = self->impl().mock_db_get(
                "helix-screen", "plugin_features.fit_check_blocks_autostart");
            response["result"]["features"]["fit_check_blocks_autostart"] = {
                {"version", 1},
                {"available", true},
                {"enabled", fit_opt_in.is_boolean() && fit_opt_in.get<bool>()},
                {"reason", nullptr}};
            // pa_gauge heats and moves, so it is off until opted into, and the
            // plugin only offers it on a printer with a nozzle force sensor.
            const json gauge_opt_in = self->mock_db_get("helix-screen", "plugin_features.pa_gauge");
            const bool has_sensor = helix::pacal::can_add_measuring(self->hardware());
            response["result"]["features"]["pa_gauge"] = {
                {"version", 1},
                {"available", has_sensor},
                {"enabled", has_sensor && gauge_opt_in.is_boolean() && gauge_opt_in.get<bool>()},
                {"reason", has_sensor ? json(nullptr) : json("no_force_sensor")}};
            // lane_pa changes the K a print runs with, so it is off until opted into.
            const json lane_opt_in = self->mock_db_get("helix-screen", "plugin_features.lane_pa");
            response["result"]["features"]["lane_pa"] = {
                {"version", 1},
                {"available", true},
                {"enabled", lane_opt_in.is_boolean() && lane_opt_in.get<bool>()},
                {"reason", nullptr}};
            response["result"]["features"]["klipper_companions"] = {
                {"version", 1}, {"available", true}, {"enabled", true}, {"reason", nullptr}};
            // A companion's include repair edited Klipper's SAVE_CONFIG block.
            if (const char* repaired = std::getenv("HELIX_MOCK_COMPANION_RESTART");
                repaired != nullptr && repaired[0] == '1') {
                response["result"]["features"]["klipper_companions"]["companions"] = {
                    {"helix_pa_gauge",
                     {{"installed", true},
                      {"restart_required", true},
                      {"message", "mock: merged the SAVE_CONFIG block"}}}};
            }
            // The rest of what the plugin ships, each on and running.
            for (const char* name :
                 {"file_analysis", "storage", "signal_macro_migration", "companion_status"}) {
                response["result"]["features"][name] = {
                    {"version", 1}, {"available", true}, {"enabled", true}, {"reason", nullptr}};
            }
            // The edit features read edit objects from contract 2.
            for (const char* name : {"server_edits", "config_edit"}) {
                response["result"]["features"][name] = {
                    {"version", 2}, {"available", true}, {"enabled", true}, {"reason", nullptr}};
            }
        }
        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // server.helix.analysis - the plugin's file analysis record. A file a test
    // gave a reply to (set_mock_file_analysis) answers it, then a record the real
    // plugin wrote to HELIX_MOCK_FILE_ANALYSIS/<filename>.json; any other file is
    // pending, as one the plugin has not reached yet.
    registry["server.helix.analysis"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        const std::string filename = helix::json_util::safe_string(params, "filename");
        json result = self->impl().mock_file_analysis(filename);
        if (const char* dir = std::getenv("HELIX_MOCK_FILE_ANALYSIS");
            result.is_null() && dir != nullptr) {
            const auto text =
                helix::text_io::read_file(std::string(dir) + "/" + filename + ".json");
            json record = json::parse(text.value_or(""), nullptr, false);
            if (record.is_object()) {
                result = {
                    {"filename", filename}, {"status", "ready"}, {"analysis", std::move(record)}};
            }
        }
        if (result.is_null()) {
            result = {{"filename", filename}, {"status", "pending"}};
        }
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", std::move(result)}});
        }
        return true;
    };

    // server.helix.filament_usage - the plugin's per-spool record of a job,
    // present with the plugin (HELIX_MOCK_HELIX_PLUGIN): every job used two
    // spools from two tools.
    registry["server.helix.filament_usage"] =
        [](MoonrakerClientMock* /*self*/, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const char* mode = std::getenv("HELIX_MOCK_HELIX_PLUGIN");
        if (!(mode && std::string(mode) == "disabled") &&
            !helix::env_flag("HELIX_MOCK_HELIX_PLUGIN")) {
            if (error_cb) {
                error_cb(
                    MoonrakerError::unknown("Method not found", "server.helix.filament_usage"));
            }
            return true;
        }
        const std::string job_id = helix::json_util::safe_string(params, "job_id");
        json spools = json::array({
            {{"tool", 0}, {"lane", 0}, {"spool_id", 1}, {"mm", 4180.2}, {"grams", 12.47}},
            {{"tool", 1}, {"lane", 1}, {"spool_id", 2}, {"mm", 1530.0}, {"grams", 4.56}},
        });
        json record = {{"schema", 1},
                       {"job_id", job_id},
                       {"status", "completed"},
                       {"continues", nullptr},
                       {"spools", std::move(spools)}};
        if (success_cb) {
            success_cb(
                json{{"jsonrpc", "2.0"},
                     {"result", {{"job_id", job_id}, {"enabled", true}, {"record", record}}}});
        }
        return true;
    };

    // server.helix.signal_migration - the plugin's last marker-block rename,
    // present with the plugin: a mock config has no legacy blocks to rename.
    registry["server.helix.signal_migration"] =
        [](MoonrakerClientMock* /*self*/, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const char* mode = std::getenv("HELIX_MOCK_HELIX_PLUGIN");
        if ((mode && std::string(mode) == "disabled") ||
            !helix::env_flag("HELIX_MOCK_HELIX_PLUGIN")) {
            if (error_cb) {
                error_cb(
                    MoonrakerError::unknown("Method not found", "server.helix.signal_migration"));
            }
            return true;
        }
        const json report = {{"state", "nothing"},
                             {"missing", json::array()},
                             {"planned", json::array()},
                             {"edited", json::array()},
                             {"skipped", json::array()},
                             {"failed", json::array()},
                             {"at", static_cast<double>(std::time(nullptr))}};
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", report}});
        }
        return true;
    };

    // server.helix.companion_status - the plugin's relay of this screen's print
    // status to companion displays, present with the plugin: answers the status
    // it was given, a request with none answers the last one, and a changed status
    // is broadcast as notify_helix_companion_status.
    registry["server.helix.companion_status"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const char* mode = std::getenv("HELIX_MOCK_HELIX_PLUGIN");
        if ((mode && std::string(mode) == "disabled") ||
            !helix::env_flag("HELIX_MOCK_HELIX_PLUGIN")) {
            if (error_cb) {
                error_cb(
                    MoonrakerError::unknown("Method not found", "server.helix.companion_status"));
            }
            return true;
        }
        auto& relay = self->companion_relay();
        const double now = relay.clock ? relay.clock() : steady_seconds();
        const json* posted = helix::json_util::find_member(params, "status");
        if (posted != nullptr && !posted->is_null()) {
            const std::string problem = companion_status_problem(*posted);
            if (!problem.empty()) {
                if (error_cb) {
                    error_cb(
                        MoonrakerError::validation_error("server.helix.companion_status", problem));
                }
                return true;
            }
            const bool equal = *posted == relay.status;
            relay.status = *posted;
            relay.received_s = now;
            // An equal status goes out again once kCompanionRebroadcastS has passed.
            if (!equal || !relay.broadcast_any ||
                now - relay.broadcast_s >= kCompanionRebroadcastS) {
                relay.broadcast_any = true;
                relay.broadcast_s = now;
                self->dispatch_method_callback("notify_helix_companion_status",
                                               json{{"jsonrpc", "2.0"},
                                                    {"method", "notify_helix_companion_status"},
                                                    {"params", {relay.status}}});
            }
        }
        // A read returns null once the copy is older than kCompanionMaxAgeS.
        const bool stale = relay.status.is_null() || now - relay.received_s > kCompanionMaxAgeS;
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"},
                            {"result", {{"status", stale ? json(nullptr) : relay.status}}}});
        }
        return true;
    };

    // server.helix.journal - the plugin's printer event journal, present with
    // the plugin (HELIX_MOCK_HELIX_PLUGIN): a few events of the last hour, one a
    // `!!` line counted twelve times.
    registry["server.helix.journal"] =
        [](MoonrakerClientMock* /*self*/, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const char* mode = std::getenv("HELIX_MOCK_HELIX_PLUGIN");
        if (!(mode && std::string(mode) == "disabled") &&
            !helix::env_flag("HELIX_MOCK_HELIX_PLUGIN")) {
            if (error_cb) {
                error_cb(MoonrakerError::unknown("Method not found", "server.helix.journal"));
            }
            return true;
        }
        const double now = static_cast<double>(std::time(nullptr));
        const json job = {{"job_id", "00002A"}, {"filename", "3DBenchy.gcode"}};
        json entries = json::array({
            {{"id", 1}, {"time", now - 3600}, {"kind", "klippy_ready"}, {"job", nullptr}},
            {{"id", 2},
             {"time", now - 1800},
             {"kind", "runout"},
             {"detail", "runout_sensor"},
             {"job", job}},
            {{"id", 3},
             {"time", now - 1795},
             {"kind", "pause"},
             {"detail", "runout"},
             {"job", job}},
            {{"id", 4},
             {"time", now - 900},
             {"kind", "gcode_error"},
             {"text", "Unknown command:\"PURGE_LINE\""},
             {"class", "command"},
             {"count", 12},
             {"last_time", now - 860},
             {"job", job}},
            {{"id", 6},
             {"time", now - 600},
             {"kind", "klippy_shutdown"},
             {"text", "MCU 'mcu' shutdown: Timer too close"},
             {"class", "mcu"},
             {"job", job}},
            {{"id", 7},
             {"time", now - 599},
             {"kind", "job_end"},
             {"detail", "klippy_shutdown"},
             {"job", job}},
        });
        if (success_cb) {
            success_cb(
                json{{"jsonrpc", "2.0"},
                     {"result", {{"entries", entries}, {"truncated", false}, {"latest_id", 7}}}});
        }
        return true;
    };

    // server.helix.storage - the plugin's storage report, present with the
    // plugin (HELIX_MOCK_HELIX_PLUGIN): a fixed breakdown on the mock's gcodes
    // disk, its print copies shrinking to nothing once cleaned up.
    registry["server.helix.storage"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        if (!helix::env_flag("HELIX_MOCK_HELIX_PLUGIN")) {
            if (error_cb) {
                error_cb(MoonrakerError::unknown("Method not found", "server.helix.storage"));
            }
            return true;
        }
        constexpr uint64_t kMb = 1024ULL * 1024ULL;
        const helix::mock::DiskMb disk = helix::mock::gcodes_disk_mb();
        const bool cleaned = self->impl().mock_db_get("helix-mock", "storage_cleaned").is_boolean();
        auto consumer = [](const char* name, const char* root, uint64_t bytes, uint64_t files,
                           bool cleanable) {
            return json{{"name", name},   {"root", root},      {"bytes", bytes},
                        {"files", files}, {"available", true}, {"cleanable", cleanable}};
        };
        json consumers = json::array({
            consumer("helix_temp", "gcodes", cleaned ? 0 : 412 * kMb, cleaned ? 0 : 6, true),
            consumer("3mf_outputs", "gcodes", 96 * kMb, 3, false),
            consumer("analysis_sidecars", "gcodes", 18 * kMb, 41, true),
            consumer("photos", "gcodes", 230 * kMb, 88, true),
            consumer("timelapse", "timelapse", 1450 * kMb, 12, true),
            consumer("logs", "logs", 64 * kMb, 9, true),
            consumer("thumbnails", "gcodes", 31 * kMb, 164, false),
            consumer("user_gcode", "gcodes", 3820 * kMb, 41, false),
            consumer("plr", "data", 2 * kMb, 2, false),
        });
        const json opt_in =
            self->impl().mock_db_get("helix-screen", "plugin_features.storage_auto_cleanup");
        json result = {
            {"volume",
             {{"total", disk.total * kMb},
              {"used", (disk.total - disk.free) * kMb},
              {"free", disk.free * kMb}}},
            {"floor", 100 * kMb},
            {"consumers", std::move(consumers)},
            {"auto_cleanup",
             {{"enabled", opt_in.is_boolean() && opt_in.get<bool>()}, {"last_run", nullptr}}}};
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"}, {"result", std::move(result)}});
        }
        return true;
    };

    // server.helix.storage_cleanup - frees the mock's print copies; any other
    // consumer reports nothing removed.
    registry["server.helix.storage_cleanup"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        const std::string consumer = helix::json_util::safe_string(params, "consumer");
        uint64_t freed = 0;
        if (consumer == "helix_temp") {
            self->impl().mock_db_set("helix-mock", "storage_cleaned", true);
            freed = 412ULL * 1024ULL * 1024ULL;
        }
        if (success_cb) {
            success_cb(json{{"jsonrpc", "2.0"},
                            {"result",
                             {{"consumer", consumer},
                              {"removed", freed > 0 ? 6 : 0},
                              {"freed", freed},
                              {"errors", 0}}}});
        }
        return true;
    };

    // server.helix.config - the plugin's parsed config read. The mock has no
    // config files to parse; Moonraker's answer for a method it lacks sends
    // the config editor down its file-API route, which the mock serves.
    registry["server.helix.config"] =
        [](MoonrakerClientMock* /*self*/, const json& /*params*/,
           helix::SharedCallback<void(const json&)> /*success_cb*/,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        if (error_cb) {
            error_cb(MoonrakerError::unknown("Method not found", "server.helix.config"));
        }
        return true;
    };

    // server.helix.print_hooks.screen_start - the screen announcing its own
    // start to the plugin's print hooks; the mock has no hooks to skip.
    registry["server.helix.print_hooks.screen_start"] =
        [](MoonrakerClientMock* /*self*/, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        if (success_cb) {
            success_cb(json{{"result", {{"filename", params.value("filename", "")}}}});
        }
        return true;
    };

    // server.info - Get Moonraker server information
    // https://moonraker.readthedocs.io/en/latest/web_api/#get-server-info
    registry["server.info"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        std::string klippy_state_str;
        bool klippy_connected = false;
        switch (self->impl().get_klippy_state()) {
        case MoonrakerClientMock::KlippyState::READY:
            klippy_state_str = "ready";
            klippy_connected = true;
            break;
        case MoonrakerClientMock::KlippyState::STARTUP:
            klippy_state_str = "startup";
            klippy_connected = false;
            break;
        case MoonrakerClientMock::KlippyState::SHUTDOWN:
            klippy_state_str = "shutdown";
            klippy_connected = true;
            break;
        case MoonrakerClientMock::KlippyState::ERROR:
            klippy_state_str = "error";
            klippy_connected = true;
            break;
        }

        spdlog::debug("[MoonrakerClientMock] server.info: klippy_state={}, connected={}",
                      klippy_state_str, klippy_connected);

        // Recent enough that no --test run trips Application's too-old-Moonraker
        // warning. HELIX_MOCK_MOONRAKER_VERSION drives the other side of that
        // gate, which is otherwise unreachable in mock.
        const char* version_env = std::getenv("HELIX_MOCK_MOONRAKER_VERSION");
        const std::string moonraker_version = version_env != nullptr ? version_env : "v0.9.3-mock";

        json warnings = json::array();
        if (const char* warning_env = std::getenv("HELIX_MOCK_MOONRAKER_WARNING")) {
            warnings.push_back(warning_env);
        }

        json response = {
            {"jsonrpc", "2.0"},
            {"result",
             {{"klippy_connected", klippy_connected},
              {"klippy_state", klippy_state_str},
              {"moonraker_version", moonraker_version},
              {"api_version", json::array({1, 5, 0})},
              {"api_version_string", "1.5.0"},
              // Spoolman is reported on the WIRE, the way Moonraker reports it,
              // rather than by short-circuiting the capability flag after
              // discovery. The short-circuit is why the real sequence's
              // spoolman branch went untested and shipped a flag flap.
              {"components", mock_server_components(self->impl().is_mock_spoolman_enabled())},
              {"failed_components", json::array()},
              {"registered_directories", json::array({"gcodes", "config", "logs"})},
              {"warnings", warnings},
              {"websocket_count", 1}}}};
        for (const auto& [key, value] : self->impl().mock_server_info_extra().items()) {
            response["result"][key] = value;
        }

        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // printer.info - Get Klipper printer information
    // https://moonraker.readthedocs.io/en/latest/web_api/#get-printer-info
    registry["printer.info"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        // Map KlippyState enum to string and state message
        std::string state_str;
        std::string state_message;
        switch (self->impl().get_klippy_state()) {
        case MoonrakerClientMock::KlippyState::READY:
            state_str = "ready";
            state_message = "Printer is ready";
            break;
        case MoonrakerClientMock::KlippyState::STARTUP:
            state_str = "startup";
            state_message = "Printer is starting up";
            break;
        case MoonrakerClientMock::KlippyState::SHUTDOWN:
            state_str = "shutdown";
            state_message = "Printer has been shut down";
            break;
        case MoonrakerClientMock::KlippyState::ERROR:
            state_str = "error";
            state_message = self->impl().klippy_error_message();
            if (state_message.empty()) {
                state_message = "Printer is in error state";
            }
            break;
        }

        spdlog::debug("[MoonrakerClientMock] printer.info: state={}", state_str);

        // Detect HELIX_MOCK_KALICO env var for Kalico firmware simulation
        bool mock_kalico = helix::env_flag("HELIX_MOCK_KALICO");
        std::string app_name = mock_kalico ? "Kalico" : "Klipper";
        const char* version_env = std::getenv("HELIX_MOCK_KLIPPER_VERSION");
        const std::string software_version = version_env != nullptr ? version_env : "v0.12.0-mock";

        // The persona's hostname, which PrinterDetector's hostname heuristic
        // scores (an "ad5m" hostname is what loads the AD5M pre-print options).
        const std::string hostname(
            helix::mock::descriptor(self->impl().get_printer_type()).hostname);

        json response = {{"jsonrpc", "2.0"},
                         {"result",
                          {{"state", state_str},
                           {"state_message", state_message},
                           {"hostname", hostname},
                           {"app", app_name},
                           {"software_version", software_version},
                           {"klipper_path", "/home/pi/klipper"},
                           {"config_file", "/home/pi/printer_data/config/printer.cfg"},
                           {"python_path", "/home/pi/klippy-env/bin/python"},
                           {"log_file", "/home/pi/printer_data/logs/klippy.log"}}}};

        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // machine.system_info - Get OS/system information
    // https://moonraker.readthedocs.io/en/latest/web_api/#get-system-info
    // machine.proc_stats: the host's uptime, from the mock's simulated boot.
    registry["machine.proc_stats"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        const double uptime = self->impl().host_uptime_seconds();
        json response = {{"jsonrpc", "2.0"},
                         {"result",
                          {{"moonraker_stats", json::array()},
                           {"system_uptime", uptime},
                           {"websocket_connections", 1}}}};
        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    registry["machine.system_info"] =
        [](MoonrakerClientMock* /*self*/, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        spdlog::debug("[MoonrakerClientMock] machine.system_info");

        json response = {
            {"jsonrpc", "2.0"},
            {"result",
             {{"system_info",
               {{"cpu_info",
                 {{"cpu_count", 4},
                  {"total_memory", 3906644},
                  {"memory_units", "kB"},
                  {"processor", "ARMv7 Processor rev 5 (v7l)"}}},
                {"distribution",
                 {{"name", "Ubuntu 22.04 LTS (mock)"},
                  {"id", "ubuntu"},
                  {"version", "22.04"},
                  {"version_parts", {{"major", "22"}, {"minor", "04"}, {"build_number", ""}}},
                  {"like", "debian"},
                  {"codename", "jammy"}}}}}}}};

        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // machine.update.refresh - re-read one update_manager entry; only the name is kept
    // https://moonraker.readthedocs.io/en/latest/web_api/#refresh-update-status
    registry["machine.update.refresh"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        self->impl().record_update_refresh(helix::json_util::safe_string(params, "name"));
        json response = {{"jsonrpc", "2.0"}, {"result", json::object()}};
        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // machine.update.status - update_manager state: `busy`, and the entries Moonraker
    // has loaded, each with its channel.
    // https://moonraker.readthedocs.io/en/latest/web_api/#get-update-status
    registry["machine.update.status"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        json version_info = json::object();
        for (const auto& [name, e] : self->impl().update_manager_entries()) {
            if (e.type == "system") {
                json packages = json::array();
                for (int i = 0; i < e.package_count; ++i)
                    packages.push_back("mock-package-" + std::to_string(i + 1));
                version_info[name] = {{"package_count", e.package_count},
                                      {"package_list", packages}};
                continue;
            }
            json info = {{"channel", e.channel}};
            if (!e.type.empty()) {
                info["configured_type"] = e.type;
                info["is_valid"] = true;
                info["version"] = e.version;
                info["remote_version"] = e.remote_version;
                info["rollback_version"] = e.version;
                info["info_tags"] = json::array();
                info["warnings"] = json::array();
                info["anomalies"] = json::array();
            }
            if (e.type == "git_repo") {
                info["corrupt"] = false;
                info["is_dirty"] = false;
                info["detached"] = false;
                info["commits_behind_count"] = e.commits_behind;
                json behind = json::array();
                for (int i = 0; i < e.commits_behind; ++i)
                    behind.push_back({{"sha", "0"}, {"subject", "mock commit"}});
                info["commits_behind"] = behind;
            }
            version_info[name] = info;
        }
        json response = {{"jsonrpc", "2.0"},
                         {"result",
                          {{"busy", self->impl().update_manager_busy()},
                           {"github_rate_limit", 60},
                           {"version_info", version_info}}}};
        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // machine.update.upgrade - upgrade one update_manager entry. Moonraker answers
    // once the update is done; the simulation loop streams notify_update_response
    // meanwhile. https://moonraker.readthedocs.io/en/latest/web_api/#upgrade-endpoint
    registry["machine.update.upgrade"] =
        [](MoonrakerClientMock* self, const json& params,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> error_cb) -> bool {
        const std::string name = helix::json_util::safe_string(params, "name");
        if (!self->impl().start_update_manager_job(name, success_cb)) {
            if (error_cb) {
                MoonrakerError err;
                err.message = "Update Refused: " + name + " is unknown or an update is running";
                error_cb(err);
            }
        }
        return true;
    };

    // server.restart - Restart Moonraker service
    // https://moonraker.readthedocs.io/en/latest/web_api/#restart-server
    registry["server.restart"] =
        [](MoonrakerClientMock* /*self*/, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        spdlog::info("[MoonrakerClientMock] server.restart (mock — no-op)");

        json response = {{"jsonrpc", "2.0"}, {"result", "ok"}};
        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    // server.temperature_store - Cached per-sensor temperature history
    // https://moonraker.readthedocs.io/en/latest/web_api/#get-cached-temperature-data
    // Mock returns a realistic heat/hold/cool curve so the connect-time seed
    // (#944) populates the graphs in mock mode for visual verification.
    registry["server.temperature_store"] =
        [](MoonrakerClientMock* self, const json& /*params*/,
           helix::SharedCallback<void(const json&)> success_cb,
           helix::SharedCallback<void(const MoonrakerError&)> /*error_cb*/) -> bool {
        TemperatureStore store = self->impl().build_historical_temperature_store();

        json result = json::object();
        for (const auto& [key, series] : store) {
            json entry = json::object();
            entry["temperatures"] = series.temperatures;
            if (!series.targets.empty()) {
                entry["targets"] = series.targets;
            }
            if (!series.powers.empty()) {
                entry["powers"] = series.powers;
            }
            result[key] = std::move(entry);
        }
        spdlog::debug("[MoonrakerClientMock] server.temperature_store (mock — {} keys)",
                      result.size());

        json response = {{"jsonrpc", "2.0"}, {"result", std::move(result)}};
        if (success_cb) {
            success_cb(response);
        }
        return true;
    };

    spdlog::debug("[MoonrakerClientMock] Registered {} server method handlers", 12);
}

} // namespace mock_internal

void MoonrakerClientMock::Impl::mock_db_set(const std::string& ns, const std::string& key,
                                            const json& value) {
    mock_internal::store_db_value(mock_db_, ns, key, value);
}

json MoonrakerClientMock::Impl::mock_db_get(const std::string& ns, const std::string& key) {
    json* value = mock_internal::find_db_value(mock_db_, ns, key);
    return value ? *value : json();
}

// Simulated update_manager upgrade

namespace {
/// What one simulated upgrade reports, one line per step.
const std::vector<std::string>& mock_update_lines(const std::string& type) {
    static const std::vector<std::string> kGit = {
        "Updating Repo...",
        "Receiving objects:  20% (412/2061)",
        "Receiving objects:  55% (1134/2061)",
        "Receiving objects:  85% (1752/2061)",
        "Receiving objects: 100% (2061/2061), done.",
        "Updating Python Packages...",
        "Restarting service",
    };
    static const std::vector<std::string> kWeb = {
        "Downloading Client...",
        "Download Complete",
        "Extracting Release...",
    };
    static const std::vector<std::string> kSystem = {
        "Updating Application Cache...",
        "Upgrading System Packages...",
        "System Update Complete",
    };
    if (type == "system")
        return kSystem;
    return type == "git_repo" ? kGit : kWeb;
}
constexpr double kMockUpdateStepSeconds = 1.5;
} // namespace

void MoonrakerClientMock::Impl::seed_update_manager_demo() {
    std::lock_guard<std::mutex> lock(update_manager_mutex_);
    update_manager_entries_ = {
        {"klipper", {"dev", "git_repo", "v0.13.0-148-g1f3c2e9", "v0.13.0-152-gd04a7b1", 4}},
        {"moonraker", {"dev", "git_repo", "v0.9.3-61-g8a1d2f0", "v0.9.3-61-g8a1d2f0", 0}},
        {"mainsail", {"stable", "web", "v2.13.1", "v2.14.0", 0}},
        {"fluidd", {"stable", "web", "v1.34.3", "v1.34.3", 0}},
        {"system", {"", "system", "", "", 0, 3}},
    };
}

bool MoonrakerClientMock::Impl::start_update_manager_job(
    const std::string& name, helix::SharedCallback<void(const json&)> done) {
    std::lock_guard<std::mutex> lock(update_manager_mutex_);
    if (update_job_ || update_manager_entries_.count(name) == 0) {
        return false;
    }
    update_job_ = MockUpdateJob{name, 0.0, 0, std::move(done)};
    update_manager_busy_ = true;
    spdlog::info("[MoonrakerClientMock] machine.update.upgrade {} (simulated)", name);
    return true;
}

void MoonrakerClientMock::Impl::service_update_job(double dt) {
    std::string name;
    std::string line;
    bool complete = false;
    helix::SharedCallback<void(const json&)> done;
    {
        std::lock_guard<std::mutex> lock(update_manager_mutex_);
        if (!update_job_) {
            return;
        }
        MockUpdateJob& job = *update_job_;
        job.elapsed += dt;
        if (job.elapsed < kMockUpdateStepSeconds * static_cast<double>(job.step + 1)) {
            return;
        }
        MockUpdateEntry& entry = update_manager_entries_[job.name];
        const auto& lines = mock_update_lines(entry.type);
        name = job.name;
        if (job.step < lines.size()) {
            line = name + ": " + lines[job.step];
        } else {
            line = "Update Finished...";
            complete = true;
            entry.version = entry.remote_version;
            entry.commits_behind = 0;
            entry.package_count = 0;
            done = std::move(job.done);
            update_job_.reset();
            update_manager_busy_ = false;
        }
        if (!complete) {
            ++job.step;
        }
    }
    const json msg = {{"jsonrpc", "2.0"},
                      {"method", "notify_update_response"},
                      {"params", json::array({{{"application", name},
                                               {"proc_id", 1},
                                               {"message", line},
                                               {"complete", complete}}})}};
    dispatch_method_callback("notify_update_response", msg);
    if (complete && done) {
        done(json{{"jsonrpc", "2.0"}, {"result", "ok"}});
    }
}
