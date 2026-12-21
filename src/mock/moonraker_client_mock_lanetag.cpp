// SPDX-License-Identifier: GPL-3.0-or-later

// lanetag-klipper on the mock printer (HELIX_MOCK_LANETAG): the `lanetag_klipper`
// status object and its printer.lanetag_klipper.* endpoints, served by
// LanetagMockProducer on the simulation clock. NFC_TEST_SCAN stands in for a tag
// held to the reader.

#include "core/gcode_params.h"
#include "mock/lanetag_mock_producer.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdlib>
#include <string>

using namespace helix;

namespace {

constexpr const char* kObject = "lanetag_klipper";
constexpr const char* kEndpoints[] = {
    "screen",       "assign",        "consumed",     "cancel",         "rescan", "prompt",
    "create_spool", "write",         "write_cancel", "spools",         "spool",  "spool_set",
    "spool_lane",   "spool_archive", "spool_delete", "export_spoolman"};

/// The tag NFC_TEST_SCAN reads, with each parameter given replacing its field.
nlohmann::json test_tag(const std::string& gcode) {
    const auto param = [&gcode](const char* key, const char* def) {
        return gcode::gcode_param_value(gcode, key).value_or(def);
    };
    const std::string material = param("MATERIAL", "PETG");
    const std::string color = param("COLOR", "1E88E5");
    nlohmann::json tag = {
        {"uid", param("UID", "04A1B2C3D4E5F6")},
        {"tag", "ntag215"},
        {"format", "OpenSpool"},
        {"title", param("TITLE", "Generic PETG")},
        {"material", material},
        {"color", color},
        // Each read has its own time, so the same tag tapped twice is two scans.
        {"time", std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch())
                     .count()},
        {"filament",
         {{"brand", "Generic"},
          {"nozzle_min", 230},
          {"nozzle_max", 250},
          {"bed_temp", 80},
          {"weight", 1000}}},
    };
    if (const auto spool = gcode::gcode_param_value(gcode, "SPOOL")) {
        tag["spool_id"] = std::atoi(spool->c_str());
    }
    return tag;
}

} // namespace

void MoonrakerClientMock::Impl::init_lanetag_from_env() {
    const char* env = std::getenv("HELIX_MOCK_LANETAG");
    const std::string value = env ? env : "";
    lanetag_on_ = !value.empty() && value != "0";
    if (!lanetag_on_) {
        return;
    }
    std::lock_guard<std::mutex> lock(lanetag_mutex_);
    lanetag_.set_pa_override(value == "pa");
    if (value == "registry") {
        // The registry stands in for Spoolman: a printer has one tracker.
        lanetag_.set_registry_mode(helix::mock::LanetagMockProducer::RegistryMode::Active);
        lanetag_.seed_registry(helix::mock::LanetagMockProducer::demo_registry());
        mock_spoolman_enabled_ = false;
    }
    if (value == "registry-spoolman") {
        // Spoolman is configured, so the registry is read-only and can be copied into it.
        lanetag_.set_registry_mode(helix::mock::LanetagMockProducer::RegistryMode::Spoolman);
        lanetag_.seed_registry(helix::mock::LanetagMockProducer::demo_registry());
    }
    if (value == "scan") {
        lanetag_.scan(test_tag(""));
    }
    lanetag_published_ = lanetag_.status();
    spdlog::info("[MoonrakerClientMock] lanetag_klipper mock: mode={}", value);
}

nlohmann::json MoonrakerClientMock::Impl::lanetag_status() const {
    if (!lanetag_on_) {
        return nlohmann::json::object();
    }
    std::lock_guard<std::mutex> lock(lanetag_mutex_);
    return lanetag_.status();
}

void MoonrakerClientMock::Impl::publish_lanetag() {
    nlohmann::json delta = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(lanetag_mutex_);
        const nlohmann::json now = lanetag_.status();
        for (auto it = now.begin(); it != now.end(); ++it) {
            if (!lanetag_published_.contains(it.key()) ||
                lanetag_published_[it.key()] != it.value()) {
                delta[it.key()] = it.value();
            }
        }
        lanetag_published_ = now;
    }
    if (!delta.empty()) {
        dispatch_status_update({{kObject, delta}});
    }
}

void MoonrakerClientMock::Impl::service_lanetag(double dt) {
    if (!lanetag_on_ || dt <= 0.0) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(lanetag_mutex_);
        lanetag_.advance(dt);
    }
    publish_lanetag();
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_lanetag(const std::string& gcode) {
    if (!lanetag_on_ || (gcode != "NFC_TEST_SCAN" && gcode.rfind("NFC_TEST_SCAN ", 0) != 0)) {
        return std::nullopt;
    }
    {
        std::lock_guard<std::mutex> lock(lanetag_mutex_);
        lanetag_.scan(test_tag(gcode));
    }
    publish_lanetag();
    return 0;
}

helix::mock::LanetagMockProducer::Reply
MoonrakerClientMock::Impl::call_lanetag(std::string_view endpoint, const nlohmann::json& params) {
    helix::mock::LanetagMockProducer::Reply reply;
    {
        std::lock_guard<std::mutex> lock(lanetag_mutex_);
        reply = lanetag_.call(endpoint, params);
    }
    publish_lanetag();
    return reply;
}

namespace mock_internal {

void register_lanetag_handlers(std::unordered_map<std::string, MethodHandler>& registry) {
    for (const char* endpoint : kEndpoints) {
        const std::string method = std::string("printer.") + kObject + "." + endpoint;
        registry[method] = [method,
                            endpoint](MoonrakerClientMock* self, const json& params,
                                      helix::SharedCallback<void(const json&)> success_cb,
                                      helix::SharedCallback<void(const MoonrakerError&)> error_cb) {
            if (!self->impl().lanetag_enabled()) {
                if (error_cb) {
                    error_cb(MoonrakerError::from_json_rpc(
                        {{"code", -32601}, {"message", "Method not found"}}, method));
                }
                return true;
            }
            const auto reply = self->impl().call_lanetag(endpoint, params);
            if (!reply.ok) {
                if (error_cb) {
                    error_cb(MoonrakerError::json_rpc_error(method, reply.error));
                }
            } else if (success_cb) {
                success_cb(json{{"jsonrpc", "2.0"}, {"result", reply.result}});
            }
            return true;
        };
    }
}

} // namespace mock_internal
